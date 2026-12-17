package org.levimc.launcher.core.mods.inbuilt.nativemod;

public final class BlockFlyMod {
    private BlockFlyMod() {}

    public static boolean initialize() {
        return MovementNative.initialize();
    }

    public static boolean setEnabled(boolean enabled) {
        if (enabled && !initialize()) return false;
        if (MovementNative.isInitialized()) {
            MovementNative.nativeSetBlockFlyEnabled(enabled);
        }
        return true;
    }

    public static boolean isEnabled() {
        return MovementNative.isInitialized() && MovementNative.nativeIsBlockFlyEnabled();
    }

    public static boolean isInitialized() {
        return MovementNative.isInitialized();
    }

    public static void setDelay(int ticks) {
        if (MovementNative.isInitialized()) MovementNative.nativeSetBlockFlyDelay(ticks);
    }

    public static void setPlaceBehind(boolean enabled) {
        if (MovementNative.isInitialized()) {
            MovementNative.nativeSetBlockFlyBehind(enabled);
        }
    }

    public static void setDebug(boolean enabled) {
        if (MovementNative.isInitialized()) MovementNative.nativeSetDebug(enabled);
    }
}
