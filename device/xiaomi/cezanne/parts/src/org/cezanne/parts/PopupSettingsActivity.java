package org.cezanne.parts;

import android.app.Activity;
import android.content.SharedPreferences;
import android.os.Bundle;
import android.preference.ListPreference;
import android.preference.Preference;
import android.preference.PreferenceFragment;
import android.preference.PreferenceManager;
import android.graphics.Insets;
import android.view.MenuItem;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;

/** Settings > System > Pop-up camera. */
public class PopupSettingsActivity extends Activity {
    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        if (getActionBar() != null) getActionBar().setDisplayHomeAsUpEnabled(true);
        if (savedInstanceState == null) {
            getFragmentManager().beginTransaction()
                    .replace(android.R.id.content, new Settings()).commit();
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

    public static class Settings extends PreferenceFragment
            implements SharedPreferences.OnSharedPreferenceChangeListener {
        @Override
        public void onCreate(Bundle savedInstanceState) {
            super.onCreate(savedInstanceState);
            PreferenceManager pm = getPreferenceManager();
            pm.setStorageDeviceProtected();
            addPreferencesFromResource(R.xml.popup_settings);
            for (String key : new String[] {PopupPrefs.STYLE, PopupPrefs.COLOR, PopupPrefs.SCREEN}) {
                summary(key);
            }
            findPreference("preview").setOnPreferenceClickListener(p -> {
                ((PartsApp) getActivity().getApplication()).play(true);
                return true;
            });
        }

        // Edge to edge: the content is laid out under the action bar and the system bars
        // (the first rows were hidden behind the title). The insets that reach the
        // fragment count the action bar in: they are the list's padding, and it scrolls
        // under the bars.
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

        @Override
        public void onResume() {
            super.onResume();
            getPreferenceManager().getSharedPreferences()
                    .registerOnSharedPreferenceChangeListener(this);
        }

        @Override
        public void onPause() {
            getPreferenceManager().getSharedPreferences()
                    .unregisterOnSharedPreferenceChangeListener(this);
            super.onPause();
        }

        @Override
        public void onSharedPreferenceChanged(SharedPreferences prefs, String key) {
            PopupPrefs.publish(prefs);
            if (key != null) summary(key);
        }

        private void summary(String key) {
            Preference p = findPreference(key);
            if (p instanceof ListPreference) {
                ListPreference list = (ListPreference) p;
                list.setSummary(list.getEntry());
            }
            if (PopupPrefs.STYLE.equals(key) || PopupPrefs.COLOR.equals(key)) {
                // the rainbow has its own colours (the screen effect keeps the chosen one)
                ListPreference style = (ListPreference) findPreference(PopupPrefs.STYLE);
                ListPreference color = (ListPreference) findPreference(PopupPrefs.COLOR);
                if ("rainbow".equals(style.getValue())) {
                    color.setSummary(color.getEntry() + " · "
                            + getString(R.string.color_summary_rainbow));
                } else {
                    color.setSummary(color.getEntry());
                }
            }
        }
    }
}
