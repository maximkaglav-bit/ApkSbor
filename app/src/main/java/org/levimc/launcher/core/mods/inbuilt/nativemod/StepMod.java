package org.levimc.launcher.core.mods.inbuilt.nativemod;

public final class StepMod {
    private StepMod() {}

    public static boolean initialize() {
        return MovementNative.initialize();
    }

    public static boolean setEnabled(boolean enabled) {
        if (enabled && !initialize()) return false;
        if (MovementNative.isInitialized()) {
            MovementNative.nativeSetStepEnabled(enabled);
        }
        return true;
    }

    public static boolean isEnabled() {
        return MovementNative.isInitialized() && MovementNative.nativeIsStepEnabled();
    }

    public static boolean isInitialized() {
        return MovementNative.isInitialized();
    }

    public static void setHeight(float height) {
        if (MovementNative.isInitialized()) MovementNative.nativeSetStepHeight(height);
    }

    public static void setDebug(boolean enabled) {
        if (MovementNative.isInitialized()) MovementNative.nativeSetDebug(enabled);
    }
}
