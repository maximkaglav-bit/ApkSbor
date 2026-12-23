package org.levimc.launcher.core.mods.inbuilt.overlay;

import android.app.Activity;
import android.view.View;

import org.levimc.launcher.R;
import org.levimc.launcher.core.mods.inbuilt.model.ModIds;
import org.levimc.launcher.core.mods.inbuilt.nativemod.InventoryMoveMod;

public class InventoryMoveOverlay extends BaseOverlayButton {
    private InventoryJoystickView joystickView;
    private boolean active;

    public InventoryMoveOverlay(Activity activity) {
        super(activity);
    }

    @Override
    protected String getModId() {
        return ModIds.INVENTORY_MOVE;
    }

    @Override
    protected int getLayoutResource() {
        return R.layout.overlay_inventory_joystick;
    }

    @Override
    protected int getIconResource() {
        return R.drawable.ic_inventory_move_normal;
    }

    @Override
    protected void configureOverlayView(View view) {
        joystickView = view.findViewById(R.id.inventory_joystick_view);
        if (joystickView != null) {
            joystickView.setListener(InventoryMoveMod::setInput);
        }
    }

    @Override
    protected void onButtonClick() {
    }

    @Override
    public void onModuleConfigEnabled() {
        active = InventoryMoveMod.setEnabled(true);
        if (!active) return;
        InventoryMoveMod.setInput(0f, 0f);
    }

    @Override
    public void onModuleConfigDisabled() {
        active = false;
        releaseInput();
        InventoryMoveMod.setMenuOpen(false);
        InventoryMoveMod.setEnabled(false);
    }

    public boolean isActive() {
        return active;
    }

    public void releaseInput() {
        InventoryMoveMod.setInput(0f, 0f);
        if (joystickView != null) joystickView.reset();
    }

    @Override
    public void hide() {
        active = false;
        releaseInput();
        InventoryMoveMod.setMenuOpen(false);
        InventoryMoveMod.setEnabled(false);
        joystickView = null;
        super.hide();
    }
}
