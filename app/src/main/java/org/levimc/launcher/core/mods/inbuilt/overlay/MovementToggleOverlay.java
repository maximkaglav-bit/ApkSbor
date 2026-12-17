package org.levimc.launcher.core.mods.inbuilt.overlay;

import android.app.Activity;
import android.widget.ImageButton;
import android.widget.Toast;

import org.levimc.launcher.R;
import org.levimc.launcher.core.mods.inbuilt.manager.InbuiltModManager;

public abstract class MovementToggleOverlay extends BaseOverlayButton {
    protected boolean isActive = false;

    protected MovementToggleOverlay(Activity activity) {
        super(activity);
    }

    protected abstract boolean enableNative();

    protected abstract void disableNative();

    protected abstract void applyNativeSettings(InbuiltModManager manager);

    protected abstract int getActiveIconResource();

    protected abstract int getInactiveIconResource();

    protected abstract int getUnavailableMessage();

    @Override
    protected int getIconResource() {
        return isActive ? getActiveIconResource() : getInactiveIconResource();
    }

    private void updateButtonState(boolean active) {
        if (overlayView != null) {
            ImageButton btn = overlayView.findViewById(R.id.mod_overlay_button);
            if (btn != null) {
                btn.setAlpha(getButtonOpacity());
                btn.setImageResource(active ? getActiveIconResource()
                        : getInactiveIconResource());
            }
        }
    }

    @Override
    public void show(int startX, int startY) {
        InbuiltModManager manager = InbuiltModManager.getInstance(activity);
        if (!isActive && manager.resolveInbuiltModEnabled(getModId(), false)) {
            if (enableNative()) {
                isActive = true;
                applyNativeSettings(manager);
            }
        }
        super.show(startX, startY);
    }

    @Override
    protected void onButtonClick() {
        boolean nextState = !isActive;
        if (nextState) {
            InbuiltModManager manager = InbuiltModManager.getInstance(activity);
            if (!enableNative()) {
                Toast.makeText(activity, getUnavailableMessage(), Toast.LENGTH_SHORT)
                        .show();
                nextState = false;
            } else {
                applyNativeSettings(manager);
            }
        } else {
            disableNative();
        }
        isActive = nextState;
        updateButtonState(isActive);
    }

    @Override
    public void applyConfigurationChanges() {
        super.applyConfigurationChanges();
        if (isActive) applyNativeSettings(InbuiltModManager.getInstance(activity));
    }

    @Override
    public void hide() {
        if (isActive) {
            disableNative();
            isActive = false;
            updateButtonState(false);
        }
        super.hide();
    }

    @Override
    protected boolean isShortcutActive() {
        return isActive;
    }

    @Override
    protected boolean autoActivateOnConfig() {
        return true;
    }
}
