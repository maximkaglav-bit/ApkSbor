package org.levimc.launcher.core.mods.inbuilt.overlay;

import android.app.Activity;

import org.levimc.launcher.R;
import org.levimc.launcher.core.mods.inbuilt.manager.InbuiltModManager;
import org.levimc.launcher.core.mods.inbuilt.model.ModIds;
import org.levimc.launcher.core.mods.inbuilt.nativemod.FlyMod;

public class FlyOverlay extends MovementToggleOverlay {
    public FlyOverlay(Activity activity) {
        super(activity);
    }

    @Override
    protected String getModId() {
        return ModIds.FLY;
    }

    @Override
    protected boolean enableNative() {
        return FlyMod.setEnabled(true);
    }

    @Override
    protected void disableNative() {
        FlyMod.setEnabled(false);
    }

    @Override
    protected void applyNativeSettings(InbuiltModManager manager) {
        FlyMod.setMode(manager.getFlyMode());
        FlyMod.setSpeed(manager.getFlySpeed());
        FlyMod.setVerticalSpeed(manager.getFlyVerticalSpeed());
        FlyMod.setGlideSpeed(manager.getFlyGlideSpeed());
        FlyMod.setDebug(manager.isSpeedDebug());
    }

    @Override
    protected int getActiveIconResource() {
        return R.drawable.ic_fly_pressed;
    }

    @Override
    protected int getInactiveIconResource() {
        return R.drawable.ic_fly_normal;
    }

    @Override
    protected int getUnavailableMessage() {
        return R.string.fly_mod_unavailable;
    }
}
