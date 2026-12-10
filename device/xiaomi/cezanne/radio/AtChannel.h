/*
 * An AT channel of the MT6885 modem: cezanne-modemd runs the AT port
 * (/dev/wwan0at0) in 27.010 mux mode, as MIUI's gsm0710muxd, and gives each
 * channel a pty (/dev/radio/<name>); each SIM's protocol stack has its own.
 * An AtChannel runs one command at a time, its intermediate lines by
 * prefix, everything else (and the two-line +CMT / +CDS / +CBM with their
 * PDU) to its URC handler.
 */
#pragma once

#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace cezanne::radio {

struct AtResponse {
    bool ok = false;           // final result OK
    bool timeout = false;      // no final result in time (or the port is gone)
    std::string final;         // the final result line
    int cmeError = -1;         // +CME ERROR / +CMS ERROR code, -1 none
    std::vector<std::string> lines;  // intermediate lines (prefix kept)

    // the first intermediate line without its prefix ("+CPIN: READY" -> "READY")
    std::string first(const std::string& prefix) const;
};

class AtChannel {
  public:
    // line, and for +CMT / +CDS / +CBM the PDU line after it
    using UrcHandler = std::function<void(const std::string& line, const std::string& pdu)>;

    // a channel's tty (cezanne-modemd's mux pty): raw mode, a reader thread
    bool open(const std::string& path, UrcHandler urc);
    const std::string& name() const { return mName; }

    // prefix: lines starting with it are the command's ("" = none, "*" =
    // every line until the final result, URCs included);
    // numeric: a bare line of digits / hex is (CIMI, CGSN)
    AtResponse send(const std::string& cmd, const std::string& prefix = "",
                    int timeoutMs = 15000, bool numeric = false);
    // AT+CMGS / AT+CMGW: the command, the "> " prompt, the PDU, ctrl-Z
    AtResponse sendPdu(const std::string& cmd, const std::string& pdu, const std::string& prefix,
                       int timeoutMs = 60000);

  private:
    void reader();
    void feed(const char* p, size_t n);
    void onLine(const std::string& line);
    bool isFinal(const std::string& line) const;
    bool write(const std::string& s);

    int mFd = -1;
    std::string mName;
    std::thread mReader;
    UrcHandler mUrc;
    std::string mCur;          // the line being received

    std::mutex mSendLock;      // one command at a time
    std::mutex mLock;          // the pending command
    std::condition_variable mCond;
    bool mPending = false, mDone = false, mPrompt = false, mDial = false;
    std::string mCmd, mPrefix;
    bool mNumeric = false, mPduNext = false;
    AtResponse mResp;
    std::string mUrcPduFor;    // a +CMT-style URC waiting for its PDU line
};

}  // namespace cezanne::radio
