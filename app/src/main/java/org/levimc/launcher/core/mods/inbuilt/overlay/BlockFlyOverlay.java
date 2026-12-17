package org.levimc.launcher.core.mods.inbuilt.overlay;

import android.app.Activity;

import org.levimc.launcher.R;
import org.levimc.launcher.core.mods.inbuilt.manager.InbuiltModManager;
import org.levimc.launcher.core.mods.inbuilt.model.ModIds;
import org.levimc.launcher.core.mods.inbuilt.nativemod.BlockFlyMod;

public class BlockFlyOverlay extends MovementToggleOverlay {
    public BlockFlyOverlay(Activity activity) {
        super(activity);
    }

    @Override
    protected String getModId() {
        return ModIds.BLOCK_FLY;
    }

    @Override
    protected boolean enableNative() {
        return BlockFlyMod.setEnabled(true);
    }

    @Override
    protected void disableNative() {
        BlockFlyMod.setEnabled(false);
    }

    @Override
    protected void applyNativeSettings(InbuiltModManager manager) {
        BlockFlyMod.setDelay(manager.getBlockFlyDelay());
        BlockFlyMod.setPlaceBehind(manager.isBlockFlyBehind());
        BlockFlyMod.setDebug(manager.isSpeedDebug());
    }

    @Override
    protected int getActiveIconResource() {
        return R.drawable.ic_blockfly_pressed;
    }

    @Override
    protected int getInactiveIconResource() {
        return R.drawable.ic_blockfly_normal;
    }

    @Override
    protected int getUnavailableMessage() {
        return R.string.blockfly_mod_unavailable;
    }
}
