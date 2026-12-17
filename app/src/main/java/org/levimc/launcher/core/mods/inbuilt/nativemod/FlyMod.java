package org.levimc.launcher.core.mods.inbuilt.nativemod;

public final class FlyMod {
    private FlyMod() {}

    public static boolean initialize() {
        return MovementNative.initialize();
    }

    public static boolean setEnabled(boolean enabled) {
        if (enabled && !initialize()) return false;
        if (MovementNative.isInitialized()) {
            MovementNative.nativeSetFlyEnabled(enabled);
        }
        return true;
    }

    public static boolean isEnabled() {
        return MovementNative.isInitialized() && MovementNative.nativeIsFlyEnabled();
    }

    public static boolean isInitialized() {
        return MovementNative.isInitialized();
    }

    public static void setMode(int mode) {
        if (MovementNative.isInitialized()) MovementNative.nativeSetFlyMode(mode);
    }

    public static void setSpeed(float speed) {
        if (MovementNative.isInitialized()) MovementNative.nativeSetFlySpeed(speed);
    }

    public static void setVerticalSpeed(float speed) {
        if (MovementNative.isInitialized()) {
            MovementNative.nativeSetFlyVerticalSpeed(speed);
        }
    }

    public static void setGlideSpeed(float speed) {
        if (MovementNative.isInitialized()) {
            MovementNative.nativeSetFlyGlideSpeed(speed);
        }
    }

    public static void setDebug(boolean enabled) {
        if (MovementNative.isInitialized()) MovementNative.nativeSetDebug(enabled);
    }
}
