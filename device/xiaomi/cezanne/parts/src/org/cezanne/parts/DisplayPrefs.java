package org.cezanne.parts;

import android.content.SharedPreferences;
import android.util.Log;

import java.io.FileWriter;
import java.io.IOException;

/**
 * The panel's own settings (panel-xiaomi-j10 sysfs, ueventd: system's): its colour mode
 * (the vendor's colour schemes) and DC dimming (low brightness by scaling the pixels
 * instead of the panel's pulse width). Preferences in device protected storage next to the
 * pop-up camera's; applied at start (PartsApp) and on a change.
 */
final class DisplayPrefs {
    static final String COLOR_MODE = "color_mode";
    static final String DC_DIMMING = "dc_dimming";

    private static final String TAG = "CezanneParts";
    private static final String DIR = "/sys/devices/platform/soc/1400e000.dsi/1400e000.dsi.0/";

    private DisplayPrefs() {}

    static void apply(SharedPreferences prefs) {
        write(DIR + "color_mode", prefs.getString(COLOR_MODE, "p3"));
        write(DIR + "dc_dimming", prefs.getBoolean(DC_DIMMING, false) ? "1" : "0");
    }

    /**
     * Settings > Display > Minimum refresh rate: Android switches display modes by it, but
     * the panel driver also drops its scan to 60 Hz by itself after a second without a
     * frame (idle_ms). With a minimum above 60 Hz that is switched off.
     */
    static void applyMinRefreshRate(float min) {
        write(DIR + "idle_ms", min > 61f ? "0" : "1000");
    }

    private static void write(String path, String value) {
        try (FileWriter w = new FileWriter(path)) {
            w.write(value);
        } catch (IOException e) {
            Log.w(TAG, path + " <- " + value + ": " + e.getMessage());
        }
    }
}
