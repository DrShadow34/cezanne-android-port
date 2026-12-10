package org.cezanne.parts;

import android.content.Context;
import android.content.SharedPreferences;
import android.os.SystemProperties;
import android.preference.PreferenceManager;

/**
 * The pop-up camera's settings: preferences in device protected storage (the camera can
 * come out before the first unlock), the lights' ones mirrored into the properties the
 * lights HAL reads.
 */
final class PopupPrefs {
    static final String LIGHTS = "lights";
    static final String STYLE = "style";
    static final String COLOR = "color";
    static final String SCREEN = "screen";

    private static final String PROP = "persist.cezanne.popup.";

    private PopupPrefs() {}

    static SharedPreferences get(Context context) {
        Context de = context.createDeviceProtectedStorageContext();
        return de.getSharedPreferences(
                PreferenceManager.getDefaultSharedPreferencesName(de), Context.MODE_PRIVATE);
    }

    static int color(SharedPreferences prefs) {
        try {
            return 0xff000000 | Integer.parseInt(prefs.getString(COLOR, "00A0FF"), 16);
        } catch (NumberFormatException e) {
            return 0xff00a0ff;
        }
    }

    /** The lights HAL's copy. */
    static void publish(SharedPreferences prefs) {
        SystemProperties.set(PROP + "lights", prefs.getBoolean(LIGHTS, true) ? "1" : "0");
        SystemProperties.set(PROP + "style", prefs.getString(STYLE, "fade"));
        SystemProperties.set(PROP + "color", prefs.getString(COLOR, "00A0FF"));
    }
}
