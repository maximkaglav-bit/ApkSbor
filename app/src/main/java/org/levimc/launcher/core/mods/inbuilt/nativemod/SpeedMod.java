package org.levimc.launcher.core.mods.inbuilt.nativemod;

public final class SpeedMod {
    private SpeedMod() {}

    public static boolean initialize() {
        return MovementNative.initialize();
    }

    public static boolean setEnabled(boolean enabled) {
        if (enabled && !initialize()) return false;
        if (MovementNative.isInitialized()) {
            MovementNative.nativeSetSpeedEnabled(enabled);
        }
        return true;
    }

    public static boolean isEnabled() {
        return MovementNative.isInitialized() && MovementNative.nativeIsSpeedEnabled();
    }

    public static boolean isInitialized() {
        return MovementNative.isInitialized();
    }

    public static void setMode(int mode) {
        if (MovementNative.isInitialized()) MovementNative.nativeSetSpeedMode(mode);
    }

    public static void setMultiplier(float multiplier) {
        if (MovementNative.isInitialized()) {
            MovementNative.nativeSetSpeedMultiplier(multiplier);
        }
    }

    public static void setMaxSpeed(float maxSpeed) {
        if (MovementNative.isInitialized()) MovementNative.nativeSetSpeedMax(maxSpeed);
    }

    public static void setAutoSprint(boolean enabled) {
        if (MovementNative.isInitialized()) {
            MovementNative.nativeSetSpeedAutoSprint(enabled);
        }
    }

    public static void setDebug(boolean enabled) {
        if (MovementNative.isInitialized()) MovementNative.nativeSetDebug(enabled);
    }
}
