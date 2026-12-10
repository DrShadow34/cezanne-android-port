package vendor.cezanne.ai;

/** Progress of a long job (upscale: tiles done of total). */
@VintfStability
oneway interface IProgress {
    void progress(int done, int total);
}
