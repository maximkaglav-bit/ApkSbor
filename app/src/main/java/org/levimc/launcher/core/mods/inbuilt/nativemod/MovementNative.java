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

    private static void ensureBridge() {
        // ClientBridge owns the shared ClientInstance::update,
        // LocalPlayer::normalTick and PlayerAuthInput::write hooks that drive
        // movementNativePreTick/PostTick/AuthInput. AimAssistMod.initializeAsync
        // is the existing entry point that installs those hooks.
        AimAssistMod.initializeAsync(null);
    }

    static synchronized boolean initialize() {
        if (initialized) {
            ensureBridge();
            return true;
        }
        long now = System.currentTimeMillis();
        if (now - lastInitAttempt < 2000) return false;
        lastInitAttempt = now;
        if (!loadLibrary()) return false;
        initialized = nativeInit();
        if (initialized) ensureBridge();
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
    static native void nativeSetInventoryMoveEnabled(boolean enabled);
    static native boolean nativeIsInventoryMoveEnabled();
    static native void nativeSetInventoryMoveInput(float right, float forward);
    static native void nativeSetInventoryMoveMenuOpen(boolean open);
    static native void nativeSetDebug(boolean enabled);
}
