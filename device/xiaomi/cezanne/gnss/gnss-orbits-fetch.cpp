/*
 * cezanne-gnss-orbits: the GNSS HAL's orbit files (IGS broadcast ephemeris,
 * yesterday's and today's merged under today's header) into
 * /data/vendor/gnss/brdc.rnx. A program of its own because a HAL may not
 * use the network: init starts it when the HAL changes
 * vendor.cezanne.gnss.fetch (android.hardware.gnss-service.cezanne.rc).
 */
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <fstream>
#include <string>
#include <vector>

#include <android-base/logging.h>
#include <curl/curl.h>
#include <zlib.h>

namespace {

constexpr const char* kOrbits = "/data/vendor/gnss/brdc.rnx";
constexpr const char* kUrl =
        "https://igs.bkg.bund.de/root_ftp/IGS/BRDC/%d/%03d/BRDC00WRD_S_%d%03d0000_01D_MN.rnx.gz";
constexpr double kMaxAge = 3600;  // s before the files are fetched again

size_t grow(void* data, size_t size, size_t n, void* arg) {
    static_cast<std::string*>(arg)->append(static_cast<char*>(data), size * n);
    return size * n;
}

// the day's RINEX text (non-ASCII bytes as U+FFFD, as the Arch service), or empty
std::string fetch(time_t day, long timeoutS) {
    struct tm tm;
    gmtime_r(&day, &tm);
    char url[256];
    snprintf(url, sizeof(url), kUrl, tm.tm_year + 1900, tm.tm_yday + 1, tm.tm_year + 1900,
             tm.tm_yday + 1);
    std::string gz;
    CURL* c = curl_easy_init();
    if (!c) return {};
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, timeoutS);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, grow);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &gz);
    CURLcode ret = curl_easy_perform(c);
    curl_easy_cleanup(c);
    if (ret != CURLE_OK || gz.empty()) {
        LOG(INFO) << "orbits: " << url << ": " << curl_easy_strerror(ret);
        return {};
    }
    // gzip, every member
    std::string out;
    z_stream z = {};
    z.next_in = reinterpret_cast<Bytef*>(gz.data());
    z.avail_in = gz.size();
    if (inflateInit2(&z, 16 + MAX_WBITS) != Z_OK) return {};
    unsigned char buf[65536];
    for (;;) {
        z.next_out = buf;
        z.avail_out = sizeof(buf);
        int r = inflate(&z, Z_NO_FLUSH);
        size_t n = sizeof(buf) - z.avail_out;
        for (size_t i = 0; i < n; i++) {
            if (buf[i] < 0x80)
                out.push_back(buf[i]);
            else
                out.append("\xef\xbf\xbd");
        }
        if (r == Z_STREAM_END) {
            if (!z.avail_in) break;
            inflateReset(&z);
            continue;
        }
        if ((r != Z_OK && !(r == Z_BUF_ERROR && !z.avail_in && n)) || (!z.avail_in && !n)) {
            inflateEnd(&z);
            return {};  // broken or truncated
        }
    }
    inflateEnd(&z);
    return out;
}

// kOrbits = yesterday's + today's records (UTC days) under today's header
void refreshOrbits() {
    struct stat st;
    if (!stat(kOrbits, &st) && time(nullptr) - st.st_mtime < kMaxAge) return;
    umask(007);
    time_t now = time(nullptr), today = now - now % 86400;
    std::vector<std::string> texts;
    for (int i = 0; i < 2; i++) {
        std::string t = fetch(today - (1 - i) * 86400, 30);
        if (!t.empty()) texts.push_back(std::move(t));
    }
    if (texts.empty()) return;
    std::string out;
    const std::string& last = texts.back();
    size_t eoh = last.find("END OF HEADER");
    size_t nl = eoh == std::string::npos ? std::string::npos : last.find('\n', eoh);
    out.append(last, 0, nl == std::string::npos ? last.size() : nl);
    out.push_back('\n');
    for (const std::string& t : texts) {
        size_t h = t.find("END OF HEADER");
        size_t e = h == std::string::npos ? std::string::npos : t.find('\n', h);
        if (e != std::string::npos) out.append(t, e + 1, std::string::npos);
    }
    std::string tmp = std::string(kOrbits) + ".new";
    {
        std::ofstream f(tmp, std::ios::trunc | std::ios::binary);
        f << out;
        if (!f.good()) return;
    }
    rename(tmp.c_str(), kOrbits);
    LOG(INFO) << "orbits: " << texts.size() << " day(s), " << out.size() << " bytes";
}

}  // namespace

int main(int, char** argv) {
    android::base::InitLogging(argv, android::base::LogdLogger(android::base::SYSTEM));
    curl_global_init(CURL_GLOBAL_DEFAULT);
    refreshOrbits();
    return 0;
}
