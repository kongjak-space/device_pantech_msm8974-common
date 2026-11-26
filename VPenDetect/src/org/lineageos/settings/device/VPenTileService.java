package org.lineageos.settings.device;

import android.content.Intent;
import android.content.SharedPreferences;
import android.content.res.Configuration;
import android.service.quicksettings.Tile;
import android.service.quicksettings.TileService;

import androidx.preference.PreferenceManager;

public class VPenTileService extends TileService
        implements SharedPreferences.OnSharedPreferenceChangeListener {
    private static final String KEY_VPEN_ENABLE = "vpen_enable";

    private SharedPreferences mPreferences;
    private boolean mListening;

    @Override
    public void onCreate() {
        super.onCreate();
        mPreferences = PreferenceManager.getDefaultSharedPreferences(this);
    }

    @Override
    public void onStartListening() {
        super.onStartListening();
        mListening = true;
        mPreferences.registerOnSharedPreferenceChangeListener(this);
        updateTile();
    }

    @Override
    public void onStopListening() {
        mListening = false;
        mPreferences.unregisterOnSharedPreferenceChangeListener(this);
        super.onStopListening();
    }

    @Override
    public void onConfigurationChanged(Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        updateTile();
    }

    @Override
    public void onSharedPreferenceChanged(SharedPreferences preferences, String key) {
        if (KEY_VPEN_ENABLE.equals(key)) {
            updateTile();
        }
    }

    @Override
    public void onClick() {
        if (isLocked()) {
            unlockAndRun(this::toggle);
        } else {
            toggle();
        }
    }

    private void toggle() {
        boolean enabled = mPreferences.getBoolean(KEY_VPEN_ENABLE, true);
        mPreferences.edit().putBoolean(KEY_VPEN_ENABLE, !enabled).apply();
        startService(new Intent(this, VPenDetect.class));
    }

    private void updateTile() {
        if (!mListening) {
            return;
        }
        Tile tile = getQsTile();
        if (tile == null) {
            return;
        }
        boolean enabled = mPreferences.getBoolean(KEY_VPEN_ENABLE, true);
        String label = getString(R.string.vpen_label);
        tile.setLabel(label);
        tile.setContentDescription(label);
        tile.setSubtitle(getString(enabled ? R.string.vpen_tile_on : R.string.vpen_tile_off));
        tile.setState(enabled ? Tile.STATE_ACTIVE : Tile.STATE_INACTIVE);
        tile.updateTile();
    }
}
