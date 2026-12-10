#define LOG_TAG "cezanne-radio"

#include "AtChannel.h"

#include <android-base/logging.h>
#include <android-base/strings.h>
#include <errno.h>
#include <fcntl.h>
#include <termios.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>

namespace cezanne::radio {

using ::android::base::StartsWith;

std::string AtResponse::first(const std::string& prefix) const {
    for (const auto& l : lines) {
        if (StartsWith(l, prefix)) {
            std::string v = l.substr(prefix.size());
            size_t i = v.find_first_not_of(' ');
            return i == std::string::npos ? "" : v.substr(i);
        }
    }
    return "";
}

// ---- one AT channel (a mux channel's pty)

bool AtChannel::open(const std::string& path, UrcHandler urc) {
    mName = path.substr(path.rfind('/') + 1);
    mFd = ::open(path.c_str(), O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (mFd < 0) {
        PLOG(ERROR) << path;
        return false;
    }
    termios t;
    if (!tcgetattr(mFd, &t)) {
        cfmakeraw(&t);
        tcsetattr(mFd, TCSANOW, &t);
    }
    tcflush(mFd, TCIOFLUSH);  // what came while nobody read
    // a "> " prompt a previous instance left open (ESC cancels it; nothing otherwise)
    if (::write(mFd, "\x1b", 1) != 1) PLOG(WARNING) << mName << " write";
    usleep(100000);
    tcflush(mFd, TCIFLUSH);
    mUrc = std::move(urc);
    mReader = std::thread(&AtChannel::reader, this);
    mReader.detach();
    return true;
}

void AtChannel::reader() {
    char buf[4096];
    for (;;) {
        ssize_t n = ::read(mFd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            PLOG(ERROR) << mName << " read";
            std::lock_guard<std::mutex> lock(mLock);
            if (mPending) {
                mResp.timeout = true;
                mDone = true;
                mCond.notify_all();
            }
            return;
        }
        feed(buf, n);
    }
}

bool AtChannel::write(const std::string& s) {
    size_t off = 0;
    while (mFd >= 0 && off < s.size()) {
        ssize_t w = ::write(mFd, s.data() + off, s.size() - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) {
            PLOG(ERROR) << mName << " write";
            return false;
        }
        off += w;
    }
    return mFd >= 0;
}

bool AtChannel::isFinal(const std::string& l) const {
    if (l == "OK" || l == "ERROR" || StartsWith(l, "+CME ERROR:") || StartsWith(l, "+CMS ERROR:"))
        return true;
    // a dial's call setup result; otherwise these come as URCs
    return mDial && (l == "NO CARRIER" || l == "NO ANSWER" || l == "BUSY" || l == "NO DIALTONE");
}

void AtChannel::onLine(const std::string& line) {
    std::string urcLine, urcPdu;
    {
        std::lock_guard<std::mutex> lock(mLock);
        if (!mUrcPduFor.empty()) {  // the PDU of a +CMT / +CDS / +CBM
            urcLine = mUrcPduFor;
            urcPdu = line;
            mUrcPduFor.clear();
        } else if (mPending && !mDone && line == mCmd) {
            return;  // echo
        } else if (mPending && !mDone && mPduNext) {
            mResp.lines.push_back(line);
            mPduNext = false;
            return;
        } else if (mPending && !mDone && isFinal(line)) {
            mResp.final = line;
            mResp.ok = line == "OK";
            size_t c = line.find("ERROR:");
            if (c != std::string::npos) mResp.cmeError = atoi(line.c_str() + c + 6);
            mDone = true;
            mCond.notify_all();
            return;
        } else if (mPending && !mDone && !mPrefix.empty() &&
                   (mPrefix == "*" || StartsWith(line, mPrefix))) {
            mResp.lines.push_back(line);
            // a message read: its PDU follows on the next line
            mPduNext = mPrefix == "+CMGR:" || mPrefix == "+CMGL:";
            return;
        } else if (mPending && !mDone && mNumeric && !line.empty() && isxdigit(line[0]) &&
                   line.find(':') == std::string::npos) {
            mResp.lines.push_back(line);
            return;
        } else if (StartsWith(line, "+CMT:") || StartsWith(line, "+CDS:") ||
                   StartsWith(line, "+CBM:")) {
            mUrcPduFor = line;
            return;
        } else {
            urcLine = line;
        }
    }
    if (mUrc) mUrc(urcLine, urcPdu);
}

void AtChannel::feed(const char* p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char c = p[i];
        if (c == '\r' || c == '\n') {
            if (!mCur.empty()) onLine(mCur);
            mCur.clear();
            continue;
        }
        mCur += c;
        if (mCur == "> ") {  // SMS prompt, no line end
            std::lock_guard<std::mutex> lock(mLock);
            if (mPending) {
                mPrompt = true;
                mCond.notify_all();
            }
            mCur.clear();
        }
    }
}

AtResponse AtChannel::send(const std::string& cmd, const std::string& prefix, int timeoutMs,
                           bool numeric) {
    std::lock_guard<std::mutex> one(mSendLock);
    std::unique_lock<std::mutex> lock(mLock);
    mResp = AtResponse();
    mCmd = cmd;
    mPrefix = prefix;
    mNumeric = numeric;
    mPduNext = false;
    mDial = StartsWith(cmd, "ATD");
    mPending = true;
    mDone = false;
    mPrompt = false;
    lock.unlock();
    bool written = write(cmd + "\r");
    lock.lock();
    if (!written) {
        mResp.timeout = true;
    } else if (!mCond.wait_for(lock, std::chrono::milliseconds(timeoutMs), [this] { return mDone; })) {
        LOG(ERROR) << mName << ": " << cmd << ": no answer in " << timeoutMs << " ms";
        mResp.timeout = true;
    }
    mPending = false;
    AtResponse r = mResp;
    LOG(VERBOSE) << mName << ": " << cmd << " -> " << (r.timeout ? "timeout" : r.final);
    return r;
}

AtResponse AtChannel::sendPdu(const std::string& cmd, const std::string& pdu,
                              const std::string& prefix, int timeoutMs) {
    std::lock_guard<std::mutex> one(mSendLock);
    std::unique_lock<std::mutex> lock(mLock);
    mResp = AtResponse();
    mCmd = cmd;
    mPrefix = prefix;
    mNumeric = false;
    mPduNext = false;
    mDial = false;
    mPending = true;
    mDone = false;
    mPrompt = false;
    lock.unlock();
    bool written = write(cmd + "\r");
    lock.lock();
    if (written && mCond.wait_for(lock, std::chrono::seconds(10), [this] { return mPrompt || mDone; }) &&
        !mDone) {
        lock.unlock();
        written = write(pdu + "\x1a");
        lock.lock();
        if (written)
            mCond.wait_for(lock, std::chrono::milliseconds(timeoutMs), [this] { return mDone; });
    }
    if (!mDone) {
        LOG(ERROR) << cmd << ": no answer";
        mResp.timeout = true;
        if (!mPrompt) {
            lock.unlock();
            write("\x1b");  // leave the prompt
            lock.lock();
        }
    }
    mPending = false;
    return mResp;
}

}  // namespace cezanne::radio
