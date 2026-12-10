package org.cezanne.parts;

import android.app.Application;
import android.content.SharedPreferences;
import android.database.ContentObserver;
import android.hardware.camera2.CameraAccessException;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraManager;
import android.os.Handler;
import android.os.Looper;
import android.provider.Settings;
import android.util.Log;

/**
 * Persistent: watches the front camera. While an app has it open the camera is out
 * (cezanne-popupd raises it for the stream), and the screen effect plays as it comes up
 * and goes down. The lights are the lights HAL's, from the same settings.
 */
public class PartsApp extends Application {
    private static final String TAG = "CezanneParts";

    private final Handler mHandler = new Handler(Looper.getMainLooper());
    private PopupEffect mEffect;
    private String mFrontId;
    private boolean mOpen;

    private final CameraManager.AvailabilityCallback mCallback =
            new CameraManager.AvailabilityCallback() {
                @Override
                public void onCameraUnavailable(String cameraId) {
                    if (cameraId.equals(mFrontId) && !mOpen) {
                        mOpen = true;
                        play(true);
                    }
                }

                @Override
                public void onCameraAvailable(String cameraId) {
                    if (cameraId.equals(mFrontId) && mOpen) {
                        mOpen = false;
                        play(false);
                    }
                }
            };

    @Override
    public void onCreate() {
        super.onCreate();
        DisplayPrefs.apply(PopupPrefs.get(this));
        AodSettingsActivity.init(this);
        getContentResolver().registerContentObserver(
                Settings.System.getUriFor(MIN_REFRESH_RATE), false, mRefreshObserver);
        mRefreshObserver.onChange(true);
        mEffect = new PopupEffect(this);
        SharedPreferences prefs = PopupPrefs.get(this);
        PopupPrefs.publish(prefs);
        VideoPrefs.publish(this, prefs, false);
        CameraManager cm = getSystemService(CameraManager.class);
        try {
            for (String id : cm.getCameraIdList()) {
                Integer facing = cm.getCameraCharacteristics(id).get(CameraCharacteristics.LENS_FACING);
                if (facing != null && facing == CameraCharacteristics.LENS_FACING_FRONT) {
                    mFrontId = id;
                    break;
                }
            }
        } catch (CameraAccessException | RuntimeException e) {
            Log.w(TAG, "camera list", e);
        }
        if (mFrontId == null) {
            Log.w(TAG, "no front camera");
            return;
        }
        cm.registerAvailabilityCallback(mCallback, mHandler);
    }

    private static final String MIN_REFRESH_RATE = "min_refresh_rate";

    private final ContentObserver mRefreshObserver = new ContentObserver(mHandler) {
        @Override
        public void onChange(boolean selfChange) {
            DisplayPrefs.applyMinRefreshRate(
                    Settings.System.getFloat(getContentResolver(), MIN_REFRESH_RATE, 0f));
        }
    };

    void play(boolean up) {
        SharedPreferences prefs = PopupPrefs.get(this);
        mEffect.play(prefs.getString(PopupPrefs.SCREEN, "glow"), PopupPrefs.color(prefs), up);
    }
}
