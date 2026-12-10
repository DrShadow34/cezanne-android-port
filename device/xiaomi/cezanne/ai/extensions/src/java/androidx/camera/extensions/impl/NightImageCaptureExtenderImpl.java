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
 * Night on the Redmi K30 Ultra: a burst of FRAMES captures (the sensors
 * cannot expose longer than a frame), aligned and merged by the CezanneAi
 * system service (noise / sqrt(FRAMES), moving things kept from the
 * sharpest frame). Without the service: the first frame.
 */
public final class NightImageCaptureExtenderImpl implements ImageCaptureExtenderImpl {
    private static final String TAG = "CezanneNight";
    private static final int FRAMES = 4;
    private static final long CONNECT_MS = 5000;

    private volatile CezanneAi mAi;
    private Thread mConnecting;

    public NightImageCaptureExtenderImpl() {
    }

    @Override
    public void init(String cameraId, CameraCharacteristics cameraCharacteristics) {
    }

    /** every colour camera */
    @Override
    public boolean isExtensionAvailable(String cameraId,
            CameraCharacteristics cameraCharacteristics) {
        return BokehImageCaptureExtenderImpl.colourCamera(cameraCharacteristics);
    }

    @Override
    public List<CaptureStageImpl> getCaptureStages() {
        List<CaptureStageImpl> stages = new ArrayList<>();
        for (int i = 0; i < FRAMES; i++) {
            SettableCaptureStage stage = new SettableCaptureStage(i);
            stage.addCaptureRequestParameters(CaptureRequest.NOISE_REDUCTION_MODE,
                    CaptureRequest.NOISE_REDUCTION_MODE_OFF);
            stages.add(stage);
        }
        return stages;
    }

    @Override
    public int getMaxCaptureStage() {
        return FRAMES;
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
                Pair<Image, TotalCaptureResult> r = results.get(0);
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
                Pair<Image, TotalCaptureResult> first = results.get(0);
                if (first == null || mWriter == null) {
                    Log.w(TAG, "no capture to process");
                    BokehImageCaptureExtenderImpl.closeAll(results);
                    return;
                }
                Image out = mWriter.dequeueInputImage();
                try {
                    merge(results, out);
                } catch (Exception e) {
                    Log.e(TAG, "night failed, the first frame", e);
                    BokehImageCaptureExtenderImpl.copy(first.first, out);
                }
                Long ts = first.second.get(CaptureResult.SENSOR_TIMESTAMP);
                if (ts != null)
                    out.setTimestamp(ts);
                mWriter.queueInputImage(out);
                BokehImageCaptureExtenderImpl.closeAll(results);
            }
        };
    }

    private void merge(Map<Integer, Pair<Image, TotalCaptureResult>> results, Image out)
            throws Exception {
        Image first = results.get(0).first;
        int w = first.getWidth() & ~1, h = first.getHeight() & ~1;
        List<Image> frames = new ArrayList<>();
        for (int i = 0; i < FRAMES; i++) {
            Pair<Image, TotalCaptureResult> p = results.get(i);
            if (p != null && p.first.getFormat() == ImageFormat.YUV_420_888
                    && p.first.getWidth() >= w && p.first.getHeight() >= h)
                frames.add(p.first);
        }
        CezanneAi ai = ai();
        if (ai == null || frames.size() < 2) {
            Log.w(TAG, ai == null ? "no AI service" : "one frame only");
            BokehImageCaptureExtenderImpl.copy(first, out);
            return;
        }
        int bytes = w * h + 2 * (w / 2) * (h / 2);
        long t0 = System.nanoTime();
        try (SharedMemory burst = SharedMemory.create("night-in", bytes * frames.size());
                SharedMemory dst = SharedMemory.create("night-out", bytes)) {
            ByteBuffer m = burst.mapReadWrite();
            for (Image img : frames)
                BokehImageCaptureExtenderImpl.toI420(img, m, w, h);
            SharedMemory.unmap(m);
            int ref = ai.night(burst, frames.size(), w, h, dst);
            ByteBuffer d = dst.mapReadOnly();
            BokehImageCaptureExtenderImpl.fromI420(d, out, w, h);
            SharedMemory.unmap(d);
            Log.i(TAG, String.format("%d x %dx%d merged (reference %d) in %d ms", frames.size(),
                    w, h, ref, (System.nanoTime() - t0) / 1000000));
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
        }, "CezanneNightConnect");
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
        return BokehImageCaptureExtenderImpl.REQUEST_KEYS;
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
