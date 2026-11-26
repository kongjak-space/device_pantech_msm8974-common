package org.lineageos.settings.device;

import android.app.KeyguardManager;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.ActivityNotFoundException;
import android.content.ComponentName;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageManager;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.PowerManager;
import android.os.UEventObserver;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.provider.Settings;
import android.system.Os;
import android.telecom.TelecomManager;
import android.util.Log;

import androidx.preference.PreferenceManager;

import java.io.BufferedReader;
import java.io.FileReader;
import java.io.IOException;

public class VPenDetect extends Service {
    private static final String TAG = "VPenDetect";
    private static final String PEN_PATH = "/sys/class/switch/touch_pen_detection/state";
    private static final String PEN_MATCH =
            "DEVPATH=/devices/virtual/switch/touch_pen_detection";
    private static final String CHANNEL_ID = "vpen_status";
    private static final int REMOVED_NOTIFICATION = 1;
    private static final int ERROR_NOTIFICATION = 2;
    private static final int NORMAL_MODE = 0;
    private static final int HANDWRITING_MODE = 2;

    private final Handler mHandler = new Handler(Looper.getMainLooper());
    private final Runnable mRefreshState = () -> refreshPenState(true);
    private final Runnable mApplySettings = this::applySettings;
    private SharedPreferences mPreferences;
    private NotificationManager mNotifications;
    private Boolean mInserted;
    private int mAppliedMode = -1;
    private boolean mDestroyed;

    private final UEventObserver mObserver = new UEventObserver() {
        @Override
        public void onUEvent(UEvent event) {
            mHandler.post(mRefreshState);
        }
    };
    private final SharedPreferences.OnSharedPreferenceChangeListener mPreferenceListener =
            (preferences, key) -> mHandler.post(mApplySettings);

    static native int setTouchMode(int mode);

    @Override
    public void onCreate() {
        super.onCreate();
        mPreferences = PreferenceManager.getDefaultSharedPreferences(this);
        mNotifications = getSystemService(NotificationManager.class);
        NotificationChannel channel = new NotificationChannel(CHANNEL_ID,
                getString(R.string.vpen_notification_channel), NotificationManager.IMPORTANCE_LOW);
        channel.setSound(null, null);
        channel.enableVibration(false);
        mNotifications.createNotificationChannel(channel);
        mPreferences.registerOnSharedPreferenceChangeListener(mPreferenceListener);
        mObserver.startObserving(PEN_MATCH);
        refreshPenState(false);
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        refreshPenState(false);
        return START_STICKY;
    }

    @Override
    public void onDestroy() {
        mDestroyed = true;
        mObserver.stopObserving();
        mPreferences.unregisterOnSharedPreferenceChangeListener(mPreferenceListener);
        mHandler.removeCallbacksAndMessages(null);
        mNotifications.cancel(REMOVED_NOTIFICATION);
        int result = setTouchMode(NORMAL_MODE);
        if (result < 0) {
            reportTouchError(result);
        } else {
            mNotifications.cancel(ERROR_NOTIFICATION);
        }
        super.onDestroy();
    }

    private boolean isEnabled() {
        return mPreferences.getBoolean("vpen_enable", true);
    }

    private void refreshPenState(boolean feedback) {
        if (mDestroyed) {
            return;
        }
        Boolean inserted;
        try (BufferedReader reader = new BufferedReader(new FileReader(PEN_PATH))) {
            String state = reader.readLine();
            if ("ON".equals(state)) {
                inserted = true;
            } else if ("OFF".equals(state)) {
                inserted = false;
            } else {
                Log.e(TAG, "Invalid pen switch state: " + state);
                mInserted = null;
                applySettings();
                return;
            }
        } catch (IOException e) {
            Log.e(TAG, "Cannot read pen switch state", e);
            mInserted = null;
            applySettings();
            return;
        }
        boolean changed = mInserted != null && !mInserted.equals(inserted);
        mInserted = inserted;
        applySettings();
        if (feedback && changed && isEnabled()) {
            vibrate();
            if (!inserted) {
                launchSelectedApp();
            }
        }
    }

    private void applySettings() {
        if (mDestroyed) {
            return;
        }
        boolean enabled = isEnabled();
        int mode = NORMAL_MODE;
        if (enabled && Boolean.FALSE.equals(mInserted)) {
            mode = HANDWRITING_MODE;
            if (getResources().getBoolean(R.bool.config_vpenSupportsDrawingMode)
                    && "1".equals(mPreferences.getString("vpen_mode", "0"))) {
                mode = getResources().getInteger(R.integer.config_vpenDrawingMode);
            }
        }
        if (mAppliedMode != mode) {
            int result = setTouchMode(mode);
            if (result < 0) {
                mAppliedMode = -1;
                reportTouchError(result);
            } else {
                mAppliedMode = mode;
                mNotifications.cancel(ERROR_NOTIFICATION);
            }
        }
        if (enabled && Boolean.FALSE.equals(mInserted)
                && getResources().getBoolean(R.bool.config_vpenDetachedNotification)) {
            mNotifications.notify(REMOVED_NOTIFICATION, notification(
                    R.string.vpen_removed_title, R.string.vpen_removed_text).setOngoing(true).build());
        } else {
            mNotifications.cancel(REMOVED_NOTIFICATION);
        }
    }

    private Notification.Builder notification(int title, int text) {
        PendingIntent settings = PendingIntent.getActivity(this, 0,
                new Intent(this, VPenSettingsActivity.class), PendingIntent.FLAG_IMMUTABLE
                        | PendingIntent.FLAG_UPDATE_CURRENT);
        return new Notification.Builder(this, CHANNEL_ID)
                .setSmallIcon(R.drawable.ic_vpen)
                .setContentTitle(getString(title))
                .setContentText(getString(text))
                .setContentIntent(settings)
                .setOnlyAlertOnce(true);
    }

    private void reportTouchError(int result) {
        Log.e(TAG, "Touch mode request failed: " + Os.strerror(-result) + " (" + result + ")");
        mNotifications.notify(ERROR_NOTIFICATION,
                notification(R.string.vpen_error_title, R.string.vpen_error_text).build());
    }

    private void vibrate() {
        Vibrator vibrator = getSystemService(Vibrator.class);
        if (mPreferences.getBoolean("vpen_feedback", true)
                && vibrator != null && vibrator.hasVibrator()) {
            vibrator.vibrate(VibrationEffect.createOneShot(200, VibrationEffect.DEFAULT_AMPLITUDE));
        }
    }

    private void launchSelectedApp() {
        ComponentName component = ComponentName.unflattenFromString(
                mPreferences.getString("vpen_app", ""));
        if (component == null || getPackageName().equals(component.getPackageName())) {
            return;
        }
        PowerManager power = getSystemService(PowerManager.class);
        KeyguardManager keyguard = getSystemService(KeyguardManager.class);
        TelecomManager telecom = getSystemService(TelecomManager.class);
        if (!power.isInteractive() || keyguard.isKeyguardLocked()
                || Settings.Global.getInt(getContentResolver(),
                        Settings.Global.DEVICE_PROVISIONED, 0) == 0
                || Settings.Secure.getInt(getContentResolver(),
                        Settings.Secure.USER_SETUP_COMPLETE, 0) == 0) {
            return;
        }
        try {
            if (telecom == null || telecom.isInCall()) {
                return;
            }
            ActivityInfo activity = getPackageManager().getActivityInfo(component, 0);
            if (!activity.exported || !activity.enabled || !activity.applicationInfo.enabled) {
                return;
            }
            Intent intent = new Intent(Intent.ACTION_MAIN)
                    .addCategory(Intent.CATEGORY_LAUNCHER)
                    .setComponent(component)
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK
                            | Intent.FLAG_ACTIVITY_RESET_TASK_IF_NEEDED);
            startActivity(intent);
        } catch (PackageManager.NameNotFoundException | ActivityNotFoundException
                | SecurityException e) {
            Log.w(TAG, "Cannot launch selected pen app", e);
        }
    }

    static {
        System.loadLibrary("tm_switch");
    }
}
