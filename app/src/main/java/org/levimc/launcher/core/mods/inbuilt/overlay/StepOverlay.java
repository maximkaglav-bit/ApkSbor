package org.levimc.launcher.core.mods.inbuilt.overlay;

import android.app.Activity;

import org.levimc.launcher.R;
import org.levimc.launcher.core.mods.inbuilt.manager.InbuiltModManager;
import org.levimc.launcher.core.mods.inbuilt.model.ModIds;
import org.levimc.launcher.core.mods.inbuilt.nativemod.StepMod;

public class StepOverlay extends MovementToggleOverlay {
    public StepOverlay(Activity activity) {
        super(activity);
    }

    @Override
    protected String getModId() {
        return ModIds.STEP;
    }

    @Override
    protected boolean enableNative() {
        return StepMod.setEnabled(true);
    }

    @Override
    protected void disableNative() {
        StepMod.setEnabled(false);
    }

    @Override
    protected void applyNativeSettings(InbuiltModManager manager) {
        StepMod.setHeight(manager.getStepHeight());
        StepMod.setDebug(manager.isSpeedDebug());
    }

    @Override
    protected int getActiveIconResource() {
        return R.drawable.ic_step_pressed;
    }

    @Override
    protected int getInactiveIconResource() {
        return R.drawable.ic_step_normal;
    }

    @Override
    protected int getUnavailableMessage() {
        return R.string.step_mod_unavailable;
    }
}
