package org.cezanne.ai;

import android.os.SharedMemory;
import org.cezanne.ai.IAiProgress;

/**
 * The Redmi K30 Ultra's APU networks for apps (the CezanneAi system app,
 * action org.cezanne.ai.BIND). Pictures: SharedMemory with height rows of
 * width * 3 bytes (RGB). Calls block until the job is done (one job runs at
 * a time): call them off the main thread. Errors: ServiceSpecificException
 * with ERROR_* codes.
 */
interface IAiService {
    const int VERSION = 1;
    const int ERROR_BAD_INPUT = 1;
    const int ERROR_NO_MEMORY = 2;
    const int ERROR_FAILED = 3;
    const int ERROR_UNAVAILABLE = 4;

    const int MODEL_OBJECTS = 0;
    const int MODEL_PEOPLE = 1;
    const int SEGMENT_SIZE = 320;
    const int DEPTH_SIZE = 256;

    int getVersion();

    /** Subject mask: SEGMENT_SIZE^2 float32 in [0, 1] into mask (input best SEGMENT_SIZE square). */
    void segment(in SharedMemory rgb, int width, int height, int model, in SharedMemory mask);

    /** Relative inverse depth (larger = nearer): DEPTH_SIZE^2 float32 (input best DEPTH_SIZE square). */
    void depth(in SharedMemory rgb, int width, int height, in SharedMemory depth);

    /**
     * Portrait: the background blurred around the subject (mask + depth on
     * the APU), on a YUV 4:2:0 picture in I420 layout (Y rows, then U and V
     * at half resolution, no padding, even sizes) into result (same layout).
     * rotation: degrees clockwise that make the picture upright; strength:
     * blur radius scale (1: ~1.8 % of the width). Returns the subject's share
     * of the picture; 0: none found, result = the picture. Seconds.
     */
    float portrait(in SharedMemory i420, int width, int height, int rotation, int model,
            float strength, in SharedMemory result);

    /**
     * Night: a burst of `frames` (2..8) I420 pictures back to back in burst
     * (width x height each), aligned and merged into result (one picture).
     * Returns the reference frame's index (the sharpest). Seconds.
     */
    int night(in SharedMemory burst, int frames, int width, int height, in SharedMemory result);

    /**
     * HDR: an exposure bracket of `frames` (2..5) I420 pictures back to back
     * in burst (width x height each), fused into result (one picture);
     * exposures: each frame's exposure time x gain (only the order counts).
     * Returns the reference frame's index (the middle exposure). Seconds.
     */
    int hdr(in SharedMemory burst, int frames, in float[] exposures, int width, int height,
            in SharedMemory result);

    /** 4x super-resolution: result receives 4w x 4h RGB. Minutes for 16 MP. */
    void upscale(in SharedMemory rgb, int width, int height, in SharedMemory result,
            in @nullable IAiProgress progress);
}
