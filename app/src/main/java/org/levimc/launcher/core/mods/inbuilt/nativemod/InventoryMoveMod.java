package org.levimc.launcher.core.mods.inbuilt.nativemod;

public final class InventoryMoveMod {
    private static volatile boolean pendingEnabled;
    private static volatile boolean pendingMenuOpen;
    private static volatile float pendingRight;
    private static volatile float pendingForward;

    private InventoryMoveMod() {}

    public static boolean initialize() {
        if (MovementNative.initialize()) {
            flushPending();
            return true;
        }
        return false;
    }

    public static boolean setEnabled(boolean enabled) {
        pendingEnabled = enabled;
        if (!enabled) {
            pendingMenuOpen = false;
            pendingRight = 0f;
            pendingForward = 0f;
        }
        if (enabled) {
            return initialize();
        }
        if (MovementNative.isInitialized()) {
            MovementNative.nativeSetInventoryMoveEnabled(false);
            MovementNative.nativeSetInventoryMoveInput(0f, 0f);
            MovementNative.nativeSetInventoryMoveMenuOpen(false);
        }
        return true;
    }

    public static boolean isEnabled() {
        if (MovementNative.isInitialized()) {
            return MovementNative.nativeIsInventoryMoveEnabled();
        }
        return pendingEnabled;
    }

    public static boolean isInitialized() {
        return MovementNative.isInitialized();
    }

    public static void setInput(float right, float forward) {
        pendingRight = right;
        pendingForward = forward;
        if (MovementNative.isInitialized()) {
            MovementNative.nativeSetInventoryMoveInput(right, forward);
        }
    }

    public static void setMenuOpen(boolean open) {
        pendingMenuOpen = open;
        if (open && !MovementNative.isInitialized()) {
            initialize();
        }
        if (MovementNative.isInitialized()) {
            MovementNative.nativeSetInventoryMoveMenuOpen(open && pendingEnabled);
        }
    }

    private static void flushPending() {
        if (!MovementNative.isInitialized()) return;
        MovementNative.nativeSetInventoryMoveEnabled(pendingEnabled);
        MovementNative.nativeSetInventoryMoveInput(
                pendingEnabled ? pendingRight : 0f,
                pendingEnabled ? pendingForward : 0f);
        MovementNative.nativeSetInventoryMoveMenuOpen(
                pendingEnabled && pendingMenuOpen);
    }
}
