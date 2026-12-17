package org.levimc.launcher.core.mods.inbuilt.nativemod;

final class MovementNative {
    private static boolean libraryLoaded;
    private static boolean initialized;
    private static long lastInitAttempt;

    private MovementNative() {}

    private static synchronized boolean loadLibrary() {
        if (libraryLoaded) return true;
        try {
            System.loadLibrary("speedmod");
            libraryLoaded = true;
        } catch (UnsatisfiedLinkError ignored) {
            libraryLoaded = false;
        }
        return libraryLoaded;
    }

    static synchronized boolean initialize() {
        if (initialized) return true;
        long now = System.currentTimeMillis();
        if (now - lastInitAttempt < 2000) return false;
        lastInitAttempt = now;
        if (!loadLibrary()) return false;
        initialized = nativeInit();
        return initialized;
    }

    static boolean isInitialized() {
        return initialized;
    }

    static native boolean nativeInit();
    static native void nativeSetSpeedEnabled(boolean enabled);
    static native boolean nativeIsSpeedEnabled();
    static native void nativeSetSpeedMode(int mode);
    static native void nativeSetSpeedMultiplier(float multiplier);
    static native void nativeSetSpeedMax(float maxSpeed);
    static native void nativeSetSpeedAutoSprint(boolean enabled);
    static native void nativeSetFlyEnabled(boolean enabled);
    static native boolean nativeIsFlyEnabled();
    static native void nativeSetFlyMode(int mode);
    static native void nativeSetFlySpeed(float speed);
    static native void nativeSetFlyVerticalSpeed(float speed);
    static native void nativeSetFlyGlideSpeed(float speed);
    static native void nativeSetStepEnabled(boolean enabled);
    static native boolean nativeIsStepEnabled();
    static native void nativeSetStepHeight(float height);
    static native void nativeSetBlockFlyEnabled(boolean enabled);
    static native boolean nativeIsBlockFlyEnabled();
    static native void nativeSetBlockFlyDelay(int ticks);
    static native void nativeSetBlockFlyBehind(boolean enabled);
    static native void nativeSetDebug(boolean enabled);
}
