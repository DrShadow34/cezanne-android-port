#define LOG_TAG "cezanne-radio"

#include "Radio.h"

#include <android-base/logging.h>
#include <android-base/strings.h>
#include <arpa/inet.h>
#include <linux/if.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <fstream>

namespace cezanne::radio {

using ::android::base::EqualsIgnoreCase;
using ::android::base::Split;
using ::android::base::StartsWith;
using ndk::ScopedAStatus;
using data::DataCallFailCause;
using data::PdpProtocolType;

namespace {

// the links (cezanne_ccci's WWAN ops): wwan0 from the driver's probe, the others made here
constexpr int kLinks = 4;
constexpr const char* kWwanDevice = "wwan0";  // the WWAN device the links belong to

std::string linkName(int n) {
    return "wwan" + std::to_string(n);
}

std::string mdInterfacePath(const std::string& ifname) {
    return "/sys/class/net/" + ifname + "/md_interface";
}

const char* pdpType(PdpProtocolType t) {
    return t == PdpProtocolType::IPV6 ? "IPV6" : t == PdpProtocolType::IPV4V6 ? "IPV4V6" : "IP";
}

// an IPv4 / IPv6 address as text; 16 dotted decimals (IPv6 the 27.007 way) converted
std::string address(const std::string& s) {
    in6_addr a6;
    in_addr a4;
    if (inet_pton(AF_INET, s.c_str(), &a4) == 1 || inet_pton(AF_INET6, s.c_str(), &a6) == 1) return s;
    auto parts = Split(s, ".");
    if (parts.size() >= 16) {
        for (int i = 0; i < 16; i++) a6.s6_addr[i] = static_cast<uint8_t>(toInt(parts[i], 0));
        char buf[INET6_ADDRSTRLEN];
        if (inet_ntop(AF_INET6, &a6, buf, sizeof(buf))) return buf;
    }
    return "";
}

bool isV6(const std::string& a) {
    return a.find(':') != std::string::npos;
}

/*
 * The link's state and addresses: the framework only routes (netd's wwan0
 * table); bringing the interface up and addressing it is the radio HAL's
 * part, as in AOSP's reference RIL. IPv4 by ioctl, IPv6 by netlink.
 */
bool setLinkUp(const std::string& ifname, bool up) {
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0) return false;
    ifreq ifr = {};
    strncpy(ifr.ifr_name, ifname.c_str(), IFNAMSIZ - 1);
    bool ok = ioctl(s, SIOCGIFFLAGS, &ifr) == 0;
    if (ok) {
        ifr.ifr_flags = up ? (ifr.ifr_flags | IFF_UP) : (ifr.ifr_flags & ~IFF_UP);
        ok = ioctl(s, SIOCSIFFLAGS, &ifr) == 0;
    }
    if (!ok) PLOG(ERROR) << ifname << (up ? " up" : " down");
    close(s);
    return ok;
}

bool setIpv4(const std::string& ifname, const std::string& addr) {
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0) return false;
    ifreq ifr = {};
    strncpy(ifr.ifr_name, ifname.c_str(), IFNAMSIZ - 1);
    auto* sin = reinterpret_cast<sockaddr_in*>(&ifr.ifr_addr);
    sin->sin_family = AF_INET;
    bool ok = inet_pton(AF_INET, addr.c_str(), &sin->sin_addr) == 1 &&
              ioctl(s, SIOCSIFADDR, &ifr) == 0;
    if (ok) {
        inet_pton(AF_INET, "255.255.255.255", &sin->sin_addr);
        ok = ioctl(s, SIOCSIFNETMASK, &ifr) == 0;
    }
    if (!ok) PLOG(ERROR) << ifname << " IPv4 address";
    close(s);
    return ok;
}

bool setIpv6(const std::string& ifname, const std::string& addr, bool add) {
    struct {
        nlmsghdr nh;
        ifaddrmsg ifa;
        char attrs[64];
    } req = {};
    in6_addr a;
    if (inet_pton(AF_INET6, addr.c_str(), &a) != 1) return false;
    req.nh.nlmsg_len = NLMSG_LENGTH(sizeof(ifaddrmsg));
    req.nh.nlmsg_type = add ? RTM_NEWADDR : RTM_DELADDR;
    req.nh.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | (add ? NLM_F_CREATE | NLM_F_REPLACE : 0);
    req.ifa.ifa_family = AF_INET6;
    req.ifa.ifa_prefixlen = 64;
    req.ifa.ifa_flags = IFA_F_NODAD;
    req.ifa.ifa_index = if_nametoindex(ifname.c_str());
    auto* rta = reinterpret_cast<rtattr*>(reinterpret_cast<char*>(&req) + NLMSG_ALIGN(req.nh.nlmsg_len));
    rta->rta_type = IFA_LOCAL;
    rta->rta_len = RTA_LENGTH(sizeof(a));
    memcpy(RTA_DATA(rta), &a, sizeof(a));
    req.nh.nlmsg_len = NLMSG_ALIGN(req.nh.nlmsg_len) + rta->rta_len;
    int s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (s < 0) return false;
    bool ok = send(s, &req, req.nh.nlmsg_len, 0) == static_cast<ssize_t>(req.nh.nlmsg_len);
    char buf[512];
    ssize_t n = ok ? recv(s, buf, sizeof(buf), 0) : -1;
    auto* nh = reinterpret_cast<nlmsghdr*>(buf);
    if (n >= static_cast<ssize_t>(sizeof(nlmsghdr) + sizeof(nlmsgerr)) && nh->nlmsg_type == NLMSG_ERROR)
        ok = reinterpret_cast<nlmsgerr*>(NLMSG_DATA(nh))->error == 0;
    if (!ok) LOG(ERROR) << ifname << " IPv6 address " << (add ? "add" : "del") << " failed";
    close(s);
    return ok;
}

void configureLink(const std::string& ifname, const std::vector<data::LinkAddress>& addrs) {
    setLinkUp(ifname, true);
    for (const auto& la : addrs) {
        std::string a = la.address.substr(0, la.address.find('/'));
        if (isV6(a)) setIpv6(ifname, a, true);
        else setIpv4(ifname, a);
    }
}

void deconfigureLink(const std::string& ifname, const std::vector<data::LinkAddress>& addrs) {
    bool v4 = false;
    for (const auto& la : addrs) {
        std::string a = la.address.substr(0, la.address.find('/'));
        if (isV6(a)) setIpv6(ifname, a, false);
        else v4 = true;
    }
    if (v4) setIpv4(ifname, "0.0.0.0");
    setLinkUp(ifname, false);
}

/*
 * A further link: RTM_NEWLINK of kind "wwan" under the WWAN device, with the
 * MD interface it starts on as its link id (ip link add wwanN parentdev
 * wwan0 type wwan linkid N).
 */
bool addLink(const std::string& ifname, uint32_t linkId) {
    struct {
        nlmsghdr nh;
        ifinfomsg ifi;
        char attrs[160];
    } req = {};
    req.nh.nlmsg_len = NLMSG_LENGTH(sizeof(ifinfomsg));
    req.nh.nlmsg_type = RTM_NEWLINK;
    req.nh.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL;
    auto put = [&](int type, const void* d, size_t n) {
        auto* rta = reinterpret_cast<rtattr*>(reinterpret_cast<char*>(&req) + NLMSG_ALIGN(req.nh.nlmsg_len));
        rta->rta_type = type;
        rta->rta_len = RTA_LENGTH(n);
        if (n) memcpy(RTA_DATA(rta), d, n);
        req.nh.nlmsg_len = NLMSG_ALIGN(req.nh.nlmsg_len) + RTA_ALIGN(rta->rta_len);
        return rta;
    };
    auto end = [&](rtattr* nest) {
        nest->rta_len = reinterpret_cast<char*>(&req) + NLMSG_ALIGN(req.nh.nlmsg_len) -
                        reinterpret_cast<char*>(nest);
    };
    put(IFLA_IFNAME, ifname.c_str(), ifname.size() + 1);
    put(IFLA_PARENT_DEV_NAME, kWwanDevice, strlen(kWwanDevice) + 1);
    rtattr* info = put(IFLA_LINKINFO, nullptr, 0);
    put(IFLA_INFO_KIND, "wwan", 5);
    rtattr* idata = put(IFLA_INFO_DATA, nullptr, 0);
    put(1 /* IFLA_WWAN_LINK_ID */, &linkId, sizeof(linkId));
    end(idata);
    end(info);
    int s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (s < 0) return false;
    bool ok = send(s, &req, req.nh.nlmsg_len, 0) == static_cast<ssize_t>(req.nh.nlmsg_len);
    char buf[512];
    ssize_t n = ok ? recv(s, buf, sizeof(buf), 0) : -1;
    auto* nh = reinterpret_cast<nlmsghdr*>(buf);
    int err = -1;
    if (n >= static_cast<ssize_t>(sizeof(nlmsghdr) + sizeof(nlmsgerr)) && nh->nlmsg_type == NLMSG_ERROR)
        err = reinterpret_cast<nlmsgerr*>(NLMSG_DATA(nh))->error;
    close(s);
    if (err) LOG(WARNING) << "link " << ifname << " on MD interface " << linkId << ": " << strerror(-err);
    return err == 0;
}

void delLink(const std::string& ifname) {
    struct {
        nlmsghdr nh;
        ifinfomsg ifi;
    } req = {};
    req.nh.nlmsg_len = NLMSG_LENGTH(sizeof(ifinfomsg));
    req.nh.nlmsg_type = RTM_DELLINK;
    req.nh.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
    req.ifi.ifi_index = if_nametoindex(ifname.c_str());
    if (!req.ifi.ifi_index) return;
    int s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (s < 0) return;
    char buf[512];
    if (send(s, &req, req.nh.nlmsg_len, 0) > 0) recv(s, buf, sizeof(buf), 0);
    close(s);
}

int mdInterfaceOf(const std::string& ifname) {
    std::ifstream f(mdInterfacePath(ifname));
    int n = -1;
    f >> n;
    return f ? n : -1;
}

// the APN as the MD names it: "internet", maybe with ".mncXX.mccYYY.gprs"
bool sameApn(const std::string& a, const std::string& b) {
    std::string x = a.substr(0, a.find(".mnc")), y = b.substr(0, b.find(".mnc"));
    return EqualsIgnoreCase(x, y);
}

}  // namespace

// "+EAPNINFO: EPDN, "at", <n>, <n>, "<type>", <interface id>, <ifst>, ...": the MD
// took an AT+EPDN "ifst" and waits for the interface to be reported up
void RadioData::onApnInfo(const std::string& line) {
    auto p = atParams(line.substr(10));
    if (p.size() < 7 || p[0] != "EPDN" || !(toInt(p[6], 0) & 16)) return;
    mModem->radio->interfaceState(toInt(p[5], -1), true);
}

// The MD's interface of an active context (see the class), -1: not told
int RadioData::interfaceOf(int cid, const std::string& type) {
    int family = type == "IPV6" ? 2 : type == "IPV4V6" ? 4 : 1;
    AtResponse r = mModem->at.send("AT+EPDN=" + std::to_string(cid) + ",\"ifst\"," + std::to_string(16 + family),
                                   "+EPDN:", 20000);
    for (const auto& l : r.lines) {
        auto p = atParams(l.substr(6));
        if (p.size() < 3 || toInt(p[0], -1) != cid) continue;
        std::string what = ::android::base::Trim(p[1]);
        if (what != "new" && what != "update") continue;
        // "new": <rat>, <id>; "update": the id first
        for (size_t i = 2; i < p.size() && i < 4; i++)
            if (toInt(p[i], 0) >= 100) return toInt(p[i], 0) % 100;
    }
    LOG(WARNING) << "cid " << cid << ": no interface from the MD (" << (r.timeout ? "no answer" : r.final) << ")";
    return -1;
}

data::SetupDataCallResult RadioData::failure(DataCallFailCause cause) {
    data::SetupDataCallResult r;
    r.cause = cause;
    r.suggestedRetryTime = -1;
    r.cid = -1;
    r.active = data::SetupDataCallResult::DATA_CONNECTION_STATUS_INACTIVE;
    r.handoverFailureMode = data::SetupDataCallResult::HANDOVER_FAILURE_MODE_LEGACY;
    return r;
}

data::SetupDataCallResult RadioData::result(const Call& c) {
    data::SetupDataCallResult r;
    r.cause = DataCallFailCause::NONE;
    r.suggestedRetryTime = -1;
    r.cid = c.cid;
    r.active = data::SetupDataCallResult::DATA_CONNECTION_STATUS_ACTIVE;
    r.type = c.type;
    r.ifname = c.ifname;
    r.addresses = c.addresses;
    r.dnses = c.dnses;
    r.pcscf = c.pcscf;
    // point to point: the default route on-link (without a gateway the
    // network's table gets no default route and validation fails)
    for (const auto& la : c.addresses) {
        std::string gw = isV6(la.address) ? "::" : "0.0.0.0";
        if (std::find(r.gateways.begin(), r.gateways.end(), gw) == r.gateways.end())
            r.gateways.push_back(gw);
    }
    r.mtuV4 = c.mtu;
    r.mtuV6 = c.mtu;
    r.handoverFailureMode = data::SetupDataCallResult::HANDOVER_FAILURE_MODE_LEGACY;
    return r;
}

std::vector<data::SetupDataCallResult> RadioData::list() {
    std::vector<data::SetupDataCallResult> l;
    for (const auto& [cid, c] : mCalls) l.push_back(result(c));
    return l;
}

/*
 * The link for a context on the MD's interface n: wwan0 while it is free
 * (moved there), else a link made on that interface, removed again with its
 * context. "": none.
 */
std::string RadioData::linkFor(int iface) {
    auto used = [this](const std::string& name) {
        for (const auto& [cid, c] : mCalls)
            if (c.ifname == name) return true;
        return false;
    };
    std::string first = linkName(0);
    if (!used(first)) {
        if (mdInterfaceOf(first) != iface) std::ofstream(mdInterfacePath(first)) << iface << "\n";
        if (mdInterfaceOf(first) == iface) return first;
        LOG(WARNING) << first << " does not move to MD interface " << iface;
    }
    for (int n = 1; n < kLinks; n++) {
        std::string name = linkName(n);
        if (used(name)) continue;
        delLink(name);  // a leftover of an earlier run
        if (addLink(name, iface)) return name;
    }
    return "";
}

// address(es) from +CGPADDR, DNS and MTU from +CGCONTRDP: <cid>, <bearer>,
// <apn>, <local address>, <gateway>, <DNS 1>, <DNS 2>, <P-CSCF 1>, <P-CSCF 2>,
// <IM CN>, <LIPA>, <IPv4 MTU>, ... (one line per IP family)
void RadioData::readCall(Call& c) {
    c.addresses.clear();
    c.dnses.clear();
    c.pcscf.clear();
    std::string cid = std::to_string(c.cid);
    bool v4 = false, v6 = false;
    auto p = atParams(mModem->at.send("AT+CGPADDR=" + cid, "+CGPADDR:").first("+CGPADDR:"));
    for (size_t i = 1; i < p.size(); i++) {
        std::string a = address(p[i]);
        if (a.empty() || a == "0.0.0.0") continue;
        data::LinkAddress la;
        la.address = a + (isV6(a) ? "/64" : "/32");
        la.addressProperties = data::LinkAddress::ADDRESS_PROPERTY_NONE;
        la.deprecationTime = INT64_MAX;
        la.expirationTime = INT64_MAX;
        c.addresses.push_back(la);
        (isV6(a) ? v6 : v4) = true;
    }
    c.type = v4 && v6 ? PdpProtocolType::IPV4V6 : v6 ? PdpProtocolType::IPV6 : PdpProtocolType::IP;
    AtResponse r = mModem->at.send("AT+CGCONTRDP=" + cid, "+CGCONTRDP:");
    for (const auto& l : r.lines) {
        auto q = atParams(l.substr(11));
        for (size_t i = 5; i <= 6 && i < q.size(); i++) {
            std::string d = address(q[i]);
            if (!d.empty() && d != "0.0.0.0" && d != "::") c.dnses.push_back(d);
        }
        for (size_t i = 7; i <= 8 && i < q.size(); i++) {
            std::string d = address(q[i]);
            if (!d.empty() && d != "0.0.0.0" && d != "::") c.pcscf.push_back(d);
        }
        if (q.size() > 11 && toInt(q[11], 0) > 0) c.mtu = toInt(q[11], 0);
    }
    LOG(INFO) << "data call " << c.apn << ": cid " << c.cid << " on MD interface " << c.iface << " (" << c.ifname << "): "
              << c.addresses.size() << " address(es), " << c.dnses.size() << " DNS, MTU " << c.mtu;
}

ScopedAStatus RadioData::setupDataCall(int32_t serial, aidlr::AccessNetwork,
                                       const data::DataProfileInfo& profile, bool,
                                       data::DataRequestReason, const std::vector<data::LinkAddress>&,
                                       const std::vector<std::string>&, int32_t,
                                       const std::optional<data::SliceInfo>&, bool) {
    mModem->post([this, serial, profile] {
        auto respond = [&](const data::SetupDataCallResult& res) {
            if (mResponse) mResponse->setupDataCallResponse(ok(serial), res);
        };
        for (const auto& [cid, c] : mCalls) {  // the APN is up: one context for all its uses
            if (sameApn(c.apn, profile.apn)) {
                respond(result(c));
                return;
            }
        }
        {
            // the links carry one SIM's contexts at a time
            std::lock_guard<std::mutex> lock(mModem->radio->linkLock);
            if (mModem->radio->linkSlot >= 0 && mModem->radio->linkSlot != mModem->slot) {
                respond(failure(DataCallFailCause::ONLY_SINGLE_BEARER_ALLOWED));
                return;
            }
            mModem->radio->linkSlot = mModem->slot;
        }
        auto release = [this] {
            std::lock_guard<std::mutex> lock(mModem->radio->linkLock);
            if (mCalls.empty() && mModem->radio->linkSlot == mModem->slot) mModem->radio->linkSlot = -1;
        };
        // the APN's context if the MD has one (the LTE attach context), else the first
        // free one from 1 on
        Call c;
        c.apn = profile.apn;
        std::vector<int> defined;
        for (const auto& l : mModem->at.send("AT+CGDCONT?", "+CGDCONT:").lines) {
            auto p = atParams(l.substr(9));
            if (p.empty()) continue;
            defined.push_back(toInt(p[0], -1));
            if (c.cid < 0 && p.size() > 2 && sameApn(p[2], profile.apn)) c.cid = toInt(p[0], -1);
        }
        if (c.cid < 0) {
            for (int i = 1; i <= 10 && c.cid < 0; i++)
                if (std::find(defined.begin(), defined.end(), i) == defined.end()) c.cid = i;
            AtResponse d;
            if (c.cid > 0)
                d = mModem->at.send("AT+CGDCONT=" + std::to_string(c.cid) + "," +
                                    quote(pdpType(profile.protocol)) + "," + quote(profile.apn));
            if (!d.ok) {
                release();
                respond(failure(DataCallFailCause::MISSING_UNKNOWN_APN));
                return;
            }
        }
        // up already (the MD activates the internet context itself once data is
        // allowed) or brought up now
        bool active = false;
        for (const auto& l : mModem->at.send("AT+CGACT?", "+CGACT:").lines) {
            auto p = atParams(l.substr(7));
            if (p.size() > 1 && toInt(p[0], -1) == c.cid) active = toInt(p[1], 0) == 1;
        }
        if (!active) {
            AtResponse a = mModem->at.send("AT+CGACT=1," + std::to_string(c.cid), "", 60000);
            if (!a.ok) {
                LOG(WARNING) << "data call " << profile.apn << ": " << a.final;
                release();
                respond(failure(a.timeout ? DataCallFailCause::NETWORK_FAILURE
                                          : DataCallFailCause::ACTIVATION_REJECT_UNSPECIFIED));
                return;
            }
        }
        c.iface = interfaceOf(c.cid, pdpType(profile.protocol));
        if (c.iface < 0) {
            c.iface = std::max(0, mdInterfaceOf(linkName(0)));
            LOG(WARNING) << "MD interface " << c.iface << " assumed";
        }
        c.ifname = linkFor(c.iface);
        if (!c.ifname.empty()) readCall(c);
        if (c.ifname.empty() || c.addresses.empty()) {
            mModem->at.send("AT+CGACT=0," + std::to_string(c.cid), "", 30000);
            if (!c.ifname.empty() && c.ifname != linkName(0)) delLink(c.ifname);
            release();
            respond(failure(c.ifname.empty() ? DataCallFailCause::INSUFFICIENT_RESOURCES
                                             : DataCallFailCause::UNKNOWN_PDP_ADDRESS_TYPE));
            return;
        }
        configureLink(c.ifname, c.addresses);
        mCalls[c.cid] = c;
        respond(result(c));
    });
    return ScopedAStatus::ok();
}

// a context is gone (cid -1: all of them): its link down, the list to the framework
void RadioData::drop(int cid, bool tell) {
    bool any = false;
    for (auto it = mCalls.begin(); it != mCalls.end();) {
        if (cid >= 0 && it->first != cid) {
            ++it;
            continue;
        }
        deconfigureLink(it->second.ifname, it->second.addresses);
        if (it->second.ifname != linkName(0)) delLink(it->second.ifname);
        it = mCalls.erase(it);
        any = true;
    }
    if (mCalls.empty()) {
        std::lock_guard<std::mutex> lock(mModem->radio->linkLock);
        if (mModem->radio->linkSlot == mModem->slot) mModem->radio->linkSlot = -1;
    }
    // the framework's data network waits in "disconnecting" for the list without the call
    if ((any || tell) && mIndication) mIndication->dataCallListChanged(kUnsol, list());
}

ScopedAStatus RadioData::deactivateDataCall(int32_t serial, int32_t cid, data::DataRequestReason) {
    mModem->post([this, serial, cid] {
        AtResponse r = mModem->at.send("AT+CGACT=0," + std::to_string(cid), "", 30000);
        LOG(INFO) << "data call cid " << cid << " off: " << (r.ok ? "ok" : r.final);
        if (mResponse) mResponse->deactivateDataCallResponse(ok(serial));
        drop(cid, true);
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioData::getDataCallList(int32_t serial) {
    mModem->post([this, serial] {
        if (mResponse) mResponse->getDataCallListResponse(ok(serial), list());
    });
    return ScopedAStatus::ok();
}

void RadioData::radioOff() {
    drop(-1, false);
}

void RadioData::onUrc(const std::string& line) {
    if (mCalls.empty()) return;
    int gone = -2;  // -1: all
    if (StartsWith(line, "+EIF:")) {
        auto p = atParams(line.substr(5));
        if (p.size() > 1 && p[1] == "ifdown")
            for (const auto& [cid, c] : mCalls)
                if (toInt(p[0], -1) % 100 == c.iface) gone = cid;
    } else if (line.find("DETACH") != std::string::npos) {
        gone = -1;
    } else if (size_t at = line.find("PDN DEACT "); at != std::string::npos) {
        gone = toInt(atParams(line.substr(at + 10))[0], -2);
    } else if (size_t at = line.find(" DEACT "); at != std::string::npos) {
        // "NW DEACT <PDP type>, <address>, <cid>": a 2G / 3G context. With numbers first
        // (<p_cid>, <cid>, <event>) it is a dedicated bearer of a context that stays.
        auto p = atParams(line.substr(at + 7));
        if (p.size() > 2 && toInt(p[0], -1) < 0) gone = toInt(p.back(), -2);
    }
    if (gone == -2 || (gone >= 0 && !mCalls.count(gone))) return;
    LOG(INFO) << "data call lost: " << line;
    drop(gone, false);
}

// dumpsys "links": a link made on a free MD interface and removed again
std::string RadioData::linkTest() {
    std::string name = linkName(kLinks - 1), out;
    int at = mdInterfaceOf(linkName(0)) == 5 ? 6 : 5;
    bool made = addLink(name, at);
    out = name + " on MD interface " + std::to_string(at) + ": " + (made ? "made" : "failed") +
          ", reads " + std::to_string(mdInterfaceOf(name)) + "\n";
    if (made) {
        out += std::string("up: ") + (setLinkUp(name, true) ? "ok" : "failed") + "\n";
        setLinkUp(name, false);
        delLink(name);
        out += std::string("removed: ") + (if_nametoindex(name.c_str()) ? "no" : "yes") + "\n";
    }
    return out;
}

std::string RadioData::state() {
    std::string s;
    for (const auto& [cid, c] : mCalls)
        s += "  " + c.apn + ": cid " + std::to_string(cid) + ", MD interface " + std::to_string(c.iface) +
             ", " + c.ifname + ", " + std::to_string(c.addresses.size()) + " address(es)\n";
    return s.empty() ? "  no data call\n" : s;
}

// data allowed on this SIM: MIUI's AT+EDALLOW=2,1 on its channel (no form for "not allowed"
// seen: the framework then just sets nothing up)
ScopedAStatus RadioData::setDataAllowed(int32_t serial, bool allow) {
    mModem->post([this, serial, allow] {
        if (allow && mModem->radioState == modemns::RadioState::ON)
            mModem->at.send("AT+EDALLOW=2,1");
        if (mResponse) mResponse->setDataAllowedResponse(ok(serial));
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioData::setDataProfile(int32_t serial, const std::vector<data::DataProfileInfo>& profiles) {
    mModem->post([this, serial, profiles] {
        mProfiles = profiles;
        if (mModem->ims.wanted()) syncApns();
        if (mResponse) mResponse->setDataProfileResponse(ok(serial));
    });
    return ScopedAStatus::ok();
}

/*
 * The MD's own APN table, as MIUI's RIL fills it (RmcDcCommonReqHandler::
 * requestSyncApnTable): the MD's IMS side takes its APN (type "ims") from
 * there. Only sent with IMS voice wanted.
 */
void RadioData::syncApns() {
    const auto& profiles = mProfiles;
    if (profiles.empty() || profiles == mSynced) return;
    mSynced = profiles;
    static const char* const kTypes[] = {"default", "mms", "supl", "dun", "hipri", "fota",
                                         "ims", "cbs", "ia", "emergency", "mcx", "xcap"};
    bool ok = mModem->at.send("AT+EAPNLOCK=1").ok && mModem->at.send("AT+EAPNSET").ok;
    int n = 0;
    for (const auto& p : profiles) {
        if (!ok) break;
        if (p.apn.empty() || !p.enabled) continue;
        std::string types;
        for (size_t i = 0; i < std::size(kTypes); i++)
            if (p.supportedApnTypesBitmap & (1 << i)) types += (types.empty() ? "" : ",") + std::string(kTypes[i]);
        if (types.empty()) continue;
        int auth = static_cast<int>(p.authType);
        ok = mModem->at.send("AT+EAPNSET=" + quote(p.apn) + ",1," + quote(p.user) + "," + quote(p.password)).ok &&
             mModem->at.send("AT+EAPNSET=" + quote(p.apn) + ",2,\"type=" + types + ";protocol=" +
                             pdpType(p.protocol) + ";roaming_protocol=" + pdpType(p.roamingProtocol) +
                             ";authtype=" + std::to_string(auth == 3 ? 2 : auth) +
                             ";carrier_enabled=1;max_conns=0;max_conns_time=0;wait_time=0;"
                             "bearer_bitmask=0;inactive_timer=0\"").ok;
        n++;
    }
    mModem->at.send("AT+EAPNLOCK=0");
    LOG(INFO) << "slot " << mModem->slot + 1 << ": APN table, " << n << " entries: " << (ok ? "ok" : "failed");
}

// The LTE attach APN, as MIUI's RIL (RmcDcReqHandler::handleSetInitialAttachApnRequest):
// AT+EIAAPN="<apn>",0,"<protocol>","<roaming protocol>",<auth>,"<user>","<password>", auth 3
// (PAP or CHAP) sent as 2. A stack that never got one (slot 2's) stayed off LTE.
ScopedAStatus RadioData::setInitialAttachApn(int32_t serial,
                                             const std::optional<data::DataProfileInfo>& profile) {
    if (!profile) {
        if (mResponse) mResponse->setInitialAttachApnResponse(ok(serial));
        return ScopedAStatus::ok();
    }
    mModem->post([this, serial, p = *profile] {
        int auth = static_cast<int>(p.authType);
        AtResponse r = mModem->at.send("AT+EIAAPN=" + quote(p.apn) + ",0," + quote(pdpType(p.protocol)) +
                                       "," + quote(pdpType(p.roamingProtocol)) + "," +
                                       std::to_string(auth == 3 ? 2 : auth) + "," + quote(p.user) + "," +
                                       quote(p.password));
        LOG(INFO) << "slot " << mModem->slot + 1 << ": attach APN " << p.apn << ": "
                  << (r.ok ? "ok" : r.timeout ? "no answer" : r.final);
        if (mResponse) mResponse->setInitialAttachApnResponse(ok(serial));
    });
    return ScopedAStatus::ok();
}

}  // namespace cezanne::radio
