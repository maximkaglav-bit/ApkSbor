package org.levimc.launcher.core.mods.inbuilt.overlay;

import android.app.Activity;

import org.levimc.launcher.R;
import org.levimc.launcher.core.mods.inbuilt.manager.InbuiltModManager;
import org.levimc.launcher.core.mods.inbuilt.model.ModIds;
import org.levimc.launcher.core.mods.inbuilt.nativemod.SpeedMod;

public class SpeedOverlay extends MovementToggleOverlay {
    public SpeedOverlay(Activity activity) {
        super(activity);
    }

    @Override
    protected String getModId() {
        return ModIds.SPEED;
    }

    @Override
    protected boolean enableNative() {
        return SpeedMod.setEnabled(true);
    }

    @Override
    protected void disableNative() {
        SpeedMod.setEnabled(false);
    }

    @Override
    protected void applyNativeSettings(InbuiltModManager manager) {
        SpeedMod.setMode(manager.getSpeedMode());
        SpeedMod.setMultiplier(manager.getSpeedMultiplier() / 100f);
        SpeedMod.setAutoSprint(manager.isSpeedAutoSprint());
        SpeedMod.setDebug(manager.isSpeedDebug());
    }

    @Override
    protected int getActiveIconResource() {
        return R.drawable.ic_speed_pressed;
    }

    @Override
    protected int getInactiveIconResource() {
        return R.drawable.ic_speed_normal;
    }

    @Override
    protected int getUnavailableMessage() {
        return R.string.speed_mod_unavailable;
    }
}
