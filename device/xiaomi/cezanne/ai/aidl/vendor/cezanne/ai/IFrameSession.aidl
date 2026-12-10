package vendor.cezanne.ai;

/**
 * Video upscaling, frame by frame (the compact Real-ESRGAN, upscayl-lite-4x,
 * on both MDLA cores): the caller writes a frame into the input picture's
 * memory and calls process(); when it returns the result is in the output
 * memory (scale * width x scale * height RGB).
 */
@VintfStability
interface IFrameSession {
    void process(int frame);
    void close();
}
