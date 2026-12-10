/*
 * czcam: the cezanne camera engine. A C interface over libcamera (simple
 * pipeline + software ISP), so the camera HAL (built by Soong against the
 * platform's libc++) never sees libcamera's C++ API (built with the NDK's
 * libc++). One processed stream per camera, ABGR8888 (Android RGBA_8888)
 * in dma-bufs the engine allocates; the HAL scales / converts from there.
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CZCAM_MAX_BUFFERS	8

enum czcam_location {
	CZCAM_FRONT = 0,
	CZCAM_BACK = 1,
	CZCAM_EXTERNAL = 2,
};

struct czcam_info {
	char id[128];			/* libcamera's camera id */
	char model[32];			/* sensor model (properties::Model) */
	int location;			/* enum czcam_location */
	int rotation;			/* properties::Rotation, degrees */
	int pixel_array[2];		/* width, height */
	int active_area[4];		/* x, y, width, height */
	int unit_cell_nm[2];		/* 0 if unknown */
	int max_size[2];		/* largest processed output */
	int min_size[2];		/* smallest processed output */
	int64_t frame_duration_us[2];	/* min, max (0 if unknown) */
	int has_af;			/* AfMode + LensPosition */
	float lens_max_dioptres;	/* LensPosition maximum */
	int mono;			/* monochrome sensor without the ISP: raw
					 * frames turned grey RGBA by the engine,
					 * which also runs exposure / gain */
	int has_exposure;		/* manual exposure / gain and AE bias */
	int has_lock;			/* AE and AWB locks */
	int raw_size[2];		/* the sensor's Bayer frame, 0 if none */
	uint32_t raw_fourcc;		/* DRM / V4L2 fourcc of it (16 bits a pixel) */
	/*
	 * A second, larger sensor mode (the IMX682's 9248x6944 at 7.8 fps):
	 * its processed and raw sizes, 0 if there is none. max_size / raw_size
	 * are the default (smallest) mode's; a configure beyond max_size
	 * switches the sensor to this one.
	 */
	int full_size[2];
	int full_raw_size[2];
	/*
	 * Faster modes with smaller frames, the larger first (the IMX682's
	 * 4624x2600 at 60 fps: the default frame's middle rows; 2312x1736
	 * at 120 fps: the whole field; 1920x1080 at 240 fps: the middle
	 * 3840x2160 of the default frame), 0 where there is none;
	 * czcam_want_fast(1, 2 or 3) before a configure switches the
	 * sensor to one.
	 */
	int fast_size[2];
	int fast_raw_size[2];
	int fast2_size[2];
	int fast2_raw_size[2];
	int fast3_size[2];
	int fast3_raw_size[2];
	/*
	 * A mode nearly the default one's size that is the middle of the
	 * full mode's frame at its resolution (the IMX682's 4608x3456 of
	 * 9248x6944, 15.6 fps): "2x" without interpolation. 0 if there is
	 * none; czcam_want_tele() before a configure switches to it.
	 */
	int tele_size[2];
	int tele_raw_size[2];
};

/* request controls; fields apply when their bit is set in mask */
enum {
	CZCAM_CTL_AF_MODE	= 1 << 0,
	CZCAM_CTL_AF_TRIGGER	= 1 << 1,
	CZCAM_CTL_AF_WINDOW	= 1 << 2,
	CZCAM_CTL_LENS_POSITION	= 1 << 3,
	CZCAM_CTL_EXPOSURE	= 1 << 4,	/* exposure_us, gain */
	CZCAM_CTL_EV		= 1 << 5,
	/* this frame through the ISP's second pass (noise reduction,
	 * sharpening) whatever the mode: a frame that becomes a still */
	CZCAM_CTL_HIGH_QUALITY	= 1 << 6,
	CZCAM_CTL_LOOK		= 1 << 7,	/* style, local_tone, denoise, sharpen */
	CZCAM_CTL_LOCK		= 1 << 8,	/* ae_lock, awb_lock */
};

enum czcam_af_mode { CZCAM_AF_MANUAL = 0, CZCAM_AF_AUTO = 1, CZCAM_AF_CONTINUOUS = 2 };
enum czcam_af_trigger { CZCAM_AF_START = 0, CZCAM_AF_CANCEL = 1 };
enum czcam_af_state { CZCAM_AF_IDLE = 0, CZCAM_AF_SCANNING = 1, CZCAM_AF_FOCUSED = 2,
		      CZCAM_AF_FAILED = 3 };

struct czcam_controls {
	uint32_t mask;
	int af_mode;			/* enum czcam_af_mode */
	int af_trigger;			/* enum czcam_af_trigger */
	int af_window[4];		/* x, y, w, h in output pixels; w = 0: none */
	float lens_dioptres;		/* manual focus */
	/*
	 * manual exposure time and analogue gain (1 = none) from the next
	 * frames on, until changed; exposure_us 0: automatic exposure again.
	 * The sensor takes a few frames: the results tell what a frame had.
	 */
	int64_t exposure_us;
	float gain;
	float ev;			/* automatic exposure: target bias in EV */
	/*
	 * The look, from the next frames on until changed: the colour style
	 * (0 natural, 1 vivid, 2 classic, 3 monochrome) and the ISP's local
	 * tone mapping, noise reduction and sharpening on (1) or off (0)
	 */
	int style;
	int local_tone, denoise, sharpen;
	/*
	 * The automatic exposure / the white balance held where they are (1)
	 * or free again (0), from the next frames on until changed
	 */
	int ae_lock, awb_lock;
};

struct czcam_result {
	int64_t timestamp_ns;		/* start of exposure, CLOCK_MONOTONIC */
	uint32_t sequence;
	int64_t exposure_us;		/* -1 if unknown */
	float analogue_gain;		/* 0 if unknown */
	int colour_temperature;		/* 0 if unknown */
	int af_state;			/* enum czcam_af_state, -1 without AF */
	float lens_dioptres;		/* -1 if unknown */
	float colour_gains[2];		/* white balance: red, blue (0 if unknown) */
	int replayed;			/* a frame out of a burst's store (its own old
					 * timestamp), not the sensor's latest */
};

struct czcam_buffer {
	int fd;				/* owned by the engine */
	uint32_t offset;
	uint32_t stride;		/* bytes */
	uint32_t size;			/* bytes of the plane */
};

struct czcam_stream {
	int width, height;
	uint32_t fourcc;		/* DRM fourcc: AB24 = ABGR8888 */
	int buffer_count;
	struct czcam_buffer buffers[CZCAM_MAX_BUFFERS];
};

/*
 * complete: a queued request finished. status 0: buffer holds the frame
 * (the HAL owns it until czcam_release()); else -errno and buffer = -1.
 * Called on libcamera's thread: keep it short.
 */
struct czcam_callbacks {
	void (*complete)(void *user, uint64_t cookie, int status, int buffer,
			 const struct czcam_result *result);
};

struct czcam;

/* starts libcamera (once per process); returns the number of cameras or -errno */
int czcam_init(void);
int czcam_get_info(int index, struct czcam_info *info);

struct czcam *czcam_open(int index, const struct czcam_callbacks *cb, void *user);
/*
 * One processed stream covering width x height (the closest size the ISP
 * offers, same aspect as the sensor); max_buffers caps the allocation.
 * The camera must be stopped. Fills *stream (buffers stay valid until the
 * next configure or close).
 */
int czcam_configure(struct czcam *c, int width, int height, int max_buffers,
		    struct czcam_stream *stream);
/*
 * The sensor's raw frames next to the processed ones (before a configure;
 * 0 switches it off again): every request then also fills raw buffer
 * number <buffer>, the same index as its processed one. czcam_raw_stream()
 * after the configure: its buffers (16-bit Bayer as the sensor gives it).
 */
int czcam_want_raw(struct czcam *c, int enable);
int czcam_raw_stream(struct czcam *c, struct czcam_stream *stream);
/* a faster sensor mode for the next configure: 1 fast_size, 2 fast2_size, 3 fast3_size;
 * 0: off again */
int czcam_want_fast(struct czcam *c, int level);
/* the tele mode (tele_size) for the next configure; not together with a fast one */
int czcam_want_tele(struct czcam *c, int enable);
/*
 * Raw bursts: the sensor's frames at its full rate into a store (RAM,
 * then a file at path, compressed), for sensor modes faster than the ISP
 * or an encoder. While capturing, one frame in preview_every still takes
 * the ordinary way and answers a request (a viewfinder). After
 * czcam_burst_stop() (returns when the store is on storage) the stream is
 * an ordinary one again, until czcam_burst_replay(): from then the stored
 * frames answer the requests, in their order and with their own
 * timestamps, as fast as the ISP takes them; after the last one the
 * stream is the sensor's again and the file is gone (state 0).
 */
enum { CZCAM_BURST_IDLE = 0, CZCAM_BURST_CAPTURE = 1, CZCAM_BURST_STORED = 2,
       CZCAM_BURST_REPLAY = 3,
       /*
	* a stored burst left behind by an earlier stream of this camera in
	* the same sensor mode (the application went away before or while it
	* was replayed): czcam_burst_replay() replays it from its first frame
	*/
       CZCAM_BURST_PARKED = 4 };
struct czcam_burst_status {
	int state;
	int full;			/* a budget ran out: later frames were dropped */
	int64_t stored, dropped;	/* frames */
	int64_t replayed;
	int64_t file_bytes, ram_bytes;
	int64_t first_ns, last_ns;	/* timestamps of the first / last stored frame */
};
int czcam_burst_start(struct czcam *c, const char *path, int64_t ram_bytes, int64_t file_bytes,
		      int preview_every);
int czcam_burst_stop(struct czcam *c);
int czcam_burst_replay(struct czcam *c);
/*
 * Outside bursts only every n-th sensor frame goes through the ISP (n <= 1:
 * all of them): sensor modes the ISP cannot follow at the size wanted (4K
 * in the 60 fps mode), kept running at their rate for a burst. Set before
 * czcam_start() or while streaming.
 */
void czcam_live_every(struct czcam *c, int n);
/* gives up a burst in any state (a parked one too) */
void czcam_burst_cancel(struct czcam *c);
/*
 * Sets a burst aside for a later replay: a capture ends, a replay stops.
 * czcam_stop() / czcam_close() do the same, so a burst outlives the stream
 * (not the process: its file is gone with the next burst, or when whoever
 * owns the directory cleans it).
 */
void czcam_burst_park(struct czcam *c);
void czcam_burst_get(struct czcam *c, struct czcam_burst_status *st);
int czcam_start(struct czcam *c);
/* -EBUSY: no free buffer (all queued or held by the HAL) */
int czcam_queue(struct czcam *c, uint64_t cookie, const struct czcam_controls *ctl);
void czcam_release(struct czcam *c, int buffer);
/* completes the queued requests with -ECANCELED, waits for them */
int czcam_stop(struct czcam *c);
void czcam_close(struct czcam *c);

#ifdef __cplusplus
}
#endif
