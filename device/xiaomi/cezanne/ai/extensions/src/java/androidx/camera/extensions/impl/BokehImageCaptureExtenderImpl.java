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
import android.view.OrientationEventListener;
import android.view.Surface;

import org.cezanne.ai.CezanneAi;

import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Map;
import java.util.concurrent.Executor;

/**
 * Bokeh (portrait) on the Redmi K30 Ultra: the picture's background blurred
 * around the subject, from the APU's subject mask and depth networks
 * (org.cezanne.ai, the CezanneAi system service). One capture; seconds of
 * processing. Without the service the picture comes out unchanged.
 */
public final class BokehImageCaptureExtenderImpl implements ImageCaptureExtenderImpl {
    private static final String TAG = "CezanneBokeh";
    private static final int DEFAULT_STAGE_ID = 0;
    private static final long CONNECT_MS = 5000;

    /*
     * The controls the extension session passes on to the camera (CameraX
     * waits for its flash / AE updates to show in results: undeclared keys
     * left a capture waiting forever) and reports back.
     */
    static final List<CaptureRequest.Key> REQUEST_KEYS = Arrays.asList(
            CaptureRequest.CONTROL_AE_MODE, CaptureRequest.CONTROL_AE_PRECAPTURE_TRIGGER,
            CaptureRequest.CONTROL_AE_LOCK, CaptureRequest.FLASH_MODE,
            CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_TRIGGER,
            CaptureRequest.CONTROL_AF_REGIONS, CaptureRequest.SCALER_CROP_REGION,
            CaptureRequest.JPEG_ORIENTATION, CaptureRequest.JPEG_QUALITY);
    static final List<CaptureResult.Key> RESULT_KEYS = Arrays.asList(
            CaptureResult.CONTROL_AE_MODE, CaptureResult.CONTROL_AE_PRECAPTURE_TRIGGER,
            CaptureResult.CONTROL_AE_LOCK, CaptureResult.CONTROL_AE_STATE,
            CaptureResult.FLASH_MODE, CaptureResult.FLASH_STATE,
            CaptureResult.CONTROL_AF_MODE, CaptureResult.CONTROL_AF_TRIGGER,
            CaptureResult.CONTROL_AF_REGIONS, CaptureResult.CONTROL_AF_STATE,
            CaptureResult.SCALER_CROP_REGION, CaptureResult.JPEG_ORIENTATION,
            CaptureResult.JPEG_QUALITY);

    /** the declared result keys the capture has */
    static List<Pair<CaptureResult.Key, Object>> resultValues(TotalCaptureResult r) {
        List<Pair<CaptureResult.Key, Object>> out = new ArrayList<>();
        for (CaptureResult.Key k : RESULT_KEYS) {
            Object v = r.get(k);
            if (v != null)
                out.add(new Pair<>(k, v));
        }
        return out;
    }

    private volatile CezanneAi mAi;
    private Thread mConnecting;
    /* the networks need the picture upright: CameraX leaves JPEG_ORIENTATION
     * at 0 for YUV captures and turns the JPEG itself, so the device's
     * orientation is followed here */
    private OrientationEventListener mOrientation;
    private volatile int mDeviceRotation;
    private int mSensorOrientation;
    private boolean mFront;

    public BokehImageCaptureExtenderImpl() {
    }

    @Override
    public void init(String cameraId, CameraCharacteristics cameraCharacteristics) {
    }

    /** the main (0) and the front (1) camera */
    @Override
    public boolean isExtensionAvailable(String cameraId,
            CameraCharacteristics cameraCharacteristics) {
        return colourCamera(cameraCharacteristics);
    }

    /**
     * Every colour camera: an app keeps its mode when it switches lenses (Aperture
     * throws when the new lens lacks it). Not the monochrome depth camera.
     */
    static boolean colourCamera(CameraCharacteristics c) {
        if (c == null) return false;
        int[] caps = c.get(CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES);
        if (caps != null) {
            for (int cap : caps) {
                if (cap == CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES_MONOCHROME) {
                    return false;
                }
            }
        }
        return true;
    }

    @Override
    public List<CaptureStageImpl> getCaptureStages() {
        SettableCaptureStage stage = new SettableCaptureStage(DEFAULT_STAGE_ID);
        stage.addCaptureRequestParameters(CaptureRequest.NOISE_REDUCTION_MODE,
                CaptureRequest.NOISE_REDUCTION_MODE_HIGH_QUALITY);
        List<CaptureStageImpl> stages = new ArrayList<>();
        stages.add(stage);
        return stages;
    }

    @Override
    public int getMaxCaptureStage() {
        return 1;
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
                Pair<Image, TotalCaptureResult> r = results.get(DEFAULT_STAGE_ID);
                if (r != null && resultCallback != null) {
                    Long ts = r.second.get(CaptureResult.SENSOR_TIMESTAMP);
                    if (ts != null) {
                        List<Pair<CaptureResult.Key, Object>> keys = resultValues(r.second);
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
                Pair<Image, TotalCaptureResult> r = results.get(DEFAULT_STAGE_ID);
                if (r == null || mWriter == null) {
                    Log.w(TAG, "no capture to process");
                    closeAll(results);
                    return;
                }
                Image in = r.first;
                Image out = mWriter.dequeueInputImage();
                try {
                    bokeh(in, out, r.second);
                } catch (Exception e) {
                    Log.e(TAG, "bokeh failed, the picture as it is", e);
                    copy(in, out);
                }
                Long ts = r.second.get(CaptureResult.SENSOR_TIMESTAMP);
                if (ts != null)
                    out.setTimestamp(ts);
                mWriter.queueInputImage(out);
                closeAll(results);
            }
        };
    }

    static void closeAll(Map<Integer, Pair<Image, TotalCaptureResult>> results) {
        for (Pair<Image, TotalCaptureResult> p : results.values())
            p.first.close();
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

    private void bokeh(Image in, Image out, TotalCaptureResult result) throws Exception {
        int w = in.getWidth() & ~1, h = in.getHeight() & ~1;
        CezanneAi ai = ai();
        if (ai == null || in.getFormat() != ImageFormat.YUV_420_888) {
            Log.w(TAG, ai == null ? "no AI service" : "not YUV: " + in.getFormat());
            copy(in, out);
            return;
        }
        int rotation = mFront ? (mSensorOrientation - mDeviceRotation + 360) % 360
                              : (mSensorOrientation + mDeviceRotation) % 360;
        int bytes = w * h + 2 * (w / 2) * (h / 2);
        long t0 = System.nanoTime();
        try (SharedMemory src = SharedMemory.create("bokeh-in", bytes);
                SharedMemory dst = SharedMemory.create("bokeh-out", bytes)) {
            ByteBuffer m = src.mapReadWrite();
            toI420(in, m, w, h);
            SharedMemory.unmap(m);
            float subject = ai.portrait(src, w, h, rotation, CezanneAi.MODEL_PEOPLE, 1.0f, dst);
            if (subject <= 0)
                subject = ai.portrait(src, w, h, rotation, CezanneAi.MODEL_OBJECTS, 1.0f, dst);
            ByteBuffer d = dst.mapReadOnly();
            fromI420(d, out, w, h);
            SharedMemory.unmap(d);
            Log.i(TAG, String.format("%dx%d, rotation %d: subject %.2f in %d ms", w, h, rotation,
                    subject, (System.nanoTime() - t0) / 1000000));
        }
    }

    /** an Image's YUV_420_888 planes (any strides) to I420 */
    static void toI420(Image img, ByteBuffer m, int w, int h) {
        Image.Plane[] p = img.getPlanes();
        byte[] row = new byte[Math.max(p[0].getRowStride(), w)];
        ByteBuffer y = p[0].getBuffer();
        for (int r = 0; r < h; r++) {
            y.position(r * p[0].getRowStride());
            y.get(row, 0, w);
            m.put(row, 0, w);
        }
        for (int i = 1; i <= 2; i++) {
            ByteBuffer b = p[i].getBuffer();
            int rs = p[i].getRowStride(), ps = p[i].getPixelStride();
            byte[] c = new byte[w / 2];
            for (int r = 0; r < h / 2; r++) {
                int base = r * rs;
                if (ps == 1) {
                    b.position(base);
                    b.get(c, 0, w / 2);
                } else {
                    for (int x = 0; x < w / 2; x++)
                        c[x] = b.get(base + x * ps);
                }
                m.put(c);
            }
        }
    }

    /** I420 into an Image's YUV_420_888 planes */
    static void fromI420(ByteBuffer d, Image img, int w, int h) {
        Image.Plane[] p = img.getPlanes();
        int ow = Math.min(w, img.getWidth()), oh = Math.min(h, img.getHeight());
        byte[] row = new byte[w];
        ByteBuffer y = p[0].getBuffer();
        for (int r = 0; r < oh; r++) {
            d.position(r * w);
            d.get(row, 0, w);
            y.position(r * p[0].getRowStride());
            y.put(row, 0, ow);
        }
        int n = w * h, c = (w / 2) * (h / 2);
        for (int i = 1; i <= 2; i++) {
            ByteBuffer b = p[i].getBuffer();
            int rs = p[i].getRowStride(), ps = p[i].getPixelStride();
            byte[] cr = new byte[w / 2];
            for (int r = 0; r < oh / 2; r++) {
                d.position(n + (i - 1) * c + r * (w / 2));
                d.get(cr);
                int base = r * rs;
                if (ps == 1) {
                    b.position(base);
                    b.put(cr, 0, ow / 2);
                } else {
                    for (int x = 0; x < ow / 2; x++)
                        b.put(base + x * ps, cr[x]);
                }
            }
        }
    }

    /** the picture as it is */
    static void copy(Image in, Image out) {
        Image.Plane[] a = in.getPlanes(), b = out.getPlanes();
        int w = Math.min(in.getWidth(), out.getWidth()), h = Math.min(in.getHeight(), out.getHeight());
        for (int i = 0; i < 3; i++) {
            int pw = i == 0 ? w : w / 2, ph = i == 0 ? h : h / 2;
            ByteBuffer s = a[i].getBuffer(), d = b[i].getBuffer();
            int sps = a[i].getPixelStride(), dps = b[i].getPixelStride();
            for (int r = 0; r < ph; r++)
                for (int x = 0; x < pw; x++)
                    d.put(r * b[i].getRowStride() + x * dps, s.get(r * a[i].getRowStride() + x * sps));
        }
    }

    @Override
    public void onInit(String cameraId, CameraCharacteristics cameraCharacteristics,
            Context context) {
        /* the service binds on the main thread: connect off it */
        final Context app = context.getApplicationContext() != null
                ? context.getApplicationContext() : context;
        Integer so = cameraCharacteristics.get(CameraCharacteristics.SENSOR_ORIENTATION);
        Integer facing = cameraCharacteristics.get(CameraCharacteristics.LENS_FACING);
        mSensorOrientation = so == null ? 0 : so;
        mFront = facing != null && facing == CameraCharacteristics.LENS_FACING_FRONT;
        mOrientation = new OrientationEventListener(app) {
            @Override
            public void onOrientationChanged(int degrees) {
                if (degrees != ORIENTATION_UNKNOWN)
                    mDeviceRotation = (degrees + 45) / 90 * 90 % 360;
            }
        };
        mOrientation.enable();
        mConnecting = new Thread(() -> {
            try {
                if (CezanneAi.isAvailable(app))
                    mAi = CezanneAi.connect(app, CONNECT_MS);
                Log.i(TAG, mAi != null ? "AI service connected" : "no AI service");
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        }, "CezanneBokehConnect");
        mConnecting.start();
    }

    @Override
    public void onDeInit() {
        if (mOrientation != null)
            mOrientation.disable();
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
        return REQUEST_KEYS;
    }

    @Override
    public List<CaptureResult.Key> getAvailableCaptureResultKeys() {
        return RESULT_KEYS;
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
