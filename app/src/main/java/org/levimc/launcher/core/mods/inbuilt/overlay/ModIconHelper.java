package org.levimc.launcher.core.mods.inbuilt.overlay;

import org.levimc.launcher.R;
import org.levimc.launcher.core.mods.inbuilt.model.ModIds;

public class ModIconHelper {
    public static int getModIcon(String modId) {
        return switch (modId) {
            case ModIds.QUICK_DROP -> R.drawable.ic_quick_drop;
            case ModIds.CAMERA_PERSPECTIVE -> R.drawable.ic_camera;
            case ModIds.TOGGLE_HUD -> R.drawable.ic_toggle_hud_normal;
            case ModIds.AUTO_SPRINT -> R.drawable.ic_sprint_normal;
            case ModIds.SPEED -> R.drawable.ic_speed_normal;
            case ModIds.FLY -> R.drawable.ic_fly_normal;
            case ModIds.STEP -> R.drawable.ic_step_normal;
            case ModIds.INVENTORY_MOVE -> R.drawable.ic_inventory_move_normal;
            case ModIds.AIM_ASSIST -> R.drawable.ic_aimassist_normal;
            case ModIds.ESP -> R.drawable.ic_esp_normal;
            case ModIds.TRIGGER_BOT -> R.drawable.ic_trigger_bot_normal;
            case ModIds.CHICK_PET -> R.drawable.chick_idle_1;
            case ModIds.ZOOM -> R.drawable.ic_zoom_normal;
            case ModIds.FPS_DISPLAY -> R.drawable.ic_fps;
            case ModIds.CPS_DISPLAY -> R.drawable.ic_cps;
            case ModIds.SNAPLOOK -> R.drawable.ic_snaplook_normal;
            case ModIds.VIRTUAL_CURSOR -> R.drawable.ic_virtual_cursor;
            case ModIds.GYRO -> R.drawable.ic_gyro_normal;
            case ModIds.POJAV_CONTROLS -> R.drawable.ic_pojav_controls;
            case ModIds.MORE_BUTTONS -> R.drawable.ic_more_buttons_normal;
            case ModIds.HOTBAR_SLOT -> R.drawable.ic_hotbar_slot;
            case ModIds.INVENTORY_SWAP -> R.drawable.ic_auto_swap_normal;
            default -> R.drawable.ic_settings;
        };
    }
}
