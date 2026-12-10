/*
 * camtest: drives a camera through cameraserver and the HAL with the NDK
 * Camera2 API, as an app would: a PRIVATE stream (the preview path, read
 * back through its AHardwareBuffer), a YUV stream and a JPEG stream; N
 * preview frames, then one still capture. Writes <out>.ppm (the PRIVATE
 * frame), <out>-y.pgm (luma of the YUV frame) and <out>.jpg.
 * usage: camtest <camera id> <preview w> <preview h> <frames> <out prefix>
 *        [jpeg w jpeg h]
 */
#include <algorithm>
#include <atomic>
#include <dlfcn.h>
#include <android/hardware_buffer.h>
#include <android/looper.h>
#include <android/sensor.h>
#include <climits>
#include <cmath>
#include <cstdint>
#include <camera/NdkCameraCaptureSession.h>
#include <camera/NdkCameraDevice.h>
#include <camera/NdkCameraManager.h>
#include <camera/NdkCameraMetadata.h>
#include <media/NdkImageReader.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <media/NdkMediaMuxer.h>
#include <fcntl.h>
#include <thread>
#include <unistd.h>

#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>

static std::mutex lock;
static std::condition_variable cv;
static int previewFrames, yuvFrames, jpegFrames;
static int64_t firstTs, lastTs;
static std::string prefix;

static double now()
{
	timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void onPrivate(void *, AImageReader *r);
static void onPrivate(void *, AImageReader *r)
{
	AImage *img = nullptr;
	if (AImageReader_acquireLatestImage(r, &img) != AMEDIA_OK || !img)
		return;
	int64_t ts = 0;
	AImage_getTimestamp(img, &ts);
	std::lock_guard<std::mutex> l(lock);
	if (!previewFrames)
		firstTs = ts;
	lastTs = ts;
	previewFrames++;
	if (previewFrames == 20) {
		AHardwareBuffer *hb = nullptr;
		AImage_getHardwareBuffer(img, &hb);
		AHardwareBuffer_Desc d;
		AHardwareBuffer_describe(hb, &d);
		void *p = nullptr;
		if (!AHardwareBuffer_lock(hb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, nullptr, &p)) {
			FILE *f = fopen((prefix + ".ppm").c_str(), "wb");
			fprintf(f, "P6\n%u %u\n255\n", d.width, d.height);
			for (uint32_t y = 0; y < d.height; y++)
				for (uint32_t x = 0; x < d.width; x++)
					fwrite((uint8_t *)p + (y * d.stride + x) * 4, 1, 3, f);
			fclose(f);
			AHardwareBuffer_unlock(hb, nullptr);
			printf("private: %ux%u format 0x%x stride %u -> %s.ppm\n", d.width, d.height,
			       d.format, d.stride, prefix.c_str());
		}
	}
	AImage_delete(img);
	cv.notify_all();
}

static void onYuv(void *, AImageReader *r)
{
	AImage *img = nullptr;
	if (AImageReader_acquireLatestImage(r, &img) != AMEDIA_OK || !img)
		return;
	std::lock_guard<std::mutex> l(lock);
	yuvFrames++;
	if (yuvFrames == 20) {
		int32_t w, h, stride;
		uint8_t *y;
		int len;
		AImage_getWidth(img, &w);
		AImage_getHeight(img, &h);
		AImage_getPlaneRowStride(img, 0, &stride);
		AImage_getPlaneData(img, 0, &y, &len);
		FILE *f = fopen((prefix + "-y.pgm").c_str(), "wb");
		fprintf(f, "P5\n%d %d\n255\n", w, h);
		for (int row = 0; row < h; row++)
			fwrite(y + row * stride, 1, w, f);
		fclose(f);
		printf("yuv: %dx%d stride %d -> %s-y.pgm\n", w, h, stride, prefix.c_str());
	}
	AImage_delete(img);
}

static void onJpeg(void *, AImageReader *r)
{
	AImage *img = nullptr;
	if (AImageReader_acquireNextImage(r, &img) != AMEDIA_OK || !img)
		return;
	uint8_t *data;
	int len;
	AImage_getPlaneData(img, 0, &data, &len);
	FILE *f = fopen((prefix + ".jpg").c_str(), "wb");
	fwrite(data, 1, len, f);
	fclose(f);
	printf("jpeg: %d bytes -> %s.jpg\n", len, prefix.c_str());
	AImage_delete(img);
	std::lock_guard<std::mutex> l(lock);
	jpegFrames++;
	cv.notify_all();
}

static void onDisconnected(void *, ACameraDevice *) { printf("disconnected\n"); }
static void onError(void *, ACameraDevice *, int e) { printf("device error %d\n", e); }
static void onCaptureFailed(void *, ACameraCaptureSession *, ACaptureRequest *,
			    ACameraCaptureFailure *f)
{
	printf("capture failed: frame %lld reason %d\n", (long long)f->frameNumber, f->reason);
}
/* the HAL's raw burst tags (device/xiaomi/cezanne/camera/VendorTags.h) */
static const uint32_t kBurstMode = 0x80000000, kBurstState = 0x80000001,
		      kBurstFrames = 0x80000002, kBurstCapacityMs = 0x80000003;
static std::atomic<int> burstState{ -1 }, burstStored{ 0 }, burstReplayed{ 0 }, burstDropped{ 0 },
	burstCapacityMs{ 0 }, burstResults{ 0 };

static void onBurstResult(void *, ACameraCaptureSession *, ACaptureRequest *,
			  const ACameraMetadata *result)
{
	ACameraMetadata_const_entry e;
	if (ACameraMetadata_getConstEntry(result, kBurstState, &e) == ACAMERA_OK && e.count)
		burstState = e.data.i32[0];
	if (ACameraMetadata_getConstEntry(result, kBurstFrames, &e) == ACAMERA_OK && e.count >= 3) {
		burstStored = e.data.i32[0];
		burstReplayed = e.data.i32[1];
		burstDropped = e.data.i32[2];
	}
	if (ACameraMetadata_getConstEntry(result, kBurstCapacityMs, &e) == ACAMERA_OK && e.count)
		burstCapacityMs = e.data.i32[0];
	burstResults++;
}

static void onCaptureCompleted(void *ctx, ACameraCaptureSession *, ACaptureRequest *,
			       const ACameraMetadata *m)
{
	if (!ctx)
		return;
	ACameraMetadata_const_entry e;
	int ae = -1, af = -1, iso = -1;
	int64_t exp = -1;
	if (!ACameraMetadata_getConstEntry(m, ACAMERA_CONTROL_AE_STATE, &e)) ae = e.data.u8[0];
	if (!ACameraMetadata_getConstEntry(m, ACAMERA_CONTROL_AF_STATE, &e)) af = e.data.u8[0];
	if (!ACameraMetadata_getConstEntry(m, ACAMERA_SENSOR_SENSITIVITY, &e)) iso = e.data.i32[0];
	if (!ACameraMetadata_getConstEntry(m, ACAMERA_SENSOR_EXPOSURE_TIME, &e)) exp = e.data.i64[0];
	printf("still result: ae %d af %d iso %d exposure %lld ns\n", ae, af, iso, (long long)exp);
}

static int lastAf = -1, afFrames;
static void onAfResult(void *, ACameraCaptureSession *, ACaptureRequest *, const ACameraMetadata *m)
{
	ACameraMetadata_const_entry e;
	int af = -1, mode = -1;
	float dist = -1;
	if (!ACameraMetadata_getConstEntry(m, ACAMERA_CONTROL_AF_STATE, &e)) af = e.data.u8[0];
	if (!ACameraMetadata_getConstEntry(m, ACAMERA_CONTROL_AF_MODE, &e)) mode = e.data.u8[0];
	if (!ACameraMetadata_getConstEntry(m, ACAMERA_LENS_FOCUS_DISTANCE, &e)) dist = e.data.f[0];
	std::lock_guard<std::mutex> l(lock);
	afFrames++;
	if (af != lastAf)
		printf("  frame %d: af mode %d state %d lens %.2f dioptres\n", afFrames, mode, af, dist);
	lastAf = af;
	cv.notify_all();
}

/* LOCKTEST: what the last results said, and how even their timestamps are */
static struct {
	int n, ae, awb, faces;
	double product;
	float gains[4];
	int64_t lastTs, minD, maxD, age;
} lk;
static void onLockResult(void *, ACameraCaptureSession *, ACaptureRequest *, const ACameraMetadata *m)
{
	ACameraMetadata_const_entry e;
	int64_t exp = 0, ts = 0;
	int iso = 0;
	std::lock_guard<std::mutex> l(lock);
	if (!ACameraMetadata_getConstEntry(m, ACAMERA_CONTROL_AE_STATE, &e)) lk.ae = e.data.u8[0];
	if (!ACameraMetadata_getConstEntry(m, ACAMERA_CONTROL_AWB_STATE, &e)) lk.awb = e.data.u8[0];
	if (!ACameraMetadata_getConstEntry(m, ACAMERA_SENSOR_SENSITIVITY, &e)) iso = e.data.i32[0];
	if (!ACameraMetadata_getConstEntry(m, ACAMERA_SENSOR_EXPOSURE_TIME, &e)) exp = e.data.i64[0];
	if (!ACameraMetadata_getConstEntry(m, ACAMERA_SENSOR_TIMESTAMP, &e)) ts = e.data.i64[0];
	if (!ACameraMetadata_getConstEntry(m, ACAMERA_COLOR_CORRECTION_GAINS, &e) && e.count == 4)
		memcpy(lk.gains, e.data.f, sizeof(lk.gains));
	lk.faces = -1;
	if (!ACameraMetadata_getConstEntry(m, ACAMERA_STATISTICS_FACE_RECTANGLES, &e))
		lk.faces = e.count / 4;
	lk.product = exp / 1e3 * iso / 100.0;
	timespec b;
	clock_gettime(CLOCK_BOOTTIME, &b);
	lk.age = b.tv_sec * 1000000000LL + b.tv_nsec - ts;
	if (lk.n > 0 && lk.lastTs) {
		const int64_t d = ts - lk.lastTs;
		lk.minD = lk.n == 1 ? d : std::min(lk.minD, d);
		lk.maxD = lk.n == 1 ? d : std::max(lk.maxD, d);
	}
	lk.lastTs = ts;
	lk.n++;
	cv.notify_all();
}

/* RAWTEST: mean and deviation of each Bayer channel over the middle of the raw frames */
static struct {
	int n;
	double mean[4], dev[4];
} rw;
static void onRaw(void *, AImageReader *r)
{
	AImage *img = nullptr;
	if (AImageReader_acquireLatestImage(r, &img) != AMEDIA_OK || !img)
		return;
	uint8_t *data = nullptr;
	int len = 0, stride = 0, w = 0, h = 0;
	AImage_getPlaneData(img, 0, &data, &len);
	AImage_getPlaneRowStride(img, 0, &stride);
	AImage_getWidth(img, &w);
	AImage_getHeight(img, &h);
	double sum[4] = {}, sq[4] = {};
	long count = 0;
	for (int y = h / 4 & ~1; y < h * 3 / 4; y += 8) {
		for (int x = w / 4 & ~1; x < w * 3 / 4; x += 8) {
			for (int c = 0; c < 4; c++) {
				uint16_t v;
				memcpy(&v, data + size_t(y + (c >> 1)) * stride + 2 * (x + (c & 1)), 2);
				sum[c] += v;
				sq[c] += double(v) * v;
			}
			count++;
		}
	}
	AImage_delete(img);
	std::lock_guard<std::mutex> l(lock);
	for (int c = 0; c < 4; c++) {
		rw.mean[c] = sum[c] / count;
		rw.dev[c] = sqrt(std::max(0.0, sq[c] / count - rw.mean[c] * rw.mean[c]));
	}
	rw.n++;
	cv.notify_all();
}

static AImageReader *reader(int w, int h, int fmt, uint64_t usage, int max,
			    AImageReader_ImageCallback cb, ANativeWindow **win)
{
	AImageReader *r = nullptr;
	if (AImageReader_newWithUsage(w, h, fmt, usage, max, &r) != AMEDIA_OK) {
		printf("reader %dx%d 0x%x failed\n", w, h, fmt);
		exit(1);
	}
	AImageReader_ImageListener l = { nullptr, cb };
	AImageReader_setImageListener(r, &l);
	AImageReader_getWindow(r, win);
	return r;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, nullptr, _IOLBF, 0);
	/* cameraserver dequeues the ImageReaders' buffers from us over binder */
	/* (not in the public NDK: from libbinder_ndk at run time) */
	if (void *b = dlopen("libbinder_ndk.so", RTLD_NOW)) {
		auto start = (void (*)())dlsym(b, "ABinderProcess_startThreadPool");
		if (start)
			start();
		else
			printf("no ABinderProcess_startThreadPool\n");
	}
	if (getenv("GYROTEST")) {
		/* the gyroscope's events as an application gets them: their rate, and
		 * their timestamps against CLOCK_BOOTTIME (what a camera with timestamp
		 * source REALTIME stamps its frames with) */
		ASensorManager *sm = ASensorManager_getInstanceForPackage("camtest");
		const ASensor *gyro = ASensorManager_getDefaultSensor(sm, ASENSOR_TYPE_GYROSCOPE);
		ALooper *looper = ALooper_prepare(0);
		ASensorEventQueue *q = ASensorManager_createEventQueue(sm, looper, 1, nullptr, nullptr);
		if (!gyro || ASensorEventQueue_registerSensor(q, gyro, 5000, 0)) {
			printf("no gyroscope\n");
			return 1;
		}
		int n = 0;
		int64_t first = 0, last = 0, minAge = INT64_MAX, maxAge = INT64_MIN, maxGap = 0;
		const double end = now() + 3;
		while (now() < end) {
			ALooper_pollOnce(100, nullptr, nullptr, nullptr);
			ASensorEvent ev[32];
			ssize_t got;
			while ((got = ASensorEventQueue_getEvents(q, ev, 32)) > 0) {
				timespec b;
				clock_gettime(CLOCK_BOOTTIME, &b);
				const int64_t boot = b.tv_sec * 1000000000LL + b.tv_nsec;
				for (ssize_t i = 0; i < got; i++) {
					const int64_t t = ev[i].timestamp;
					if (!first) first = t;
					if (last) maxGap = std::max(maxGap, t - last);
					last = t;
					minAge = std::min(minAge, boot - t);
					maxAge = std::max(maxAge, boot - t);
					n++;
				}
			}
		}
		/* and through a direct channel into a hardware buffer, as fast as it goes */
		ASensorEventQueue_disableSensor(q, gyro);
		const int level = ASensor_getHighestDirectReportRateLevel(gyro);
		const size_t bytes = 104 * 2000;
		AHardwareBuffer_Desc bd = {};
		bd.width = bytes;
		bd.height = 1;
		bd.layers = 1;
		bd.format = AHARDWAREBUFFER_FORMAT_BLOB;
		bd.usage = AHARDWAREBUFFER_USAGE_SENSOR_DIRECT_DATA | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN;
		AHardwareBuffer *hb = nullptr;
		int ch = -1, token = -1;
		if (level > 0 && !AHardwareBuffer_allocate(&bd, &hb))
			ch = ASensorManager_createHardwareBufferDirectChannel(sm, hb, bytes);
		if (ch > 0)
			token = ASensorManager_configureDirectReport(sm, gyro, ch, level);
		printf("direct channel: rate level %d, channel %d, token %d\n", level, ch, token);
		if (token > 0) {
			sleep(2);
			ASensorManager_configureDirectReport(sm, nullptr, ch, ASENSOR_DIRECT_RATE_STOP);
			void *mem = nullptr;
			if (!AHardwareBuffer_lock(hb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, nullptr, &mem)) {
				int records = 0;
				int64_t t0 = 0, t1 = 0;
				uint32_t top = 0;
				float last[3] = {};
				for (size_t o = 0; o + 104 <= bytes; o += 104) {
					int32_t head[3];
					uint32_t counter;
					int64_t t;
					memcpy(head, (uint8_t *)mem + o, 12);
					memcpy(&counter, (uint8_t *)mem + o + 12, 4);
					memcpy(&t, (uint8_t *)mem + o + 16, 8);
					if (head[0] != 104 || head[1] != token)
						continue;
					records++;
					if (!t0 || t < t0) t0 = t;
					if (t > t1) t1 = t;
					if (counter > top) {
						top = counter;
						memcpy(last, (uint8_t *)mem + o + 24, 12);
					}
				}
				timespec b;
				clock_gettime(CLOCK_BOOTTIME, &b);
				printf("direct channel: %d records in 2 s (%.1f a second), counter %u, last "
				       "%.4f %.4f %.4f rad/s, %.1f ms before now\n", records,
				       records > 1 ? (records - 1) / ((t1 - t0) / 1e9) : 0.0, top, last[0],
				       last[1], last[2], (b.tv_sec * 1000000000LL + b.tv_nsec - t1) / 1e6);
				AHardwareBuffer_unlock(hb, nullptr);
			}
		}
		if (ch > 0)
			ASensorManager_destroyDirectChannel(sm, ch);
		printf("gyroscope: %d events, %.1f a second, largest gap %.1f ms; behind CLOCK_BOOTTIME "
		       "by %.1f .. %.1f ms\n", n, n > 1 ? (n - 1) / ((last - first) / 1e9) : 0.0,
		       maxGap / 1e6, minAge / 1e6, maxAge / 1e6);
		return 0;
	}
	ACameraManager *mgr = ACameraManager_create();
	ACameraIdList *ids = nullptr;
	ACameraManager_getCameraIdList(mgr, &ids);
	for (int i = 0; ids && i < ids->numCameras; i++) {
		ACameraMetadata *ch = nullptr;
		ACameraManager_getCameraCharacteristics(mgr, ids->cameraIds[i], &ch);
		ACameraMetadata_const_entry e;
		int facing = -1, level = -1;
		if (ch && !ACameraMetadata_getConstEntry(ch, ACAMERA_LENS_FACING, &e)) facing = e.data.u8[0];
		if (ch && !ACameraMetadata_getConstEntry(ch, ACAMERA_INFO_SUPPORTED_HARDWARE_LEVEL, &e))
			level = e.data.u8[0];
		printf("camera %s: facing %d level %d\n", ids->cameraIds[i], facing, level);
		if (ch) ACameraMetadata_free(ch);
	}
	if (argc < 6)
		return 0;
	const char *id = argv[1];
	int pw = atoi(argv[2]), ph = atoi(argv[3]), frames = atoi(argv[4]);
	prefix = argv[5];
	int jw = argc > 7 ? atoi(argv[6]) : 0, jh = argc > 7 ? atoi(argv[7]) : 0;

	ACameraDevice_StateCallbacks dcb = { nullptr, onDisconnected, onError };
	ACameraDevice *dev = nullptr;
	camera_status_t st = ACameraManager_openCamera(mgr, id, &dcb, &dev);
	if (st) {
		printf("open %s: %d\n", id, st);
		return 1;
	}
	if (!jw) {
		ACameraMetadata *ch = nullptr;
		ACameraManager_getCameraCharacteristics(mgr, id, &ch);
		ACameraMetadata_const_entry e;
		ACameraMetadata_getConstEntry(ch, ACAMERA_SENSOR_INFO_ACTIVE_ARRAY_SIZE, &e);
		jw = e.data.i32[2];
		jh = e.data.i32[3];
		ACameraMetadata_free(ch);
	}

	ANativeWindow *wp, *wy, *wj;
	AImageReader *rp = reader(pw, ph, AIMAGE_FORMAT_PRIVATE,
				  AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
					  AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN,
				  4, onPrivate, &wp);
	AImageReader *ry = reader(640, 480, AIMAGE_FORMAT_YUV_420_888,
				  AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, 4, onYuv, &wy);
	AImageReader *rj = reader(jw, jh, AIMAGE_FORMAT_JPEG, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN,
				  2, onJpeg, &wj);
	(void)rp; (void)ry; (void)rj;

	if (getenv("RAWTEST")) {
		/*
		 * The raw frames' levels by channel at manual exposures: the black
		 * level and the noise when it is dark, RAWTEST="iso:us iso:us ..."
		 */
		ACameraMetadata *ch = nullptr;
		ACameraManager_getCameraCharacteristics(mgr, id, &ch);
		ACameraMetadata_const_entry e;
		int rwid = 0, rhei = 0;
		if (!ACameraMetadata_getConstEntry(ch, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, &e))
			for (uint32_t i = 0; i + 3 < e.count; i += 4)
				if (e.data.i32[i] == AIMAGE_FORMAT_RAW16 && !e.data.i32[i + 3] && !rwid) {
					rwid = e.data.i32[i + 1];
					rhei = e.data.i32[i + 2];
				}
		ACameraMetadata_free(ch);
		if (!rwid) {
			printf("no RAW16 stream\n");
			return 1;
		}
		ANativeWindow *wr;
		reader(rwid, rhei, AIMAGE_FORMAT_RAW16, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, 3, onRaw, &wr);
		ACaptureSessionOutputContainer *ro;
		ACaptureSessionOutputContainer_create(&ro);
		ACaptureSessionOutput *o1, *o2;
		ACaptureSessionOutput_create(wp, &o1);
		ACaptureSessionOutput_create(wr, &o2);
		ACaptureSessionOutputContainer_add(ro, o1);
		ACaptureSessionOutputContainer_add(ro, o2);
		ACameraOutputTarget *t1, *t2;
		ACameraOutputTarget_create(wp, &t1);
		ACameraOutputTarget_create(wr, &t2);
		ACameraCaptureSession_stateCallbacks rscb = {};
		ACameraCaptureSession *rs = nullptr;
		if (ACameraDevice_createCaptureSession(dev, ro, &rscb, &rs)) {
			printf("raw session failed\n");
			return 1;
		}
		printf("raw %dx%d; channels in the frame's order (2x2)\n", rwid, rhei);
		std::string list = getenv("RAWTEST");
		for (size_t at = 0; at < list.size();) {
			size_t end = list.find(' ', at);
			if (end == std::string::npos)
				end = list.size();
			int iso = 100;
			long us = 1000;
			sscanf(list.substr(at, end - at).c_str(), "%d:%ld", &iso, &us);
			at = end + 1;
			ACaptureRequest *rep;
			ACameraDevice_createCaptureRequest(dev, TEMPLATE_PREVIEW, &rep);
			ACaptureRequest_addTarget(rep, t1);
			ACaptureRequest_addTarget(rep, t2);
			uint8_t off = ACAMERA_CONTROL_AE_MODE_OFF;
			ACaptureRequest_setEntry_u8(rep, ACAMERA_CONTROL_AE_MODE, 1, &off);
			int32_t sens = iso;
			int64_t ns = us * 1000LL;
			ACaptureRequest_setEntry_i32(rep, ACAMERA_SENSOR_SENSITIVITY, 1, &sens);
			ACaptureRequest_setEntry_i64(rep, ACAMERA_SENSOR_EXPOSURE_TIME, 1, &ns);
			ACameraCaptureSession_captureCallbacks rcb = {};
			rcb.onCaptureFailed = onCaptureFailed;
			ACameraCaptureSession_setRepeatingRequest(rs, &rcb, 1, &rep, nullptr);
			usleep(700000);
			std::unique_lock<std::mutex> l(lock);
			rw.n = 0;
			cv.wait_for(l, std::chrono::seconds(10), [] { return rw.n >= 12; });
			printf("ISO %5d %6ld us: mean %7.2f %7.2f %7.2f %7.2f  deviation %6.2f %6.2f %6.2f %6.2f\n",
			       iso, us, rw.mean[0], rw.mean[1], rw.mean[2], rw.mean[3], rw.dev[0],
			       rw.dev[1], rw.dev[2], rw.dev[3]);
			l.unlock();
			ACaptureRequest_free(rep);
		}
		ACameraCaptureSession_stopRepeating(rs);
		ACameraCaptureSession_close(rs);
		ACameraDevice_close(dev);
		ACameraManager_delete(mgr);
		return 0;
	}
	ACaptureSessionOutputContainer *outs;
	ACaptureSessionOutputContainer_create(&outs);
	ACaptureSessionOutput *op, *oy, *oj;
	ACaptureSessionOutput_create(wp, &op);
	ACaptureSessionOutput_create(wy, &oy);
	ACaptureSessionOutput_create(wj, &oj);
	ACaptureSessionOutputContainer_add(outs, op);
	ACaptureSessionOutputContainer_add(outs, oy);
	ACaptureSessionOutputContainer_add(outs, oj);
	ACameraOutputTarget *tp, *ty, *tj;
	ACameraOutputTarget_create(wp, &tp);
	ACameraOutputTarget_create(wy, &ty);
	ACameraOutputTarget_create(wj, &tj);

	ACameraCaptureSession_stateCallbacks scb = {};
	ACameraCaptureSession *session = nullptr;
	double t0 = now();
	st = ACameraDevice_createCaptureSession(dev, outs, &scb, &session);
	if (st) {
		printf("session: %d\n", st);
		return 1;
	}
	ACaptureRequest *preview;
	ACameraDevice_createCaptureRequest(dev, TEMPLATE_PREVIEW, &preview);
	ACaptureRequest_addTarget(preview, tp);
	ACaptureRequest_addTarget(preview, ty);
	if (getenv("TORCH")) {
		uint8_t torch = ACAMERA_FLASH_MODE_TORCH;
		ACaptureRequest_setEntry_u8(preview, ACAMERA_FLASH_MODE, 1, &torch);
	}
	ACameraCaptureSession_captureCallbacks ccb = {};
	ccb.onCaptureFailed = onCaptureFailed;
	ACameraCaptureSession_setRepeatingRequest(session, &ccb, 1, &preview, nullptr);
	{
		std::unique_lock<std::mutex> l(lock);
		cv.wait_for(l, std::chrono::seconds(30), [&] { return previewFrames >= frames; });
		printf("%d preview frames, %d yuv, first after %.2f s, %.1f fps (timestamps)\n",
		       previewFrames, yuvFrames, now() - t0,
		       previewFrames > 1 ? (previewFrames - 1) / ((lastTs - firstTs) / 1e9) : 0.0);
	}

	if (getenv("LOCKTEST")) {
		/*
		 * AE / AWB lock against a scene that changes (the torch), face
		 * detection on, the results' timestamps: free, locked + torch,
		 * torch and free again, without the torch
		 */
		ACameraCaptureSession_captureCallbacks lcb = {};
		lcb.onCaptureCompleted = onLockResult;
		lcb.onCaptureFailed = onCaptureFailed;
		const struct {
			const char *name;
			bool locked, torch;
		} phases[] = { { "free", false, false }, { "locked", true, false },
			       { "locked + torch", true, true }, { "free + torch", false, true },
			       { "free", false, false } };
		for (const auto &ph : phases) {
			ACaptureRequest *rep;
			ACameraDevice_createCaptureRequest(dev, TEMPLATE_PREVIEW, &rep);
			ACaptureRequest_addTarget(rep, tp);
			ACaptureRequest_addTarget(rep, ty);
			uint8_t v = ph.locked;
			ACaptureRequest_setEntry_u8(rep, ACAMERA_CONTROL_AE_LOCK, 1, &v);
			ACaptureRequest_setEntry_u8(rep, ACAMERA_CONTROL_AWB_LOCK, 1, &v);
			v = ph.torch ? ACAMERA_FLASH_MODE_TORCH : ACAMERA_FLASH_MODE_OFF;
			ACaptureRequest_setEntry_u8(rep, ACAMERA_FLASH_MODE, 1, &v);
			v = ACAMERA_STATISTICS_FACE_DETECT_MODE_SIMPLE;
			ACaptureRequest_setEntry_u8(rep, ACAMERA_STATISTICS_FACE_DETECT_MODE, 1, &v);
			ACameraCaptureSession_setRepeatingRequest(session, &lcb, 1, &rep, nullptr);
			/* the requests in flight are the phase before's */
			usleep(400000);
			std::unique_lock<std::mutex> l(lock);
			lk.n = 0;
			cv.wait_for(l, std::chrono::seconds(10), [] { return lk.n >= 75; });
			printf("%-15s: %d results, exposure x gain %.0f us, gains %.3f %.3f, ae %d awb %d, "
			       "faces %d; timestamps %.2f .. %.2f ms apart, %.1f ms old\n",
			       ph.name, lk.n, lk.product, lk.gains[0], lk.gains[3], lk.ae, lk.awb,
			       lk.faces, lk.minD / 1e6, lk.maxD / 1e6, lk.age / 1e6);
			l.unlock();
			ACaptureRequest_free(rep);
		}
		ACameraCaptureSession_stopRepeating(session);
		ACameraCaptureSession_close(session);
		ACameraDevice_close(dev);
		ACameraManager_delete(mgr);
		return 0;
	}
	if (getenv("AFTEST")) {
		/* tap to focus as CameraX does it: AUTO, a region, a trigger */
		ACameraMetadata *ch = nullptr;
		ACameraManager_getCameraCharacteristics(mgr, id, &ch);
		ACameraMetadata_const_entry e;
		ACameraMetadata_getConstEntry(ch, ACAMERA_SENSOR_INFO_ACTIVE_ARRAY_SIZE, &e);
		int32_t aw = e.data.i32[2], ah = e.data.i32[3];
		ACameraMetadata_free(ch);
		int32_t region[5] = { aw * 2 / 5, ah * 2 / 5, aw * 3 / 5, ah * 3 / 5, 1000 };
		uint8_t autoMode = ACAMERA_CONTROL_AF_MODE_AUTO, idle = ACAMERA_CONTROL_AF_TRIGGER_IDLE,
			start = ACAMERA_CONTROL_AF_TRIGGER_START;
		ACaptureRequest *rep;
		ACameraDevice_createCaptureRequest(dev, TEMPLATE_PREVIEW, &rep);
		ACaptureRequest_addTarget(rep, tp);
		ACaptureRequest_setEntry_u8(rep, ACAMERA_CONTROL_AF_MODE, 1, &autoMode);
		ACaptureRequest_setEntry_u8(rep, ACAMERA_CONTROL_AF_TRIGGER, 1, &idle);
		ACaptureRequest_setEntry_i32(rep, ACAMERA_CONTROL_AF_REGIONS, 5, region);
		ACameraCaptureSession_captureCallbacks acb = {};
		acb.onCaptureCompleted = onAfResult;
		printf("AF: AUTO + region centre, trigger\n");
		ACameraCaptureSession_setRepeatingRequest(session, &acb, 1, &rep, nullptr);
		ACaptureRequest *trig;
		ACameraDevice_createCaptureRequest(dev, TEMPLATE_PREVIEW, &trig);
		ACaptureRequest_addTarget(trig, tp);
		ACaptureRequest_setEntry_u8(trig, ACAMERA_CONTROL_AF_MODE, 1, &autoMode);
		ACaptureRequest_setEntry_u8(trig, ACAMERA_CONTROL_AF_TRIGGER, 1, &start);
		ACaptureRequest_setEntry_i32(trig, ACAMERA_CONTROL_AF_REGIONS, 5, region);
		ACameraCaptureSession_capture(session, &acb, 1, &trig, nullptr);
		{
			std::unique_lock<std::mutex> l(lock);
			int until = afFrames + 90;
			cv.wait_for(l, std::chrono::seconds(6), [&] { return afFrames >= until; });
		}
	}

	if (const char *vpath = getenv("VIDEO")) {
		/* camera -> encoder input surface -> H.264 -> MP4, as CameraX records */
		ACameraCaptureSession_stopRepeating(session);
		ACameraCaptureSession_close(session);
		AMediaFormat *f = AMediaFormat_new();
		/* VMIME=video/hevc, VBITRATE=<bit/s>: the codec and its rate (H.264, 17 Mbit/s) */
		const char *mime = getenv("VMIME") ? getenv("VMIME") : "video/avc";
		AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, mime);
		/* VSIZE=1280x720: the recording's size (1920x1080) */
		int vw = 1920, vh = 1080;
		if (const char *vs = getenv("VSIZE"))
			sscanf(vs, "%dx%d", &vw, &vh);
		AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_WIDTH, vw);
		AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_HEIGHT, vh);
		AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_BIT_RATE,
				      getenv("VBITRATE") ? atoi(getenv("VBITRATE")) : 17000000);
		/* FPS=60: the frame rate range as a session parameter (the sensor's fast mode) */
		const int32_t fps = getenv("FPS") ? atoi(getenv("FPS")) : 30;
		AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_FRAME_RATE, fps);
		AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, 1);
		AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_COLOR_FORMAT, 0x7f000789 /* surface */);
		AMediaCodec *enc = AMediaCodec_createEncoderByType(mime);
		if (!enc || AMediaCodec_configure(enc, f, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE)) {
			printf("encoder configure failed\n");
			return 1;
		}
		char *name = nullptr;
		AMediaCodec_getName(enc, &name);
		printf("encoder %s\n", name ? name : "?");
		ANativeWindow *ew = nullptr;
		AMediaCodec_createInputSurface(enc, &ew);
		AMediaCodec_start(enc);

		ACaptureSessionOutputContainer *vouts;
		ACaptureSessionOutputContainer_create(&vouts);
		ACaptureSessionOutput *ov;
		ACaptureSessionOutput_create(ew, &ov);
		ACaptureSessionOutputContainer_add(vouts, op);
		ACaptureSessionOutputContainer_add(vouts, ov);
		ACameraCaptureSession *vs = nullptr;
		ACameraOutputTarget *tv;
		ACameraOutputTarget_create(ew, &tv);
		ACaptureRequest *rec;
		ACameraDevice_createCaptureRequest(dev, TEMPLATE_RECORD, &rec);
		ACaptureRequest_addTarget(rec, tp);
		ACaptureRequest_addTarget(rec, tv);
		const int32_t range[2] = { fps, fps };
		if (getenv("FPS"))
			ACaptureRequest_setEntry_i32(rec, ACAMERA_CONTROL_AE_TARGET_FPS_RANGE, 2, range);
		if (getenv("FPS")
			    ? ACameraDevice_createCaptureSessionWithSessionParameters(dev, vouts, rec,
										       &scb, &vs)
			    : ACameraDevice_createCaptureSession(dev, vouts, &scb, &vs)) {
			printf("video session failed\n");
			return 1;
		}
		/*
		 * BURST=<seconds>: a raw burst first, with the viewfinder alone
		 * (the HAL stores the sensor's frames), then the recording made
		 * of its replay, until the HAL says it is through.
		 */
		const double burstSeconds = getenv("BURST") ? atof(getenv("BURST")) : 0;
		ACameraCaptureSession_captureCallbacks bcb = {};
		bcb.onCaptureCompleted = onBurstResult;
		if (burstSeconds > 0) {
			ACaptureRequest *view;
			ACameraDevice_createCaptureRequest(dev, TEMPLATE_RECORD, &view);
			ACaptureRequest_addTarget(view, tp);
			if (getenv("FPS"))
				ACaptureRequest_setEntry_i32(view, ACAMERA_CONTROL_AE_TARGET_FPS_RANGE, 2,
							     range);
			int32_t mode = 0;
			camera_status_t bs = ACaptureRequest_setEntry_i32(view, kBurstMode, 1, &mode);
			ACameraCaptureSession_setRepeatingRequest(vs, &bcb, 1, &view, nullptr);
			double b0 = now();
			while (now() - b0 < 1.5)
				usleep(10000);
			printf("burst: tag set %d, capacity %.1f s before\n", bs, burstCapacityMs / 1000.0);
			mode = 1;
			ACaptureRequest_setEntry_i32(view, kBurstMode, 1, &mode);
			ACameraCaptureSession_setRepeatingRequest(vs, &bcb, 1, &view, nullptr);
			b0 = now();
			int before = burstResults;
			while (now() - b0 < burstSeconds)
				usleep(10000);
			printf("burst: capture %.1f s, viewfinder %.1f fps, state %d, %d stored, %d "
			       "dropped, %.1f s left\n", now() - b0, (burstResults - before) / (now() - b0),
			       burstState.load(), burstStored.load(), burstDropped.load(),
			       burstCapacityMs / 1000.0);
			mode = 2;
			ACaptureRequest_setEntry_i32(rec, kBurstMode, 1, &mode);
		}
		ACameraCaptureSession_setRepeatingRequest(vs, burstSeconds > 0 ? &bcb : nullptr, 1, &rec,
							  nullptr);

		int fd = open(vpath, O_CREAT | O_TRUNC | O_RDWR, 0644);
		AMediaMuxer *mux = AMediaMuxer_new(fd, AMEDIAMUXER_OUTPUT_FORMAT_MPEG_4);
		ssize_t track = -1;
		int frames = 0;
		int64_t firstPts = -1, lastPts = 0;
		double t0 = now();
		int seenReplay = 0;
		while (burstSeconds > 0 ? now() - t0 < 600.0 : now() - t0 < 6.0) {
			if (burstSeconds > 0) {
				/* through: the HAL was replaying and is idle again */
				if (burstState == 3)
					seenReplay = 1;
				if (seenReplay && burstState == 0)
					break;
				if (!seenReplay && now() - t0 > 20.0)
					break;
			}
			AMediaCodecBufferInfo info;
			ssize_t i = AMediaCodec_dequeueOutputBuffer(enc, &info, 100000);
			if (i == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
				AMediaFormat *of = AMediaCodec_getOutputFormat(enc);
				track = AMediaMuxer_addTrack(mux, of);
				AMediaMuxer_start(mux);
				AMediaFormat_delete(of);
			} else if (i >= 0) {
				size_t size;
				uint8_t *buf = AMediaCodec_getOutputBuffer(enc, i, &size);
				if (track >= 0 && info.size > 0 && !(info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG)) {
					AMediaMuxer_writeSampleData(mux, track, buf, &info);
					if (firstPts < 0)
						firstPts = info.presentationTimeUs;
					lastPts = info.presentationTimeUs;
					frames++;
				}
				AMediaCodec_releaseOutputBuffer(enc, i, false);
			}
		}
		ACameraCaptureSession_stopRepeating(vs);
		ACameraCaptureSession_close(vs);
		AMediaCodec_signalEndOfInputStream(enc);
		AMediaCodec_stop(enc);
		if (track >= 0)
			AMediaMuxer_stop(mux);
		AMediaMuxer_delete(mux);
		close(fd);
		if (burstSeconds > 0)
			printf("burst: replay took %.1f s, %d stored, %d replayed, %d dropped\n",
			       now() - t0, burstStored.load(), burstReplayed.load(), burstDropped.load());
		printf("video: %d frames, %.1f fps (pts) -> %s\n", frames,
		       frames > 1 ? (frames - 1) / ((lastPts - firstPts) / 1e6) : 0.0, vpath);
		ACameraDevice_close(dev);
		return 0;
	}

	ACaptureRequest *still;
	ACameraDevice_createCaptureRequest(dev, TEMPLATE_STILL_CAPTURE, &still);
	ACaptureRequest_addTarget(still, tp);
	ACaptureRequest_addTarget(still, tj);
	int32_t orientation = 90;
	ACaptureRequest_setEntry_i32(still, ACAMERA_JPEG_ORIENTATION, 1, &orientation);
	ACameraCaptureSession_captureCallbacks scb2 = {};
	scb2.context = (void *)1;
	scb2.onCaptureCompleted = onCaptureCompleted;
	scb2.onCaptureFailed = onCaptureFailed;
	double ts = now();
	ACameraCaptureSession_capture(session, &scb2, 1, &still, nullptr);
	{
		std::unique_lock<std::mutex> l(lock);
		cv.wait_for(l, std::chrono::seconds(20), [] { return jpegFrames > 0; });
		printf("still: %s after %.2f s\n", jpegFrames ? "jpeg" : "NOTHING", now() - ts);
	}
	ACameraCaptureSession_stopRepeating(session);
	ACameraCaptureSession_close(session);
	ACameraDevice_close(dev);
	ACameraManager_delete(mgr);
	return 0;
}
