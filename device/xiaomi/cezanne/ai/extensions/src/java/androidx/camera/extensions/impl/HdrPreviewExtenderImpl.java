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
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CaptureResult;
import android.hardware.camera2.TotalCaptureResult;
import android.hardware.camera2.params.SessionConfiguration;
import android.util.Pair;
import android.util.Size;
import android.view.Surface;

import java.util.List;

/**
 * HDR preview: the frames go to the screen unprocessed; their results tell
 * the automatic exposure the capture brackets around
 * (HdrImageCaptureExtenderImpl, same process).
 */
public final class HdrPreviewExtenderImpl implements PreviewExtenderImpl {
    private static final int DEFAULT_STAGE_ID = 0;

    /* the last automatic exposure of the preview: time (ns), sensitivity (ISO) */
    static volatile long sExposureNs;
    static volatile int sSensitivity;
    /* the app set the exposure itself (AE off): the bracket goes around its values */
    static volatile boolean sManual;

    private final RequestUpdateProcessorImpl mProcessor = new RequestUpdateProcessorImpl() {
        @Override
        public CaptureStageImpl process(TotalCaptureResult result) {
            Integer ae = result.get(CaptureResult.CONTROL_AE_MODE);
            Long exposure = result.get(CaptureResult.SENSOR_EXPOSURE_TIME);
            Integer iso = result.get(CaptureResult.SENSOR_SENSITIVITY);
            sManual = ae != null && ae == CaptureResult.CONTROL_AE_MODE_OFF;
            if (exposure != null && iso != null && exposure > 0 && iso > 0
                    && (ae == null || ae != CaptureResult.CONTROL_AE_MODE_OFF)) {
                sExposureNs = exposure;
                sSensitivity = iso;
            }
            return null;
        }

        @Override
        public void onOutputSurface(Surface surface, int imageFormat) {
        }

        @Override
        public void onResolutionUpdate(Size size) {
        }

        @Override
        public void onImageFormatUpdate(int imageFormat) {
        }
    };

    public HdrPreviewExtenderImpl() {
    }

    @Override
    public void init(String cameraId, CameraCharacteristics cameraCharacteristics) {
    }

    @Override
    public boolean isExtensionAvailable(String cameraId,
            CameraCharacteristics cameraCharacteristics) {
        return HdrImageCaptureExtenderImpl.available(cameraCharacteristics);
    }

    @Override
    public CaptureStageImpl getCaptureStage() {
        return new SettableCaptureStage(DEFAULT_STAGE_ID);
    }

    @Override
    public ProcessorType getProcessorType() {
        return ProcessorType.PROCESSOR_TYPE_REQUEST_UPDATE_ONLY;
    }

    @Override
    public ProcessorImpl getProcessor() {
        return mProcessor;
    }

    @Override
    public List<Pair<Integer, Size[]>> getSupportedResolutions() {
        return null;
    }

    @Override
    public void onInit(String cameraId, CameraCharacteristics cameraCharacteristics,
            Context context) {
        sExposureNs = 0;
        sSensitivity = 0;
    }

    @Override
    public void onDeInit() {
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
    public int onSessionType() {
        return SessionConfiguration.SESSION_REGULAR;
    }
}
