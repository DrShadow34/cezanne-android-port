package org.cezanne.ai;

/** Progress of a long job (upscale: tiles done of total). */
oneway interface IAiProgress {
    void progress(int done, int total);
}
