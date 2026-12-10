package vendor.cezanne.ai;

import vendor.cezanne.ai.IFrameSession;
import vendor.cezanne.ai.IProgress;
import vendor.cezanne.ai.Picture;
import vendor.cezanne.ai.PortraitResult;
import vendor.cezanne.ai.SegmentModel;
import vendor.cezanne.ai.Yuv420;

/**
 * Neural networks on the MT6885 APU (two MDLA cores, int16) for the camera
 * and gallery: the networks of cezanne-upscale (cezanne-linux-port). One job
 * at a time; calls wait for the one running. Errors: service-specific codes
 * below.
 */
@VintfStability
interface IAi {
    const int ERROR_BAD_INPUT = 1;
    const int ERROR_NO_MEMORY = 2;
    const int ERROR_FAILED = 3;

    const int SEGMENT_SIZE = 320;
    const int DEPTH_SIZE = 256;

    /**
     * Super-resolution, 4x (Real-ESRGAN x4plus, Upscayl's standard model):
     * output receives 4 * width x 4 * height RGB. Minutes for a 16 MP
     * picture (~7.5); progress (may be null) per tile.
     */
    void upscale(in Picture input, in ParcelFileDescriptor output, in @nullable IProgress progress);

    /**
     * The subject mask: SEGMENT_SIZE x SEGMENT_SIZE float32 in [0, 1], row
     * by row, into mask. The input should be SEGMENT_SIZE square (else it is
     * sampled, nearest). ~3 s.
     */
    void segment(in Picture input, SegmentModel model, in ParcelFileDescriptor mask);

    /**
     * Relative inverse depth (MiDaS v2.1 small): DEPTH_SIZE x DEPTH_SIZE
     * float32, larger = nearer, arbitrary scale and offset. The input should
     * be DEPTH_SIZE square. ~1 s.
     */
    void depth(in Picture input, in ParcelFileDescriptor depth);

    /**
     * Portrait: the background blurred around the subject (the mask and depth
     * networks, then cezanne-photo's blur, in the worker), on a camera picture
     * as it comes (YUV 4:2:0); output: the same layout and size. rotation:
     * degrees clockwise that make the picture upright (the networks need
     * it); strength scales the blur radius (1: ~1.8 % of the width). Seconds.
     */
    PortraitResult portrait(in Yuv420 input, in ParcelFileDescriptor output, int rotation,
            SegmentModel model, float strength);

    /**
     * Night: a burst of `frames` (2..8) pictures of the same layout, back to
     * back in burst.memory (burst.width / height: one picture), aligned and
     * merged into output (one picture, I420); returns the index of the
     * reference frame (the sharpest). Seconds.
     */
    int night(in Yuv420 burst, int frames, in ParcelFileDescriptor output);

    /**
     * HDR: an exposure bracket of `frames` (2..5) pictures of the same
     * layout, back to back in burst.memory (burst.width / height: one
     * picture), aligned to the middle exposure and fused into output (one
     * picture, I420). exposures: each frame's exposure time x gain (only
     * their order counts). Returns the index of the reference frame (the
     * middle exposure). Seconds.
     */
    int hdr(in Yuv420 burst, int frames, in float[] exposures, in ParcelFileDescriptor output);

    /**
     * A video upscaling session: frames up to 1080p, scale 2 or 4; input
     * and output stay mapped for its lifetime. Other jobs run between two
     * frames.
     */
    IFrameSession openFrames(in Picture input, in ParcelFileDescriptor output, int scale);
}
