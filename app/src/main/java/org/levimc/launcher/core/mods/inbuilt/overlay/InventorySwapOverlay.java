package org.levimc.launcher.core.mods.inbuilt.overlay;

import android.app.Activity;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.widget.ImageButton;
import android.widget.Toast;

import org.levimc.launcher.R;
import org.levimc.launcher.core.mods.ModManager;
import org.levimc.launcher.core.mods.inbuilt.manager.InbuiltModManager;
import org.levimc.launcher.core.mods.inbuilt.model.ModIds;
import org.levimc.launcher.core.mods.inbuilt.nativemod.InventorySwapMod;
import org.levimc.launcher.core.versions.GameVersion;

public class InventorySwapOverlay extends BaseOverlayButton {
    private static final String TAG = "InventorySwap";
    private static final String SUPPORTED_VERSION = "1.26.60";
    private static boolean versionLogged;

    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private boolean initialized;
    private boolean busy;
    private int queuedPresses;
    private int resultAttempts;

    public InventorySwapOverlay(Activity activity) {
        super(activity);
    }

    private boolean isSupportedVersion() {
        GameVersion version = ModManager.getInstance().getCurrentVersion();
        if (!versionLogged) {
            versionLogged = true;
            Log.i(TAG, "Minecraft version=" + (version == null ? "unknown" : version.versionCode));
        }
        return version == null || version.versionCode == null || version.versionCode.isEmpty()
                || version.versionCode.startsWith(SUPPORTED_VERSION);
    }

    @Override
    protected String getModId() {
        return ModIds.INVENTORY_SWAP;
    }

    @Override
    protected int getIconResource() {
        return busy ? R.drawable.ic_auto_swap_pressed
                : R.drawable.ic_auto_swap_normal;
    }

    @Override
    protected void onButtonClick() {
        if (busy) {
            // Do not throw clicks away while the server round-trip completes.
            // Queue a few presses so rapid tapping really performs every swap.
            if (queuedPresses < 8) queuedPresses++;
            return;
        }
        InbuiltModManager manager = InbuiltModManager.getInstance(activity);
        String itemA = manager.getInventorySwapItemA().trim();
        String itemB = manager.getInventorySwapItemB().trim();
        if (itemA.isEmpty() && itemB.isEmpty()) {
            toast(R.string.auto_swap_set_names);
            return;
        }
        if (!isSupportedVersion()) {
            toast(R.string.auto_swap_unavailable);
            return;
        }
        busy = true;
        queuedPresses = 0;
        resultAttempts = 0;
        updateButtonState(true);

        if (initialized) {
            beginSwap(itemA, itemB);
            return;
        }
        InventorySwapMod.initializeAsync(ok -> {
            if (!busy || activity.isFinishing() || activity.isDestroyed()) return;
            if (!ok) {
                busy = false;
                updateButtonState(false);
                toast(R.string.auto_swap_unavailable);
                return;
            }
            initialized = true;
            beginSwap(itemA, itemB);
        });
    }

    private void beginSwap(String itemA, String itemB) {
        InventorySwapMod.setItems(itemA, itemB);
        InventorySwapMod.setEnabled(true);
        resultAttempts = 0;
        pollSwap();
    }

    private boolean startNextQueued() {
        if (queuedPresses <= 0) return false;
        queuedPresses--;
        InbuiltModManager manager = InbuiltModManager.getInstance(activity);
        beginSwap(manager.getInventorySwapItemA().trim(),
                manager.getInventorySwapItemB().trim());
        return true;
    }

    private void pollSwap() {
        mainHandler.postDelayed(() -> {
            if (!busy || activity.isFinishing() || activity.isDestroyed()) return;
            int status = InventorySwapMod.getStatus();
            if (status == 2) {
                if (startNextQueued()) return;
                busy = false;
                updateButtonState(false);
                toast(R.string.auto_swap_swapped);
                return;
            }
            if (status != 1) {
                queuedPresses = 0;
                busy = false;
                updateButtonState(false);
                int result = InventorySwapMod.getResult();
                switch (result) {
                    case -1 -> toast(R.string.auto_swap_no_totem);
                    case -3 -> toast(R.string.auto_swap_no_local_player);
                    default -> toast(R.string.auto_swap_container_unavailable);
                }
                return;
            }
            if (++resultAttempts < 500) {
                pollSwap();
            } else {
                queuedPresses = 0;
                busy = false;
                updateButtonState(false);
                toast(R.string.auto_swap_container_unavailable);
            }
        }, 16L);
    }

    private void updateButtonState(boolean active) {
        if (overlayView == null) return;
        ImageButton button = overlayView.findViewById(R.id.mod_overlay_button);
        if (button != null) {
            button.setAlpha(getButtonOpacity());
            button.setImageResource(active ? R.drawable.ic_auto_swap_pressed
                    : R.drawable.ic_auto_swap_normal);
        }
    }

    @Override
    public void hide() {
        busy = false;
        if (initialized) InventorySwapMod.reset();
        updateButtonState(false);
        super.hide();
    }

    @Override
    protected boolean isShortcutActive() {
        return busy;
    }

    @Override
    protected boolean autoActivateOnConfig() {
        return false;
    }

    @Override
    public void onModuleConfigDisabled() {
        busy = false;
        if (initialized) InventorySwapMod.reset();
        updateButtonState(false);
    }

    private void toast(int res) {
        Toast.makeText(activity, res, Toast.LENGTH_SHORT).show();
    }
}
