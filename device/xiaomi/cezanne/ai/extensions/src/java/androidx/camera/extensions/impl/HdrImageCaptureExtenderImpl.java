/*
 * Copyright 2019 The Android Open Source Project
 * Copyright 2026 android17-cezanne
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
package androidx.camera.extensions.impl;

import android.content.Context;
import android.graphics.ImageFormat;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.CaptureResult;
import android.hardware.camera2.TotalCaptureResult;
import android.media.Image;
import android.media.ImageWriter;
import android.os.SharedMemory;
import android.util.Log;
import android.util.Pair;
import android.util.Range;
import android.util.Size;
import android.view.Surface;

import org.cezanne.ai.CezanneAi;

import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.concurrent.Executor;

/**
 * HDR on the Redmi K30 Ultra: an exposure bracket (EV -2, 0, +2 around the
 * preview's automatic exposure, manual exposure time / sensitivity) fused
 * by the CezanneAi system service (exposure fusion: the highlights from the
 * dark frame, the shadows from the bright one). Without the service: the
 * middle frame.
 */
public final class HdrImageCaptureExtenderImpl implements ImageCaptureExtenderImpl {
    private static final String TAG = "CezanneHdr";
    private static final int[] EV = {-2, 0, 2};
    private static final int REFERENCE = 1;     /* EV 0 */
    private static final long CONNECT_MS = 5000;
    /* before the preview has told: about indoor light */
    private static final long DEFAULT_EXPOSURE_NS = 20000000L;
    private static final int DEFAULT_SENSITIVITY = 400;
    private static final long HAND_NS = 33333333L;
    private static final long LONGEST_NS = 250000000L;

    private volatile CezanneAi mAi;
    private Thread mConnecting;
    private Range<Long> mExposureRange = new Range<>(100000L, 33333333L);
    private Range<Integer> mSensitivityRange = new Range<>(100, 3200);

    public HdrImageCaptureExtenderImpl() {
    }

    /** colour cameras whose HAL takes a manual exposure (AE off) */
    static boolean available(CameraCharacteristics c) {
        if (!BokehImageCaptureExtenderImpl.colourCamera(c)) return false;
        int[] modes = c.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_MODES);
        if (modes == null) return false;
        for (int m : modes) {
            if (m == CameraCharacteristics.CONTROL_AE_MODE_OFF) return true;
        }
        return false;
    }

    @Override
    public void init(String cameraId, CameraCharacteristics cameraCharacteristics) {
        Range<Long> e = cameraCharacteristics.get(
                CameraCharacteristics.SENSOR_INFO_EXPOSURE_TIME_RANGE);
        Range<Integer> s = cameraCharacteristics.get(
                CameraCharacteristics.SENSOR_INFO_SENSITIVITY_RANGE);
        if (e != null) mExposureRange = e;
        if (s != null) mSensitivityRange = s;
    }

    @Override
    public boolean isExtensionAvailable(String cameraId,
            CameraCharacteristics cameraCharacteristics) {
        return available(cameraCharacteristics);
    }

    /**
     * The bracket: each step doubles (halves) exposure time x sensitivity:
     * the time up to a viewfinder frame's (held in the hand), then the
     * sensitivity, and where that ends the time again, up to 1/4 s
     */
    @Override
    public List<CaptureStageImpl> getCaptureStages() {
        long exposure = HdrPreviewExtenderImpl.sExposureNs;
        int iso = HdrPreviewExtenderImpl.sSensitivity;
        if (exposure <= 0 || iso <= 0) {
            exposure = DEFAULT_EXPOSURE_NS;
            iso = DEFAULT_SENSITIVITY;
        }
        final double total = (double) exposure * iso;
        final int minIso = mSensitivityRange.getLower();
        List<CaptureStageImpl> stages = new ArrayList<>();
        StringBuilder log = new StringBuilder();
        for (int i = 0; i < EV.length; i++) {
            double t = total * Math.pow(2, EV[i]);
            long time = mExposureRange.clamp(Math.min((long) (t / minIso), HAND_NS));
            int sens = mSensitivityRange.clamp((int) Math.round(t / time));
            if (t / time > sens)
                time = mExposureRange.clamp(Math.min((long) (t / sens), LONGEST_NS));
            SettableCaptureStage stage = new SettableCaptureStage(i);
            /*
             * the framework copies the app's values of our declared keys
             * (CONTROL_AE_MODE among them) over these: CONTROL_MODE_OFF is
             * the one the HAL also takes as "manual exposure"
             */
            stage.addCaptureRequestParameters(CaptureRequest.CONTROL_MODE,
                    CaptureRequest.CONTROL_MODE_OFF);
            stage.addCaptureRequestParameters(CaptureRequest.CONTROL_AE_MODE,
                    CaptureRequest.CONTROL_AE_MODE_OFF);
            stage.addCaptureRequestParameters(CaptureRequest.SENSOR_EXPOSURE_TIME, time);
            stage.addCaptureRequestParameters(CaptureRequest.SENSOR_SENSITIVITY, sens);
            /*
             * The app's own shutter speed / ISO (declared keys too, so the
             * preview has them) replace the two above: the step then goes
             * as an exposure compensation (not declared, so ours stays),
             * which the HAL applies to a frame with all 3A off, to
             * whichever of the two the app left automatic.
             */
            if (HdrPreviewExtenderImpl.sManual)
                stage.addCaptureRequestParameters(
                        CaptureRequest.CONTROL_AE_EXPOSURE_COMPENSATION, EV[i] * 3);
            stages.add(stage);
            log.append(String.format(" %+d EV %.2f ms ISO %d", EV[i], time / 1e6, sens));
        }
        Log.i(TAG, String.format("bracket around %.2f ms ISO %d%s:%s", exposure / 1e6, iso,
                HdrPreviewExtenderImpl.sManual ? " (the app's exposure, +-2 EV)" : "", log));
        return stages;
    }

    @Override
    public int getMaxCaptureStage() {
        return EV.length;
    }

    @Override
    public CaptureProcessorImpl getCaptureProcessor() {
        return new CaptureProcessorImpl() {
            private ImageWriter mWriter;

            @Override
            public void onOutputSurface(Surface surface, int imageFormat) {
                mWriter = ImageWriter.newInstance(surface, 1);
            }

            @Override
            public void onPostviewOutputSurface(Surface surface) {
            }

            @Override
            public void onResolutionUpdate(Size size) {
            }

            @Override
            public void onResolutionUpdate(Size size, Size postviewSize) {
            }

            @Override
            public void onImageFormatUpdate(int imageFormat) {
            }

            @Override
            public void processWithPostview(Map<Integer, Pair<Image, TotalCaptureResult>> results,
                    ProcessResultImpl resultCallback, Executor executor) {
                process(results, resultCallback, executor);
            }

            @Override
            public void process(Map<Integer, Pair<Image, TotalCaptureResult>> results,
                    ProcessResultImpl resultCallback, Executor executor) {
                Pair<Image, TotalCaptureResult> r = results.get(REFERENCE);
                if (r != null && resultCallback != null) {
                    Long ts = r.second.get(CaptureResult.SENSOR_TIMESTAMP);
                    if (ts != null) {
                        List<Pair<CaptureResult.Key, Object>> keys =
                                BokehImageCaptureExtenderImpl.resultValues(r.second);
                        if (executor != null)
                            executor.execute(() -> resultCallback.onCaptureCompleted(ts, keys));
                        else
                            resultCallback.onCaptureCompleted(ts, keys);
                    }
                }
                process(results);
            }

            @Override
            public void process(Map<Integer, Pair<Image, TotalCaptureResult>> results) {
                Pair<Image, TotalCaptureResult> ref = results.get(REFERENCE);
                if (ref == null || mWriter == null) {
                    Log.w(TAG, "no capture to process");
                    BokehImageCaptureExtenderImpl.closeAll(results);
                    return;
                }
                Image out = mWriter.dequeueInputImage();
                try {
                    fuse(results, out);
                } catch (Exception e) {
                    Log.e(TAG, "hdr failed, the middle frame", e);
                    BokehImageCaptureExtenderImpl.copy(ref.first, out);
                }
                Long ts = ref.second.get(CaptureResult.SENSOR_TIMESTAMP);
                if (ts != null)
                    out.setTimestamp(ts);
                mWriter.queueInputImage(out);
                BokehImageCaptureExtenderImpl.closeAll(results);
            }
        };
    }

    private void fuse(Map<Integer, Pair<Image, TotalCaptureResult>> results, Image out)
            throws Exception {
        Image middle = results.get(REFERENCE).first;
        int w = middle.getWidth() & ~1, h = middle.getHeight() & ~1;
        List<Image> frames = new ArrayList<>();
        List<Float> exposures = new ArrayList<>();
        StringBuilder got = new StringBuilder();
        for (int i = 0; i < EV.length; i++) {
            Pair<Image, TotalCaptureResult> p = results.get(i);
            if (p == null || p.first.getFormat() != ImageFormat.YUV_420_888
                    || p.first.getWidth() < w || p.first.getHeight() < h)
                continue;
            Long t = p.second.get(CaptureResult.SENSOR_EXPOSURE_TIME);
            Integer s = p.second.get(CaptureResult.SENSOR_SENSITIVITY);
            /* the frame's own exposure; without it the step it was asked for */
            float e = t != null && s != null && t > 0 && s > 0 ? (float) (t / 1e6 * s / 100)
                    : (float) Math.pow(2, EV[i]);
            frames.add(p.first);
            exposures.add(e);
            got.append(String.format(" %.2f ms ISO %s", t != null ? t / 1e6 : -1.0, s));
        }
        CezanneAi ai = ai();
        if (ai == null || frames.size() < 2) {
            Log.w(TAG, ai == null ? "no AI service" : "one frame only");
            BokehImageCaptureExtenderImpl.copy(middle, out);
            return;
        }
        float[] ev = new float[exposures.size()];
        for (int i = 0; i < ev.length; i++) ev[i] = exposures.get(i);
        int bytes = w * h + 2 * (w / 2) * (h / 2);
        long t0 = System.nanoTime();
        try (SharedMemory burst = SharedMemory.create("hdr-in", bytes * frames.size());
                SharedMemory dst = SharedMemory.create("hdr-out", bytes)) {
            ByteBuffer m = burst.mapReadWrite();
            for (Image img : frames)
                BokehImageCaptureExtenderImpl.toI420(img, m, w, h);
            SharedMemory.unmap(m);
            int ref = ai.hdr(burst, frames.size(), ev, w, h, dst);
            ByteBuffer d = dst.mapReadOnly();
            BokehImageCaptureExtenderImpl.fromI420(d, out, w, h);
            SharedMemory.unmap(d);
            Log.i(TAG, String.format("%d x %dx%d fused (frames:%s; reference %d) in %d ms",
                    frames.size(), w, h, got, ref, (System.nanoTime() - t0) / 1000000));
        }
    }

    private CezanneAi ai() {
        Thread t = mConnecting;
        if (mAi == null && t != null) {
            try {
                t.join(CONNECT_MS);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        }
        return mAi;
    }

    @Override
    public void onInit(String cameraId, CameraCharacteristics cameraCharacteristics,
            Context context) {
        init(cameraId, cameraCharacteristics);
        final Context app = context.getApplicationContext() != null
                ? context.getApplicationContext() : context;
        mConnecting = new Thread(() -> {
            try {
                if (CezanneAi.isAvailable(app))
                    mAi = CezanneAi.connect(app, CONNECT_MS);
                Log.i(TAG, mAi != null ? "AI service connected" : "no AI service");
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        }, "CezanneHdrConnect");
        mConnecting.start();
    }

    @Override
    public void onDeInit() {
        CezanneAi ai = mAi;
        mAi = null;
        if (ai != null)
            ai.close();
    }

    @Override
    public CaptureStageImpl onPresetSession() {
        return null;
    }

    @Override
    public CaptureStageImpl onEnableSession() {
        return null;
    }

    @Override
    public CaptureStageImpl onDisableSession() {
        return null;
    }

    @Override
    public List<Pair<Integer, Size[]>> getSupportedResolutions() {
        return null;
    }

    @Override
    public List<Pair<Integer, Size[]>> getSupportedPostviewResolutions(Size captureSize) {
        return new ArrayList<>();
    }

    @Override
    public Range<Long> getEstimatedCaptureLatencyRange(Size captureOutputSize) {
        return new Range<>(3000L, 15000L);
    }

    @Override
    public List<CaptureRequest.Key> getAvailableCaptureRequestKeys() {
        List<CaptureRequest.Key> keys = new ArrayList<>(BokehImageCaptureExtenderImpl.REQUEST_KEYS);
        keys.add(CaptureRequest.SENSOR_EXPOSURE_TIME);
        keys.add(CaptureRequest.SENSOR_SENSITIVITY);
        return keys;
    }

    @Override
    public List<CaptureResult.Key> getAvailableCaptureResultKeys() {
        return BokehImageCaptureExtenderImpl.RESULT_KEYS;
    }

    @Override
    public boolean isCaptureProcessProgressAvailable() {
        return false;
    }

    @Override
    public Pair<Long, Long> getRealtimeCaptureLatency() {
        return null;
    }

    @Override
    public boolean isPostviewAvailable() {
        return false;
    }

    @Override
    public int onSessionType() {
        return 0;
    }
}
