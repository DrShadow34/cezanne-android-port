package org.cezanne.parts;

import android.app.ActivityManager;
import android.content.Context;
import android.content.SharedPreferences;
import android.os.SystemProperties;
import android.util.Log;

/**
 * Settings > System > Camera video: which codec and how many bits the cameras' recordings
 * take. The two properties choose one of the camcorder profile sets in /vendor/etc (init
 * points media.settings.xml at it; configs/media/gen-profiles.py makes them). A camera app
 * reads its profiles once, so the system's camera app is stopped on a change.
 */
final class VideoPrefs {
    static final String CODEC = "video_codec";
    static final String BITRATE = "video_bitrate";

    private static final String TAG = "CezanneParts";
    private static final String PROP = "persist.cezanne.video.";
    private static final String CAMERA_APP = "org.lineageos.aperture";

    private VideoPrefs() {}

    static void publish(Context context, SharedPreferences prefs, boolean changed) {
        final String codec = prefs.getString(CODEC, "auto");
        final String bitrate = prefs.getString(BITRATE, "normal");
        if (!codec.equals(SystemProperties.get(PROP + "codec"))) {
            SystemProperties.set(PROP + "codec", codec);
        }
        if (!bitrate.equals(SystemProperties.get(PROP + "bitrate"))) {
            SystemProperties.set(PROP + "bitrate", bitrate);
        }
        if (!changed) return;
        try {
            context.getSystemService(ActivityManager.class).forceStopPackage(CAMERA_APP);
        } catch (RuntimeException e) {
            Log.w(TAG, "stopping the camera app: " + e.getMessage());
        }
    }
}
