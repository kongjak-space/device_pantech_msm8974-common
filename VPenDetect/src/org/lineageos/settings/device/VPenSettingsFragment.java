/*
 * Copyright (C) 2016 The CyanogenMod Project
 *               2017,2019 The LineageOS Project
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

package org.lineageos.settings.device;

import android.content.ComponentName;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.os.Bundle;

import androidx.preference.ListPreference;
import androidx.preference.PreferenceFragmentCompat;

import java.util.ArrayList;
import java.util.Collections;
import java.util.List;

public class VPenSettingsFragment extends PreferenceFragmentCompat {

    @Override
    public void onCreatePreferences(Bundle savedInstanceState, String rootKey) {
        setPreferencesFromResource(R.xml.vpen_panel, rootKey);
        findPreference("vpen_mode").setVisible(
                getResources().getBoolean(R.bool.config_vpenSupportsDrawingMode));
    }

    @Override
    public void onResume() {
        super.onResume();
        updateAppList();
    }

    private void updateAppList() {
        ListPreference preference = findPreference("vpen_app");
        PackageManager pm = requireContext().getPackageManager();
        Intent launcher = new Intent(Intent.ACTION_MAIN).addCategory(Intent.CATEGORY_LAUNCHER);
        List<ResolveInfo> activities = pm.queryIntentActivities(launcher, 0);
        Collections.sort(activities, new ResolveInfo.DisplayNameComparator(pm));
        List<CharSequence> entries = new ArrayList<>();
        List<CharSequence> values = new ArrayList<>();
        entries.add(getString(R.string.vpen_app_none));
        values.add("");
        for (ResolveInfo activity : activities) {
            if (!activity.activityInfo.exported || !activity.activityInfo.enabled
                    || !activity.activityInfo.applicationInfo.enabled
                    || requireContext().getPackageName().equals(activity.activityInfo.packageName)) {
                continue;
            }
            String component = new ComponentName(activity.activityInfo.packageName,
                    activity.activityInfo.name).flattenToString();
            if (!values.contains(component)) {
                entries.add(activity.loadLabel(pm));
                values.add(component);
            }
        }
        String selected = preference.getValue();
        if (selected != null && !values.contains(selected)) {
            entries.add(getString(R.string.vpen_app_unavailable));
            values.add(selected);
        }
        preference.setEntries(entries.toArray(new CharSequence[0]));
        preference.setEntryValues(values.toArray(new CharSequence[0]));
    }
}
