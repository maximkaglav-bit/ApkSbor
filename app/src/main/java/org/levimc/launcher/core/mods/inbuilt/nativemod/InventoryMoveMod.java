package org.levimc.launcher.core.mods.inbuilt.nativemod;

public final class InventoryMoveMod {
    private InventoryMoveMod() {}

    public static boolean initialize() {
        return MovementNative.initialize();
    }

    public static boolean setEnabled(boolean enabled) {
        if (enabled && !initialize()) return false;
        if (MovementNative.isInitialized()) {
            MovementNative.nativeSetInventoryMoveEnabled(enabled);
        }
        return true;
    }

    public static boolean isEnabled() {
        return MovementNative.isInitialized() && MovementNative.nativeIsInventoryMoveEnabled();
    }

    public static boolean isInitialized() {
        return MovementNative.isInitialized();
    }

    public static void setInput(float right, float forward) {
        if (MovementNative.isInitialized()) {
            MovementNative.nativeSetInventoryMoveInput(right, forward);
        }
    }

    public static void setMenuOpen(boolean open) {
        if (MovementNative.isInitialized()) {
            MovementNative.nativeSetInventoryMoveMenuOpen(open);
        }
    }
}
