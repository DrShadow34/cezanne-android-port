/*
 * czcam: the cezanne camera engine (see czcam.h). libcamera's camera
 * manager runs once per process; a czcam is one acquired camera with one
 * processed ABGR8888 stream, a fixed set of requests (one per buffer) and
 * the HAL's controls applied per request.
 */
#include "czcam.h"
#include "burst.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/videodev2.h>
#include <math.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <ostream>
#include <sstream>
#include <streambuf>
#include <string>
#include <thread>
#include <vector>

#include <android/log.h>

#include <libcamera/libcamera.h>
#include <libcamera/logging.h>

using namespace libcamera;

/* the simple pipeline's raw burst hooks (libcamera patch 0009) */
extern "C" {
struct libcamera_burst_ops {
	void *user;
	void (*frame)(void *user, const void *data, size_t size, uint64_t timestamp_ns);
};
int libcamera_simple_burst(const char *id, int mode, unsigned int preview_every,
			   const struct libcamera_burst_ops *ops);
int libcamera_simple_replay(const char *id, const void *data, size_t size, uint64_t timestamp_ns);
}

#define TAG "czcam"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)

namespace {

/* libcamera's log lines to logcat (tag "libcamera"), one line per write */
class LogcatBuf : public std::streambuf
{
protected:
	int overflow(int c) override
	{
		if (c == EOF)
			return 0;
		if (c == '\n')
			flush();
		else
			line_ += static_cast<char>(c);
		return c;
	}
	std::streamsize xsputn(const char *s, std::streamsize n) override
	{
		for (std::streamsize i = 0; i < n; i++)
			overflow(static_cast<unsigned char>(s[i]));
		return n;
	}

private:
	void flush()
	{
		int prio = ANDROID_LOG_INFO;
		if (line_.find(" ERROR ") != std::string::npos ||
		    line_.find(" FATAL ") != std::string::npos)
			prio = ANDROID_LOG_ERROR;
		else if (line_.find(" WARN ") != std::string::npos)
			prio = ANDROID_LOG_WARN;
		else if (line_.find(" DEBUG ") != std::string::npos)
			prio = ANDROID_LOG_DEBUG;
		__android_log_write(prio, "libcamera", line_.c_str());
		line_.clear();
	}
	std::string line_;
};

LogcatBuf gLogBuf;
std::ostream gLogStream(&gLogBuf);

/* a stored burst between two streams (czcam_burst_park) */
struct Parked {
	std::unique_ptr<czburst::Store> store;
	std::string camera;
	unsigned int rawHeight = 0, stride = 0;
};
std::mutex gParkLock;
Parked gParked;
/*
 * Nobody came back for a parked burst: its gigabytes go after this long.
 * The count tells a burst parked later from the one a timer was set for.
 */
constexpr int kParkedMinutes = 30;
uint64_t gParkCount = 0;

std::mutex gInitLock;
std::unique_ptr<CameraManager> gManager;
std::vector<std::shared_ptr<Camera>> gCameras;
std::vector<bool> gMono;

bool supportsRgba(Camera *cam)
{
	std::unique_ptr<CameraConfiguration> cfg =
		cam->generateConfiguration({ StreamRole::Viewfinder });
	if (!cfg || cfg->empty())
		return false;
	const auto fmts = cfg->at(0).formats().pixelformats();
	return std::find(fmts.begin(), fmts.end(), formats::ABGR8888) != fmts.end();
}

/*
 * Sensor modes = the raw sizes. Of the frames in the largest one's shape
 * (the whole field), full is the largest and def the next (where a
 * session runs unless told otherwise; the only one: def, no full). fast /
 * fast2 / fast3: the frames smaller than def, the largest first (higher
 * frame rates). tele: a frame of that shape within a tenth of def's size,
 * where there is a full mode: its middle at its resolution.
 */
struct Modes {
	Size def, full, fast, fast2, fast3, tele;
};

Modes sensorModes(Camera *cam)
{
	Modes m;
	auto cfg = cam->generateConfiguration({ StreamRole::Raw });
	if (!cfg || cfg->empty())
		return m;
	std::vector<Size> sizes = cfg->at(0).formats().sizes(cfg->at(0).pixelFormat);
	if (sizes.empty())
		return m;
	auto area = [](const Size &s) { return uint64_t(s.width) * s.height; };
	std::sort(sizes.begin(), sizes.end(),
		  [&](const Size &a, const Size &b) { return area(a) < area(b); });
	const Size &top = sizes.back();
	m.def = top;
	for (auto it = sizes.rbegin() + 1; it != sizes.rend(); ++it) {
		/* the same shape within a percent */
		const Size &s = *it;
		const int64_t d = int64_t(s.width) * top.height - int64_t(s.height) * top.width;
		if (std::abs(d) * 100 <= int64_t(s.width) * top.height) {
			m.def = s;
			m.full = top;
			break;
		}
	}
	for (auto it = sizes.rbegin(); it != sizes.rend(); ++it) {
		if (area(*it) >= area(m.def))
			continue;
		const int64_t d = int64_t(it->width) * top.height - int64_t(it->height) * top.width;
		if (!m.full.isNull() && m.tele.isNull() && area(*it) * 10 >= area(m.def) * 9 &&
		    std::abs(d) * 100 <= int64_t(it->width) * top.height) {
			m.tele = *it;
			continue;
		}
		if (m.fast.isNull())
			m.fast = *it;
		else if (m.fast2.isNull())
			m.fast2 = *it;
		else if (m.fast3.isNull())
			m.fast3 = *it;
	}
	return m;
}

/* a configuration in that sensor mode (the simple pipeline takes sensorConfig for it) */
void pinMode(CameraConfiguration *cfg, const Size &mode)
{
	if (mode.isNull())
		return;
	SensorConfiguration sc;
	sc.bitDepth = 10;
	sc.outputSize = mode;
	cfg->sensorConfig = sc;
}

/* raw monochrome formats the engine turns into grey RGBA (8 or 16 bit a pixel) */
const PixelFormat kMonoFormats[] = { formats::R10, formats::R12, formats::R16, formats::R8 };

PixelFormat monoFormat(Camera *cam)
{
	std::unique_ptr<CameraConfiguration> cfg =
		cam->generateConfiguration({ StreamRole::Raw });
	if (!cfg || cfg->empty())
		return {};
	const auto fmts = cfg->at(0).formats().pixelformats();
	for (const PixelFormat &f : kMonoFormats)
		if (std::find(fmts.begin(), fmts.end(), f) != fmts.end())
			return f;
	return {};
}

/* the sensor's V4L2 subdevice, by the name the driver gives it ("<model> <i2c>") */
int openSubdev(const std::string &model)
{
	DIR *d = opendir("/sys/class/video4linux");
	struct dirent *e;
	int fd = -1;
	while (d && fd < 0 && (e = readdir(d))) {
		if (strncmp(e->d_name, "v4l-subdev", 10))
			continue;
		char path[300], name[64] = "";
		snprintf(path, sizeof(path), "/sys/class/video4linux/%s/name", e->d_name);
		FILE *f = fopen(path, "re");
		if (!f)
			continue;
		if (!fgets(name, sizeof(name), f))
			name[0] = 0;
		fclose(f);
		if (!model.empty() && !strncmp(name, model.c_str(), model.size()) &&
		    name[model.size()] == ' ') {
			snprintf(path, sizeof(path), "/dev/%s", e->d_name);
			fd = open(path, O_RDWR | O_CLOEXEC);
		}
	}
	if (d)
		closedir(d);
	return fd;
}

int allocDmabuf(size_t size)
{
	int heap = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
	if (heap < 0)
		return -errno;
	struct dma_heap_allocation_data a = {};
	a.len = size;
	a.fd_flags = O_RDWR | O_CLOEXEC;
	int ret = ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &a);
	close(heap);
	return ret ? -errno : static_cast<int>(a.fd);
}

void dmabufSync(int fd, uint64_t flags)
{
	struct dma_buf_sync s = { flags };
	ioctl(fd, DMA_BUF_IOCTL_SYNC, &s);
}

/*
 * A monochrome sensor without the software ISP (the OV02B1B "depth"
 * camera: Y10): raw frames to grey RGBA (black level, gamma) and an
 * exposure / gain loop on the sensor's own controls (no IPA runs).
 */
struct Mono {
	PixelFormat format;
	int width = 0, height = 0;
	unsigned rawStride = 0;
	unsigned black = 64, white = 1023;	/* in the raw's own bit depth */
	struct Map {
		int fd;
		uint8_t *ptr;
		size_t len;
		unsigned offset;
	};
	std::vector<Map> raw;			/* per buffer */
	std::vector<Map> rgba;			/* our output buffers */
	unsigned rgbaStride = 0;
	uint8_t lut[4096];			/* raw value -> grey */

	int subdev = -1;
	int expMin = 1, expMax = 1, exposure = 0;	/* lines */
	int gainMin = 16, gainMax = 16, gain = 0;	/* sensor code (16 = 1x) */
	int frameLines = 0;
	double lineUs = 0;
	unsigned frames = 0;
	double mean = 0;
	double clipped = 0;			/* share of samples near white */
	bool manual = false;			/* exposure / gain set by the HAL */
	double ev = 0;				/* AE target bias */

	~Mono() { release(); }
	void release()
	{
		for (Map &m : rgba) {
			if (m.ptr)
				munmap(m.ptr, m.len);
			if (m.fd >= 0)
				close(m.fd);
		}
		for (Map &m : raw)
			if (m.ptr)
				munmap(m.ptr, m.len);
		rgba.clear();
		raw.clear();
	}

	static bool ctrl(int fd, uint32_t id, int *min, int *max, int *def)
	{
		struct v4l2_queryctrl q = {};
		q.id = id;
		if (fd < 0 || ioctl(fd, VIDIOC_QUERYCTRL, &q))
			return false;
		*min = q.minimum;
		*max = q.maximum;
		*def = q.default_value;
		return true;
	}

	void setupControls()
	{
		int def, vmin, vmax, vblank = 0, d;
		if (!ctrl(subdev, V4L2_CID_EXPOSURE, &expMin, &expMax, &def))
			return;
		exposure = def;
		if (ctrl(subdev, V4L2_CID_ANALOGUE_GAIN, &gainMin, &gainMax, &d))
			gain = d;
		struct v4l2_control c = { V4L2_CID_VBLANK, 0 };
		if (ctrl(subdev, V4L2_CID_VBLANK, &vmin, &vmax, &d) && !ioctl(subdev, VIDIOC_G_CTRL, &c))
			vblank = c.value;
		frameLines = height + vblank;
		/* 30 fps */
		lineUs = frameLines ? 33333.0 / frameLines : 0;
		LOGI("mono AE: exposure %d..%d lines, gain %d..%d, frame %d lines", expMin,
		     expMax, gainMin, gainMax, frameLines);
	}

	void apply()
	{
		if (subdev < 0)
			return;
		struct v4l2_control c = { V4L2_CID_EXPOSURE, exposure };
		ioctl(subdev, VIDIOC_S_CTRL, &c);
		c = { V4L2_CID_ANALOGUE_GAIN, gain };
		ioctl(subdev, VIDIOC_S_CTRL, &c);
	}

	void buildLut()
	{
		const unsigned n = format == formats::R8 ? 256 : 4096;
		for (unsigned v = 0; v < n; v++) {
			double x = (double(v) - black) / (white - black);
			x = x < 0 ? 0 : x > 1 ? 1 : x;
			/* sRGB-like curve */
			double y = x <= 0.0031308 ? 12.92 * x : 1.055 * pow(x, 1 / 2.4) - 0.055;
			lut[v] = static_cast<uint8_t>(lround(y * 255));
		}
	}

	/* raw[i] -> rgba[i]; the mean (linear) for the AE */
	void convert(int i)
	{
		const Map &r = raw[i], &o = rgba[i];
		dmabufSync(r.fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
		dmabufSync(o.fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
		uint64_t sum = 0, count = 0, high = 0;
		const unsigned clip = black + (white - black) * 9 / 10;
		const bool wide = format != formats::R8;
		const unsigned shift = format == formats::R16 ? 4 : 0;
		const unsigned mask = wide ? 4095 : 255;
		for (int y = 0; y < height; y++) {
			const uint8_t *src = r.ptr + r.offset + size_t(y) * rawStride;
			uint32_t *dst = reinterpret_cast<uint32_t *>(o.ptr + size_t(y) * rgbaStride);
			for (int x = 0; x < width; x++) {
				unsigned v = wide ? (reinterpret_cast<const uint16_t *>(src)[x] >> shift) & mask
						  : src[x];
				uint32_t g = lut[v];
				dst[x] = 0xff000000u | (g << 16) | (g << 8) | g;
				if (!(y & 7) && !(x & 7)) {
					sum += v;
					count++;
					high += v >= clip;
				}
			}
		}
		dmabufSync(o.fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
		dmabufSync(r.fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
		double m = count ? double(sum) / count : 0;
		mean = (m - black) / (white - black);
		clipped = count ? double(high) / count : 0;
		frames++;
	}

	void setManual(int64_t us, float g)
	{
		manual = us > 0;
		if (!manual || subdev < 0 || lineUs <= 0)
			return;
		int e = static_cast<int>(lround(us / lineUs));
		exposure = e < expMin ? expMin : e > expMax ? expMax : e;
		int c = static_cast<int>(lround((g > 0 ? g : 1.0f) * 16));
		gain = c < gainMin ? gainMin : c > gainMax ? gainMax : c;
		apply();
	}

	/* every other frame (the sensor applies new values a frame or two later) */
	void autoExposure()
	{
		if (subdev < 0 || manual || frames < 3 || (frames & 1))
			return;
		const double target = std::min(0.16 * exp2(ev), 0.8);
		double ratio = target / (mean > 0.002 ? mean : 0.002);
		/* highlights first: a bright screen in a dark room stays readable */
		if (clipped > 0.02)
			ratio = std::min(ratio, 0.8);
		else if (clipped > 0.005)
			ratio = std::min(ratio, 1.0);
		if (ratio > 0.9 && ratio < 1.1)
			return;
		ratio = ratio < 0.6 ? 0.6 : ratio > 1.6 ? 1.6 : ratio;
		double total = double(exposure) * gain * ratio;
		int e = static_cast<int>(total / gainMin);
		e = e < expMin ? expMin : e > expMax ? expMax : e;
		int g = static_cast<int>(lround(total / e));
		g = g < gainMin ? gainMin : g > gainMax ? gainMax : g;
		if (e == exposure && g == gain)
			return;
		exposure = e;
		gain = g;
		apply();
	}
};

} /* namespace */

struct czcam {
	std::shared_ptr<Camera> cam;
	czcam_callbacks cb;
	void *user;
	Orientation mounting = Orientation::Rotate0;

	std::unique_ptr<CameraConfiguration> config;
	std::unique_ptr<FrameBufferAllocator> allocator;
	Stream *stream = nullptr;
	Stream *rawStream = nullptr;
	bool wantRaw = false;
	int wantFast = 0;
	bool wantTele = false;
	Modes modes;
	czcam_stream raw = {};
	std::vector<std::unique_ptr<Request>> requests;

	std::mutex lock;
	std::condition_variable idle;
	/* per buffer: 0 free, 1 queued in libcamera, 2 held by the HAL */
	std::vector<int> state;
	std::map<Request *, uint64_t> cookies;
	int queued = 0;
	bool running = false;
	bool hasAf = false;
	bool hasExposure = false;	/* the IPA takes manual exposure / gain, EV */
	std::unique_ptr<Mono> mono;	/* raw monochrome path */

	/* raw burst */
	std::mutex burstLock;
	std::condition_variable burstCv;	/* a request came or went: the pump looks again */
	std::unique_ptr<czburst::Store> burst;
	std::atomic<int> burstState{ CZCAM_BURST_IDLE };
	std::atomic<int64_t> burstReplayed{ 0 };
	std::thread burstPump;
	unsigned int rawHeight = 0;		/* of the configured sensor mode */
	unsigned int burstStride = 0;
	std::atomic<bool> burstParking{ false };
	/* timestamps of the burst replayed last */
	std::atomic<int64_t> replayFirstNs{ 0 }, replayLastNs{ 0 };
	std::string burstPath;
	int64_t burstRam = 0, burstFile = 0;

	static void burstFrame(void *user, const void *data, size_t size, uint64_t timestampNs);
	void burstPumpLoop();
	/* no burst: all frames to the ISP, or one in liveEvery */
	std::atomic<int> liveEvery{ 1 };
	void liveMode()
	{
		const int n = liveEvery;
		libcamera_simple_burst(cam->id().c_str(), n > 1 ? 1 : 0, n > 1 ? n : 1, nullptr);
	}

	void requestComplete(Request *req);
};

/* a raw frame of a burst, on libcamera's thread */
void czcam::burstFrame(void *user, const void *data, size_t size, uint64_t timestampNs)
{
	czcam *c = static_cast<czcam *>(user);
	if (!c->burst)
		return;
	if (!c->burstStride) {
		/* the capture format's row, from the frame itself */
		c->burstStride = c->rawHeight ? size / c->rawHeight : 0;
		if (!c->burstStride ||
		    !c->burst->open(c->burstPath, c->burstStride, c->burstRam, c->burstFile)) {
			LOGE("burst store %s: cannot open", c->burstPath.c_str());
			c->burstStride = ~0u;
			return;
		}
	}
	if (c->burstStride != ~0u)
		c->burst->put(data, size, timestampNs);
}

/* the stored frames into the ISP, one for each request that waits */
void czcam::burstPumpLoop()
{
	const std::string id = cam->id();
	std::vector<uint8_t> raw;
	uint64_t ts = 0;
	bool have = false;
	while (burstState == CZCAM_BURST_REPLAY) {
		if (!have) {
			if (!burst->next(&raw, &ts))
				break;
			have = true;
		}
		int ret = libcamera_simple_replay(id.c_str(), raw.data(), raw.size(), ts);
		if (!ret) {
			have = false;
			burstReplayed++;
			continue;
		}
		if (ret != -EAGAIN) {
			LOGE("burst replay: %d", ret);
			break;
		}
		std::unique_lock<std::mutex> l(burstLock);
		burstCv.wait_for(l, std::chrono::milliseconds(2));
	}
	liveMode();
	if (burstParking)
		return;		/* stopped half way: the store stays */
	burst->close();
	LOGI("burst: %lld frames replayed", (long long)burstReplayed.load());
	burstState = CZCAM_BURST_IDLE;
}

void czcam::requestComplete(Request *req)
{
	const int index = static_cast<int>(req->cookie());
	uint64_t cookie;
	{
		std::lock_guard<std::mutex> l(lock);
		cookie = cookies[req];
	}

	if (req->status() != Request::RequestComplete) {
		{
			std::lock_guard<std::mutex> l(lock);
			state[index] = 0;
			queued--;
		}
		idle.notify_all();
		cb.complete(user, cookie, -ECANCELED, -1, nullptr);
		return;
	}

	if (mono) {
		mono->convert(index);
		mono->autoExposure();
	}

	const ControlList &md = req->metadata();
	czcam_result r = {};
	r.timestamp_ns = md.get(controls::SensorTimestamp).value_or(0);
	r.sequence = req->buffers().begin()->second->metadata().sequence;
	r.exposure_us = md.get(controls::ExposureTime).value_or(-1);
	r.analogue_gain = md.get(controls::AnalogueGain).value_or(0.0f);
	r.colour_temperature = md.get(controls::ColourTemperature).value_or(0);
	if (const auto &g = md.get(controls::ColourGains)) {
		r.colour_gains[0] = (*g)[0];
		r.colour_gains[1] = (*g)[1];
	}
	r.af_state = -1;
	if (hasAf) {
		switch (md.get(controls::AfState).value_or(controls::AfStateIdle)) {
		case controls::AfStateScanning: r.af_state = CZCAM_AF_SCANNING; break;
		case controls::AfStateFocused: r.af_state = CZCAM_AF_FOCUSED; break;
		case controls::AfStateFailed: r.af_state = CZCAM_AF_FAILED; break;
		default: r.af_state = CZCAM_AF_IDLE; break;
		}
	}
	r.lens_dioptres = md.get(controls::LensPosition).value_or(-1.0f);
	/*
	 * The sensor's own frames are all later than a stored burst's (some
	 * of them are still on their way through the ISP when a replay
	 * starts, and come out among its first frames).
	 */
	if (const int64_t last = replayLastNs) {
		if (r.timestamp_ns >= replayFirstNs && r.timestamp_ns <= last)
			r.replayed = 1;
	}
	if (!r.timestamp_ns)
		r.timestamp_ns = req->buffers().begin()->second->metadata().timestamp;
	if (mono) {
		r.exposure_us = static_cast<int64_t>(mono->exposure * mono->lineUs);
		r.analogue_gain = float(mono->gain) / 16;
	}

	{
		std::lock_guard<std::mutex> l(lock);
		state[index] = 2;
		queued--;
	}
	idle.notify_all();
	burstCv.notify_all();
	cb.complete(user, cookie, 0, index, &r);
}

static int configureMono(struct czcam *c, int max_buffers, struct czcam_stream *out)
{
	Mono &m = *c->mono;
	m.release();
	auto config = c->cam->generateConfiguration({ StreamRole::Raw });
	if (!config || config->empty())
		return -EINVAL;
	StreamConfiguration &sc = config->at(0);
	for (const PixelFormat &f : sc.formats().pixelformats())
		LOGI("mono offers %s", f.toString().c_str());
	sc.pixelFormat = monoFormat(c->cam.get());
	/* the images as the sensor gives them (no ISP to turn them) */
	config->orientation = c->mounting;
	if (config->validate() == CameraConfiguration::Invalid) {
		LOGE("mono configuration %s invalid", sc.toString().c_str());
		return -EINVAL;
	}
	int ret = c->cam->configure(config.get());
	if (ret) {
		LOGE("mono configure %s: %d", sc.toString().c_str(), ret);
		return ret;
	}
	m.format = sc.pixelFormat;
	m.width = sc.size.width;
	m.height = sc.size.height;
	m.rawStride = sc.stride;
	if (m.format == formats::R8) {
		m.black = 16;
		m.white = 255;
	} else if (m.format == formats::R12) {
		m.black = 256;
		m.white = 4095;
	} else if (m.format == formats::R16) {
		m.black = 256;	/* 10 bits << 6, read >> 4 */
		m.white = 4095;
	}
	m.buildLut();
	LOGI("%s: mono %s", c->cam->id().c_str(), sc.toString().c_str());

	c->stream = sc.stream();
	c->allocator = std::make_unique<FrameBufferAllocator>(c->cam);
	ret = c->allocator->allocate(c->stream);
	if (ret < 0)
		return ret;
	const auto &buffers = c->allocator->buffers(c->stream);
	int n = std::min<int>(buffers.size(), std::min(max_buffers, CZCAM_MAX_BUFFERS));

	memset(out, 0, sizeof(*out));
	out->width = m.width;
	out->height = m.height;
	out->fourcc = formats::ABGR8888.fourcc();
	out->buffer_count = n;
	m.rgbaStride = (m.width * 4 + 63) / 64 * 64;
	c->state.assign(n, 0);
	for (int i = 0; i < n; i++) {
		const FrameBuffer::Plane &p = buffers[i]->planes()[0];
		Mono::Map r = { p.fd.get(), nullptr, p.offset + p.length, p.offset };
		void *ptr = mmap(nullptr, r.len, PROT_READ, MAP_SHARED, r.fd, 0);
		if (ptr == MAP_FAILED)
			return -errno;
		r.ptr = static_cast<uint8_t *>(ptr);
		m.raw.push_back(r);

		Mono::Map o = { -1, nullptr, size_t(m.rgbaStride) * m.height, 0 };
		o.fd = allocDmabuf(o.len);
		if (o.fd < 0)
			return o.fd;
		ptr = mmap(nullptr, o.len, PROT_READ | PROT_WRITE, MAP_SHARED, o.fd, 0);
		if (ptr == MAP_FAILED)
			return -errno;
		o.ptr = static_cast<uint8_t *>(ptr);
		m.rgba.push_back(o);
		out->buffers[i] = { o.fd, 0, m.rgbaStride, static_cast<uint32_t>(o.len) };

		std::unique_ptr<Request> req = c->cam->createRequest(i);
		if (!req || req->addBuffer(c->stream, buffers[i].get()))
			return -ENOMEM;
		c->requests.push_back(std::move(req));
	}
	m.setupControls();
	c->config = std::move(config);
	return 0;
}

extern "C" {

int czcam_init(void)
{
	std::lock_guard<std::mutex> l(gInitLock);
	if (gManager)
		return gCameras.size();

	logSetStream(&gLogStream, false);
	if (!getenv("LIBCAMERA_LOG_LEVELS"))
		logSetLevel("*", "WARN");

	auto mgr = std::make_unique<CameraManager>();
	int ret = mgr->start();
	if (ret) {
		LOGE("CameraManager start: %d", ret);
		return ret;
	}
	for (auto &cam : mgr->cameras()) {
		bool mono = false;
		if (!supportsRgba(cam.get())) {
			if (!monoFormat(cam.get()).isValid()) {
				LOGI("%s: no RGBA or monochrome output, skipped", cam->id().c_str());
				continue;
			}
			mono = true;
		}
		gCameras.push_back(cam);
		gMono.push_back(mono);
	}
	gManager = std::move(mgr);
	LOGI("%zu cameras", gCameras.size());
	return gCameras.size();
}

int czcam_get_info(int index, struct czcam_info *info)
{
	if (index < 0 || index >= static_cast<int>(gCameras.size()))
		return -EINVAL;
	Camera *cam = gCameras[index].get();
	const ControlList &props = cam->properties();

	memset(info, 0, sizeof(*info));
	snprintf(info->id, sizeof(info->id), "%s", cam->id().c_str());
	const std::string model(props.get(properties::Model).value_or(""));
	snprintf(info->model, sizeof(info->model), "%s", model.c_str());
	switch (props.get(properties::Location).value_or(properties::CameraLocationExternal)) {
	case properties::CameraLocationFront: info->location = CZCAM_FRONT; break;
	case properties::CameraLocationBack: info->location = CZCAM_BACK; break;
	default: info->location = CZCAM_EXTERNAL; break;
	}
	info->rotation = props.get(properties::Rotation).value_or(0);
	if (auto s = props.get(properties::PixelArraySize)) {
		info->pixel_array[0] = s->width;
		info->pixel_array[1] = s->height;
	}
	if (auto a = props.get(properties::PixelArrayActiveAreas); a && !a->empty()) {
		const Rectangle &r = (*a)[0];
		info->active_area[0] = r.x;
		info->active_area[1] = r.y;
		info->active_area[2] = r.width;
		info->active_area[3] = r.height;
	}
	if (auto u = props.get(properties::UnitCellSize)) {
		info->unit_cell_nm[0] = u->width;
		info->unit_cell_nm[1] = u->height;
	}

	info->mono = gMono[index];
	std::unique_ptr<CameraConfiguration> cfg = cam->generateConfiguration(
		{ info->mono ? StreamRole::Raw : StreamRole::StillCapture });
	if (cfg && !cfg->empty() && info->mono) {
		/* one sensor mode: the raw size */
		info->max_size[0] = info->min_size[0] = cfg->at(0).size.width;
		info->max_size[1] = info->min_size[1] = cfg->at(0).size.height;
	} else if (cfg && !cfg->empty()) {
		/* processed sizes in sensor orientation, as the HAL configures it */
		bool ok = false;
		cfg->orientation = orientationFromRotation(info->rotation, &ok);
		if (!ok)
			cfg->orientation = Orientation::Rotate0;
		cfg->at(0).pixelFormat = formats::ABGR8888;
		cfg->at(0).size = Size(65535, 65535);
		cfg->validate();
		info->max_size[0] = cfg->at(0).size.width;
		info->max_size[1] = cfg->at(0).size.height;
		cfg->at(0).size = Size(1, 1);
		cfg->validate();
		info->min_size[0] = cfg->at(0).size.width;
		info->min_size[1] = cfg->at(0).size.height;
	}
	if (!info->pixel_array[0]) {
		info->pixel_array[0] = info->max_size[0];
		info->pixel_array[1] = info->max_size[1];
	}
	if (!info->active_area[2]) {
		info->active_area[2] = info->pixel_array[0];
		info->active_area[3] = info->pixel_array[1];
	}

	const ControlInfoMap &ctrls = cam->controls();
	if (auto it = ctrls.find(&controls::FrameDurationLimits); it != ctrls.end()) {
		info->frame_duration_us[0] = it->second.min().get<int64_t>();
		info->frame_duration_us[1] = it->second.max().get<int64_t>();
	}
	if (ctrls.find(&controls::AfMode) != ctrls.end() &&
	    ctrls.find(&controls::LensPosition) != ctrls.end()) {
		info->has_af = 1;
		info->lens_max_dioptres =
			ctrls.find(&controls::LensPosition)->second.max().get<float>();
	}
	if (!info->mono) {
		/*
		 * The processed size of each sensor mode; max_size is the
		 * default mode's.
		 */
		const Modes modes = sensorModes(cam);
		auto rawCfg = cam->generateConfiguration({ StreamRole::Raw });
		if (rawCfg && !rawCfg->empty() && !modes.def.isNull()) {
			auto processed = [&](const Size &raw) {
				Size out;
				auto c = cam->generateConfiguration({ StreamRole::StillCapture });
				if (!c || c->empty() || raw.isNull())
					return out;
				bool ok = false;
				c->orientation = orientationFromRotation(info->rotation, &ok);
				if (!ok)
					c->orientation = Orientation::Rotate0;
				pinMode(c.get(), raw);
				c->at(0).pixelFormat = formats::ABGR8888;
				c->at(0).size = raw;
				c->validate();
				return c->at(0).size;
			};
			info->raw_fourcc = rawCfg->at(0).pixelFormat.fourcc();
			info->raw_size[0] = modes.def.width;
			info->raw_size[1] = modes.def.height;
			const Size p0 = processed(modes.def);
			if (!p0.isNull()) {
				info->max_size[0] = p0.width;
				info->max_size[1] = p0.height;
			}
			const Size p1 = processed(modes.full);
			if (!p0.isNull() && !p1.isNull() && p1.width > p0.width) {
				info->full_size[0] = p1.width;
				info->full_size[1] = p1.height;
				info->full_raw_size[0] = modes.full.width;
				info->full_raw_size[1] = modes.full.height;
			}
			const Size pt = processed(modes.tele);
			if (!pt.isNull()) {
				info->tele_size[0] = pt.width;
				info->tele_size[1] = pt.height;
				info->tele_raw_size[0] = modes.tele.width;
				info->tele_raw_size[1] = modes.tele.height;
			}
			const Size p2 = processed(modes.fast);
			if (!p0.isNull() && !p2.isNull()) {
				info->fast_size[0] = p2.width;
				info->fast_size[1] = p2.height;
				info->fast_raw_size[0] = modes.fast.width;
				info->fast_raw_size[1] = modes.fast.height;
			}
			const Size p3 = processed(modes.fast2);
			if (info->fast_size[0] && !p3.isNull()) {
				info->fast2_size[0] = p3.width;
				info->fast2_size[1] = p3.height;
				info->fast2_raw_size[0] = modes.fast2.width;
				info->fast2_raw_size[1] = modes.fast2.height;
			}
			const Size p4 = processed(modes.fast3);
			if (info->fast2_size[0] && !p4.isNull()) {
				info->fast3_size[0] = p4.width;
				info->fast3_size[1] = p4.height;
				info->fast3_raw_size[0] = modes.fast3.width;
				info->fast3_raw_size[1] = modes.fast3.height;
			}
			LOGI("%s: modes %s -> %s, full %s -> %s, fast %s -> %s, %s -> %s, %s -> %s", info->model,
			     modes.def.toString().c_str(), p0.toString().c_str(),
			     modes.full.toString().c_str(), p1.toString().c_str(),
			     modes.fast.toString().c_str(), p2.toString().c_str(),
			     modes.fast2.toString().c_str(), p3.toString().c_str(),
			     modes.fast3.toString().c_str(), p4.toString().c_str());
		}
	}
	info->has_exposure = info->mono ||
		(ctrls.find(&controls::ExposureTimeMode) != ctrls.end() &&
		 ctrls.find(&controls::ExposureValue) != ctrls.end());
	info->has_lock = !info->mono && ctrls.find(&controls::draft::AeLock) != ctrls.end() &&
			 ctrls.find(&controls::draft::AwbLock) != ctrls.end();
	return 0;
}

struct czcam *czcam_open(int index, const struct czcam_callbacks *cb, void *user)
{
	if (index < 0 || index >= static_cast<int>(gCameras.size()))
		return nullptr;
	auto c = std::make_unique<czcam>();
	c->cam = gCameras[index];
	if (c->cam->acquire()) {
		LOGE("%s: busy", c->cam->id().c_str());
		return nullptr;
	}
	c->cb = *cb;
	c->user = user;
	bool ok = false;
	c->mounting = orientationFromRotation(
		c->cam->properties().get(properties::Rotation).value_or(0), &ok);
	if (!ok)
		c->mounting = Orientation::Rotate0;
	const ControlInfoMap &ctrls = c->cam->controls();
	c->hasAf = ctrls.find(&controls::AfMode) != ctrls.end();
	c->hasExposure = ctrls.find(&controls::ExposureTimeMode) != ctrls.end() &&
			 ctrls.find(&controls::ExposureValue) != ctrls.end();
	if (!gMono[index])
		c->modes = sensorModes(c->cam.get());
	if (gMono[index]) {
		c->mono = std::make_unique<Mono>();
		c->mono->subdev = openSubdev(std::string(
			c->cam->properties().get(properties::Model).value_or("")));
		if (c->mono->subdev < 0)
			LOGE("%s: no sensor subdevice, fixed exposure", c->cam->id().c_str());
	}
	c->cam->requestCompleted.connect(c.get(), &czcam::requestComplete);
	return c.release();
}

int czcam_configure(struct czcam *c, int width, int height, int max_buffers,
		    struct czcam_stream *out)
{
	if (c->running)
		return -EBUSY;

	c->requests.clear();
	c->cookies.clear();
	c->allocator.reset();
	c->config.reset();
	c->stream = nullptr;
	c->rawStream = nullptr;
	c->raw = {};

	if (c->mono)
		return configureMono(c, max_buffers, out);

	auto config = c->wantRaw
		? c->cam->generateConfiguration({ StreamRole::Viewfinder, StreamRole::Raw })
		: c->cam->generateConfiguration({ StreamRole::Viewfinder });
	if (c->wantRaw && config && config->size() < 2) {
		LOGE("no raw stream next to the processed one");
		config = c->cam->generateConfiguration({ StreamRole::Viewfinder });
	}
	if (!config || config->empty())
		return -EINVAL;
	/* images as the sensor sees them: Android rotates (SENSOR_ORIENTATION) */
	config->orientation = c->mounting;
	StreamConfiguration &sc = config->at(0);
	sc.pixelFormat = formats::ABGR8888;
	sc.size = Size(width, height);
	/* the pipeline's default is 4 */
	sc.bufferCount = std::min(max_buffers, CZCAM_MAX_BUFFERS);
	/*
	 * The sensor mode: the fast one when asked for, the full one for a
	 * size beyond the default frame, else the default; the raw stream is
	 * that mode's frame.
	 */
	Size mode = c->modes.def;
	if (c->wantFast == 3 && !c->modes.fast3.isNull())
		mode = c->modes.fast3;
	else if (c->wantFast == 2 && !c->modes.fast2.isNull())
		mode = c->modes.fast2;
	else if (c->wantFast && !c->modes.fast.isNull())
		mode = c->modes.fast;
	else if (c->wantTele && !c->modes.tele.isNull())
		mode = c->modes.tele;
	else if (!c->modes.full.isNull() &&
		 (width > static_cast<int>(mode.width) || height > static_cast<int>(mode.height)))
		mode = c->modes.full;
	pinMode(config.get(), mode);
	c->rawHeight = mode.height;
	if (config->size() > 1 && !mode.isNull())
		config->at(1).size = mode;
	/* as many raw buffers as processed ones: a request takes one of each */
	if (config->size() > 1)
		config->at(1).bufferCount = sc.bufferCount;
	if (config->validate() == CameraConfiguration::Invalid) {
		LOGE("configuration %dx%d invalid", width, height);
		return -EINVAL;
	}
	if (sc.pixelFormat != formats::ABGR8888) {
		LOGE("ISP gave %s", sc.pixelFormat.toString().c_str());
		return -EINVAL;
	}
	int ret = c->cam->configure(config.get());
	if (ret) {
		LOGE("configure %s: %d", sc.toString().c_str(), ret);
		return ret;
	}
	LOGI("%s: %s, %u buffers", c->cam->id().c_str(), sc.toString().c_str(),
	     sc.bufferCount);

	c->stream = sc.stream();
	c->allocator = std::make_unique<FrameBufferAllocator>(c->cam);
	ret = c->allocator->allocate(c->stream);
	if (ret < 0) {
		LOGE("buffer allocation: %d", ret);
		return ret;
	}
	const auto &buffers = c->allocator->buffers(c->stream);
	int n = std::min<int>(buffers.size(), std::min(max_buffers, CZCAM_MAX_BUFFERS));
	if (config->size() > 1) {
		StreamConfiguration &rc = config->at(1);
		c->rawStream = rc.stream();
		ret = c->allocator->allocate(c->rawStream);
		if (ret < 0) {
			LOGE("raw buffer allocation: %d", ret);
			return ret;
		}
		const auto &rawBuffers = c->allocator->buffers(c->rawStream);
		n = std::min<int>(n, rawBuffers.size());
		c->raw.width = rc.size.width;
		c->raw.height = rc.size.height;
		c->raw.fourcc = rc.pixelFormat.fourcc();
		c->raw.buffer_count = n;
		for (int i = 0; i < n; i++) {
			const FrameBuffer::Plane &p = rawBuffers[i]->planes()[0];
			c->raw.buffers[i].fd = p.fd.get();
			c->raw.buffers[i].offset = p.offset;
			c->raw.buffers[i].stride = rc.stride;
			c->raw.buffers[i].size = p.length;
		}
		LOGI("raw: %s, %d buffers", rc.toString().c_str(), n);
	}

	memset(out, 0, sizeof(*out));
	out->width = sc.size.width;
	out->height = sc.size.height;
	out->fourcc = sc.pixelFormat.fourcc();
	out->buffer_count = n;
	c->state.assign(n, 0);
	for (int i = 0; i < n; i++) {
		const FrameBuffer::Plane &p = buffers[i]->planes()[0];
		out->buffers[i].fd = p.fd.get();
		out->buffers[i].offset = p.offset;
		out->buffers[i].stride = sc.stride;
		out->buffers[i].size = p.length;

		std::unique_ptr<Request> req = c->cam->createRequest(i);
		if (!req || req->addBuffer(c->stream, buffers[i].get()))
			return -ENOMEM;
		if (c->rawStream &&
		    req->addBuffer(c->rawStream, c->allocator->buffers(c->rawStream)[i].get()))
			return -ENOMEM;
		c->requests.push_back(std::move(req));
	}
	c->config = std::move(config);
	return 0;
}

int czcam_want_raw(struct czcam *c, int enable)
{
	if (c->running)
		return -EBUSY;
	c->wantRaw = enable && !c->mono;
	return 0;
}

int czcam_want_fast(struct czcam *c, int level)
{
	if (c->running)
		return -EBUSY;
	c->wantFast = c->mono ? 0 : level;
	return 0;
}

int czcam_want_tele(struct czcam *c, int enable)
{
	if (c->running)
		return -EBUSY;
	c->wantTele = !c->mono && enable;
	return 0;
}

int czcam_raw_stream(struct czcam *c, struct czcam_stream *stream)
{
	if (!c->rawStream)
		return -ENOENT;
	*stream = c->raw;
	return 0;
}

int czcam_burst_start(struct czcam *c, const char *path, int64_t ram_bytes, int64_t file_bytes,
		      int preview_every)
{
	if (c->mono || !c->running || !c->rawHeight)
		return -EINVAL;
	if (c->burstState == CZCAM_BURST_CAPTURE || c->burstState == CZCAM_BURST_REPLAY)
		return -EBUSY;
	if (c->burstPump.joinable())
		c->burstPump.join();
	{
		/* one store file: an older burst ends here */
		std::lock_guard<std::mutex> l(gParkLock);
		gParked = Parked();
	}
	c->burst.reset();
	c->burst = std::make_unique<czburst::Store>();
	c->burstPath = path;
	c->burstRam = ram_bytes;
	c->burstFile = file_bytes;
	c->burstStride = 0;
	c->burstReplayed = 0;
	const libcamera_burst_ops ops = { c, &czcam::burstFrame };
	int ret = libcamera_simple_burst(c->cam->id().c_str(), 1, preview_every, &ops);
	if (ret) {
		c->burst.reset();
		return ret;
	}
	c->burstState = CZCAM_BURST_CAPTURE;
	return 0;
}

int czcam_burst_stop(struct czcam *c)
{
	if (c->burstState != CZCAM_BURST_CAPTURE)
		return -EINVAL;
	c->liveMode();
	c->burst->finish();
	c->burstState = CZCAM_BURST_STORED;
	return 0;
}

int czcam_burst_replay(struct czcam *c)
{
	if (c->burstState == CZCAM_BURST_IDLE) {
		/* a parked burst of this camera and sensor mode */
		std::lock_guard<std::mutex> l(gParkLock);
		if (!gParked.store || gParked.camera != c->cam->id() ||
		    gParked.rawHeight != c->rawHeight || !c->running)
			return -EINVAL;
		if (c->burstPump.joinable())
			c->burstPump.join();
		c->burst = std::move(gParked.store);
		c->burstStride = gParked.stride;
		gParked = Parked();
		c->burstState = CZCAM_BURST_STORED;
	}
	if (c->burstState != CZCAM_BURST_STORED)
		return -EINVAL;
	c->burstReplayed = 0;
	{
		const czburst::Stats s = c->burst->stats();
		c->replayFirstNs = s.firstNs;
		c->replayLastNs = s.lastNs;
	}
	if (!c->burst->rewind())
		return -EIO;
	int ret = libcamera_simple_burst(c->cam->id().c_str(), 2, 1, nullptr);
	if (ret)
		return ret;
	c->burstState = CZCAM_BURST_REPLAY;
	c->burstPump = std::thread([c] { c->burstPumpLoop(); });
	return 0;
}

void czcam_burst_cancel(struct czcam *c)
{
	const int state = c->burstState.exchange(CZCAM_BURST_IDLE);
	if (c->burstPump.joinable())
		c->burstPump.join();
	if (state == CZCAM_BURST_CAPTURE || state == CZCAM_BURST_STORED)
		c->liveMode();
	if (c->burst)
		c->burst->close();
	c->burst.reset();
	std::lock_guard<std::mutex> l(gParkLock);
	if (gParked.camera == c->cam->id())
		gParked = Parked();
}

void czcam_live_every(struct czcam *c, int n)
{
	c->liveEvery = std::max(1, n);
	if (c->running && c->burstState == CZCAM_BURST_IDLE)
		c->liveMode();
}

void czcam_burst_park(struct czcam *c)
{
	const int state = c->burstState;
	if (state == CZCAM_BURST_IDLE || !c->burst) {
		/* a replay that ran to its end left its thread to be joined */
		if (c->burstPump.joinable())
			c->burstPump.join();
		return;
	}
	if (state == CZCAM_BURST_CAPTURE) {
		c->liveMode();
		c->burst->finish();
	}
	/* a replay stops where it is; the next one starts over */
	c->burstParking = true;
	c->burstState = CZCAM_BURST_IDLE;
	if (c->burstPump.joinable())
		c->burstPump.join();
	c->burstParking = false;
	if (c->burstStride && c->burstStride != ~0u && c->burst->stats().written > 0) {
		std::lock_guard<std::mutex> l(gParkLock);
		gParked.store = std::move(c->burst);
		gParked.camera = c->cam->id();
		gParked.rawHeight = c->rawHeight;
		gParked.stride = c->burstStride;
		const uint64_t mine = ++gParkCount;
		std::thread([mine] {
			std::this_thread::sleep_for(std::chrono::minutes(kParkedMinutes));
			std::lock_guard<std::mutex> l(gParkLock);
			if (gParked.store && gParkCount == mine) {
				gParked = Parked();
				LOGI("burst: parked one given up after %d minutes", kParkedMinutes);
			}
		}).detach();
		LOGI("burst: parked");
	}
	c->burst.reset();
}

void czcam_burst_get(struct czcam *c, struct czcam_burst_status *st)
{
	memset(st, 0, sizeof(*st));
	st->state = c->burstState;
	st->replayed = c->burstReplayed;
	czburst::Stats s;
	if (c->burst && st->state != CZCAM_BURST_IDLE) {
		s = c->burst->stats();
	} else {
		std::lock_guard<std::mutex> l(gParkLock);
		if (!gParked.store || gParked.camera != c->cam->id() ||
		    gParked.rawHeight != c->rawHeight)
			return;
		st->state = CZCAM_BURST_PARKED;
		s = gParked.store->stats();
	}
	st->full = s.full;
	st->stored = s.stored;
	st->dropped = s.dropped;
	st->file_bytes = s.fileBytes;
	st->ram_bytes = s.ramBytes;
	st->first_ns = s.firstNs;
	st->last_ns = s.lastNs;
}

int czcam_start(struct czcam *c)
{
	if (!c->config)
		return -EINVAL;
	int ret = c->cam->start();
	if (ret)
		return ret;
	if (c->mono) {
		/* the OV02B1B drops exposure / gain written before stream-on */
		c->mono->frames = 0;
		c->mono->apply();
	}
	std::lock_guard<std::mutex> l(c->lock);
	c->running = true;
	if (c->liveEvery > 1)
		c->liveMode();
	return 0;
}

int czcam_queue(struct czcam *c, uint64_t cookie, const struct czcam_controls *ctl)
{
	Request *req = nullptr;
	{
		std::lock_guard<std::mutex> l(c->lock);
		if (!c->running)
			return -EINVAL;
		for (size_t i = 0; i < c->state.size(); i++) {
			if (c->state[i] == 0) {
				c->state[i] = 1;
				req = c->requests[i].get();
				break;
			}
		}
		if (!req)
			return -EBUSY;
		c->cookies[req] = cookie;
		c->queued++;
	}

	req->reuse(Request::ReuseBuffers);
	if (ctl && c->hasAf) {
		ControlList &cl = req->controls();
		if (ctl->mask & CZCAM_CTL_AF_MODE)
			cl.set(controls::AfMode,
			       ctl->af_mode == CZCAM_AF_MANUAL ? controls::AfModeManual :
			       ctl->af_mode == CZCAM_AF_AUTO ? controls::AfModeAuto :
			       controls::AfModeContinuous);
		if (ctl->mask & CZCAM_CTL_AF_WINDOW) {
			if (ctl->af_window[2] > 0) {
				cl.set(controls::AfMetering, controls::AfMeteringWindows);
				Rectangle r(ctl->af_window[0], ctl->af_window[1],
					    ctl->af_window[2], ctl->af_window[3]);
				cl.set(controls::AfWindows, Span<const Rectangle>(&r, 1));
			} else {
				cl.set(controls::AfMetering, controls::AfMeteringAuto);
			}
		}
		if (ctl->mask & CZCAM_CTL_AF_TRIGGER)
			cl.set(controls::AfTrigger, ctl->af_trigger == CZCAM_AF_START
				? controls::AfTriggerStart : controls::AfTriggerCancel);
		if (ctl->mask & CZCAM_CTL_LENS_POSITION)
			cl.set(controls::LensPosition, ctl->lens_dioptres);
	}
	if (ctl && c->mono) {
		if (ctl->mask & CZCAM_CTL_EXPOSURE)
			c->mono->setManual(ctl->exposure_us, ctl->gain);
		if (ctl->mask & CZCAM_CTL_EV)
			c->mono->ev = ctl->ev;
	} else if (ctl && c->hasExposure) {
		ControlList &cl = req->controls();
		if (ctl->mask & CZCAM_CTL_EXPOSURE) {
			const bool manual = ctl->exposure_us > 0;
			cl.set(controls::ExposureTimeMode, manual ? controls::ExposureTimeModeManual
								  : controls::ExposureTimeModeAuto);
			cl.set(controls::AnalogueGainMode, manual ? controls::AnalogueGainModeManual
								  : controls::AnalogueGainModeAuto);
			if (manual) {
				cl.set(controls::ExposureTime, static_cast<int32_t>(ctl->exposure_us));
				cl.set(controls::AnalogueGain, ctl->gain > 0 ? ctl->gain : 1.0f);
			}
		}
		if (ctl->mask & CZCAM_CTL_EV)
			cl.set(controls::ExposureValue, ctl->ev);
		if (ctl->mask & CZCAM_CTL_LOCK) {
			const ControlInfoMap &info = c->cam->controls();
			if (info.find(&controls::draft::AeLock) != info.end())
				cl.set(controls::draft::AeLock, ctl->ae_lock != 0);
			if (info.find(&controls::draft::AwbLock) != info.end())
				cl.set(controls::draft::AwbLock, ctl->awb_lock != 0);
		}
		if (ctl->mask & CZCAM_CTL_LOOK) {
			const ControlInfoMap &info = c->cam->controls();
			if (info.find(&controls::draft::ColourStyle) != info.end())
				cl.set(controls::draft::ColourStyle, ctl->style);
			if (info.find(&controls::draft::LocalToneMapping) != info.end())
				cl.set(controls::draft::LocalToneMapping, ctl->local_tone ? 1.0f : 0.0f);
			if (info.find(&controls::Sharpness) != info.end())
				cl.set(controls::Sharpness, ctl->sharpen ? 1.0f : 0.0f);
			/* a still's HighQuality below wins for its frame */
			if (info.find(&controls::draft::NoiseReductionMode) != info.end())
				cl.set(controls::draft::NoiseReductionMode,
				       ctl->denoise ? controls::draft::NoiseReductionModeFast
						    : controls::draft::NoiseReductionModeOff);
		}
		if ((ctl->mask & CZCAM_CTL_HIGH_QUALITY) &&
		    c->cam->controls().find(&controls::draft::NoiseReductionMode) !=
			    c->cam->controls().end())
			cl.set(controls::draft::NoiseReductionMode,
			       controls::draft::NoiseReductionModeHighQuality);
	}

	int ret = c->cam->queueRequest(req);
	if (ret) {
		{
			std::lock_guard<std::mutex> l(c->lock);
			c->state[req->cookie()] = 0;
			c->queued--;
		}
		c->idle.notify_all();
		return ret;
	}
	return 0;
}

void czcam_release(struct czcam *c, int buffer)
{
	std::lock_guard<std::mutex> l(c->lock);
	if (buffer >= 0 && buffer < static_cast<int>(c->state.size()) && c->state[buffer] == 2)
		c->state[buffer] = 0;
}

int czcam_stop(struct czcam *c)
{
	czcam_burst_park(c);
	{
		std::lock_guard<std::mutex> l(c->lock);
		if (!c->running)
			return 0;
		c->running = false;
	}
	/* libcamera completes the queued requests as cancelled */
	int ret = c->cam->stop();
	std::unique_lock<std::mutex> l(c->lock);
	c->idle.wait(l, [c] { return c->queued == 0; });
	return ret;
}

void czcam_close(struct czcam *c)
{
	if (!c)
		return;
	czcam_stop(c);
	c->cam->requestCompleted.disconnect(c, &czcam::requestComplete);
	c->requests.clear();
	c->allocator.reset();
	c->config.reset();
	if (c->mono) {
		c->mono->release();
		if (c->mono->subdev >= 0)
			close(c->mono->subdev);
	}
	c->cam->release();
	delete c;
}

} /* extern "C" */
