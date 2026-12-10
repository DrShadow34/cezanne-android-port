package org.cezanne.parts;

import android.app.Activity;
import android.content.ContentResolver;
import android.content.Context;
import android.graphics.Insets;
import android.os.Bundle;
import android.preference.ListPreference;
import android.preference.PreferenceFragment;
import android.provider.Settings;
import android.view.MenuItem;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;

/**
 * Settings > Display > Always-on display sleep: SystemUI (frameworks/base patch
 * "Doze: the always-on display asleep after a while untouched") turns the always-on
 * display off after Settings.Secure doze_always_on_timeout ms in it; a tap, a lift or
 * a notification shows it again.
 */
public class AodSettingsActivity extends Activity {
    static final String KEY = "doze_always_on_timeout";
    /** until the user picks one: off after 30 s untouched */
    static final int DEFAULT_MS = 30000;

    /** the default once, at the first start */
    static void init(Context context) {
        ContentResolver cr = context.getContentResolver();
        if (Settings.Secure.getString(cr, KEY) == null) {
            Settings.Secure.putInt(cr, KEY, DEFAULT_MS);
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        if (getActionBar() != null) getActionBar().setDisplayHomeAsUpEnabled(true);
        if (savedInstanceState == null) {
            getFragmentManager().beginTransaction()
                    .replace(android.R.id.content, new Prefs()).commit();
        }
    }

    @Override
    public boolean onOptionsItemSelected(MenuItem item) {
        if (item.getItemId() == android.R.id.home) {
            finish();
            return true;
        }
        return super.onOptionsItemSelected(item);
    }

    public static class Prefs extends PreferenceFragment {
        @Override
        public void onCreate(Bundle savedInstanceState) {
            super.onCreate(savedInstanceState);
            addPreferencesFromResource(R.xml.aod_settings);
            ListPreference list = (ListPreference) findPreference(KEY);
            ContentResolver cr = getContext().getContentResolver();
            list.setValue(Integer.toString(Settings.Secure.getInt(cr, KEY, DEFAULT_MS)));
            list.setSummary(list.getEntry());
            list.setOnPreferenceChangeListener((p, value) -> {
                Settings.Secure.putInt(cr, KEY, Integer.parseInt((String) value));
                ListPreference l = (ListPreference) p;
                l.setSummary(l.getEntries()[l.findIndexOfValue((String) value)]);
                return true;
            });
        }

        // edge to edge, as PopupSettingsActivity
        @Override
        public void onViewCreated(View view, Bundle savedInstanceState) {
            super.onViewCreated(view, savedInstanceState);
            final View list = view.findViewById(android.R.id.list);
            if (list == null) return;
            ((ViewGroup) list).setClipToPadding(false);
            view.setOnApplyWindowInsetsListener((v, insets) -> {
                Insets bars = insets.getInsets(WindowInsets.Type.systemBars()
                        | WindowInsets.Type.displayCutout());
                list.setPadding(bars.left, bars.top, bars.right, bars.bottom);
                return insets;
            });
            view.requestApplyInsets();
        }
    }
}
