package com.dsrnative.app;

import android.app.Activity;
import android.content.Context;
import android.os.Build;
import android.os.CombinedVibration;
import android.os.SystemClock;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.os.VibratorManager;
import android.util.Log;
import android.view.InputDevice;

/**
 * Controller vibration: the game's rumble (one strength per side, 0..1) on the motors of a connected game
 * controller, or on the phone's own vibration motor when no controller has one. Called from the native dsr-rumble
 * thread (android_main.cpp, StartRumble) on each change and every 100 ms while it lasts; each call plays a pulse of
 * PULSE_MS, so a steady rumble does not stop between calls and a lost "stop" ends by itself.
 *
 * Android 12+ drives a controller's motors one by one (VibratorManager: left and right); older versions have one
 * vibrator per controller (both sides combined). Motors without amplitude control only switch on for strong rumble.
 */
final class Rumble {
    private static final String TAG = "DSRNative";
    private static final int PULSE_MS = 200;
    private static final float ON_OFF_THRESHOLD = 0.3f;  // motors without amplitude control: on from this strength

    private static Context sContext;
    private static Vibrator sPhone;
    // The controller in use (rescanned every few seconds: controllers come and go).
    private static long sScannedAt;
    private static int sDeviceId = -1;
    private static VibratorManager sPadManager;  // Android 12+
    private static int[] sPadIds;
    private static Vibrator sPadVibrator;  // older Android: one vibrator per controller
    private static String sTargetLogged = "";
    private static boolean sActive;      // something is vibrating (a stop is needed when the rumble ends)
    private static boolean sUsedPhone;   // the phone's motor was used (cancel it only then: touch haptics share it)

    private Rumble() {}

    static void attach(Activity activity) {
        sContext = activity.getApplicationContext();
        if (Build.VERSION.SDK_INT >= 31) {
            VibratorManager vm = (VibratorManager) sContext.getSystemService(Context.VIBRATOR_MANAGER_SERVICE);
            sPhone = vm != null ? vm.getDefaultVibrator() : null;
        } else {
            sPhone = (Vibrator) sContext.getSystemService(Context.VIBRATOR_SERVICE);
        }
    }

    private static boolean isController(InputDevice d) {
        if (d == null || d.isVirtual()) return false;
        final int s = d.getSources();
        return (s & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
                || (s & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK;
    }

    private static void scan() {
        final long now = SystemClock.uptimeMillis();
        if (sScannedAt != 0 && now - sScannedAt < 3000) return;
        sScannedAt = now;
        sDeviceId = -1;
        sPadManager = null;
        sPadIds = null;
        sPadVibrator = null;
        String target = "the phone's motor";
        for (int id : InputDevice.getDeviceIds()) {
            InputDevice d = InputDevice.getDevice(id);
            if (!isController(d)) continue;
            if (Build.VERSION.SDK_INT >= 31) {
                VibratorManager m = d.getVibratorManager();
                int[] ids = m.getVibratorIds();
                if (ids.length == 0) continue;
                sDeviceId = id;
                sPadManager = m;
                sPadIds = ids;
                target = d.getName() + " (" + ids.length + " motor" + (ids.length == 1 ? "" : "s") + ")";
                break;
            } else {
                Vibrator v = d.getVibrator();
                if (v == null || !v.hasVibrator()) continue;
                sDeviceId = id;
                sPadVibrator = v;
                target = d.getName();
                break;
            }
        }
        if (sDeviceId < 0 && (sPhone == null || !sPhone.hasVibrator())) target = "nothing (no motor found)";
        if (!target.equals(sTargetLogged)) {
            sTargetLogged = target;
            Log.i(TAG, "vibration: on " + target);
        }
    }

    /** A pulse at `strength` (0..1) for a motor, or null when it should be still. */
    private static VibrationEffect effect(float strength, Vibrator v) {
        if (strength <= 0f) return null;
        if (v != null && v.hasAmplitudeControl()) {
            int amp = Math.max(1, Math.min(255, Math.round(strength * 255f)));
            return VibrationEffect.createOneShot(PULSE_MS, amp);
        }
        return strength >= ON_OFF_THRESHOLD ? VibrationEffect.createOneShot(PULSE_MS, VibrationEffect.DEFAULT_AMPLITUDE)
                                            : null;
    }

    private static void stop() {
        if (!sActive) return;
        sActive = false;
        if (Build.VERSION.SDK_INT >= 31 && sPadManager != null) sPadManager.cancel();
        if (sPadVibrator != null) sPadVibrator.cancel();
        if (sUsedPhone && sPhone != null) sPhone.cancel();
        sUsedPhone = false;
    }

    /** The game's rumble, left and right, 0..1 (the strength setting already applied). */
    static void set(float left, float right) {
        if (sContext == null) return;
        try {
            scan();
            if (left <= 0f && right <= 0f) {
                stop();
                return;
            }
            final float both = Math.max(left, right);
            if (Build.VERSION.SDK_INT >= 31 && sPadManager != null && sPadIds != null) {
                CombinedVibration c = null;
                if (sPadIds.length >= 2) {
                    VibrationEffect l = effect(left, sPadManager.getVibrator(sPadIds[0]));
                    VibrationEffect r = effect(right, sPadManager.getVibrator(sPadIds[1]));
                    if (l != null || r != null) {
                        CombinedVibration.ParallelCombination p = CombinedVibration.startParallel();
                        if (l != null) p.addVibrator(sPadIds[0], l);
                        if (r != null) p.addVibrator(sPadIds[1], r);
                        c = p.combine();
                    }
                } else {
                    VibrationEffect e = effect(both, sPadManager.getVibrator(sPadIds[0]));
                    if (e != null) c = CombinedVibration.createParallel(e);
                }
                if (c == null) {
                    stop();
                    return;
                }
                sPadManager.vibrate(c);
                sActive = true;
                return;
            }
            if (sPadVibrator != null) {
                VibrationEffect e = effect(both, sPadVibrator);
                if (e == null) {
                    stop();
                    return;
                }
                sPadVibrator.vibrate(e);
                sActive = true;
                return;
            }
            if (sPhone != null && sPhone.hasVibrator()) {
                VibrationEffect e = effect(both, sPhone);
                if (e == null) {
                    stop();
                    return;
                }
                sPhone.vibrate(e);
                sUsedPhone = true;
                sActive = true;
            }
        } catch (Throwable t) {
            Log.w(TAG, "vibration failed: " + t);
            sScannedAt = 0;  // rescan next time (the controller may have gone)
        }
    }
}
