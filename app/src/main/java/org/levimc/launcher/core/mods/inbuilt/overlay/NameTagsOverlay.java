package org.levimc.launcher.core.mods.inbuilt.overlay;

import android.app.Activity;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.ColorFilter;
import android.graphics.Paint;
import android.graphics.PorterDuff;
import android.graphics.PorterDuffColorFilter;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.os.Handler;
import android.os.Looper;
import android.view.Choreographer;
import android.view.View;
import android.view.ViewGroup;
import android.widget.FrameLayout;

import org.levimc.launcher.core.mods.inbuilt.manager.InbuiltModManager;
import org.levimc.launcher.core.mods.inbuilt.nativemod.EspMod;
import org.levimc.launcher.preloader.PreloaderInput;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.Locale;
import java.util.Map;

public class NameTagsOverlay extends View {
    private static final String[] MATERIALS = {
            "", "leather", "chainmail", "iron", "gold", "diamond",
            "netherite", "copper", "turtle", "other"
    };
    private static final String[] PIECES = {
            "helmet", "chestplate", "leggings", "boots"
    };
    private static final String[] EMPTY_LABELS = new String[0];
    private static final int FRIEND_COLOR = 0xFF55FF66;
    private static final int MAX_LABELS = 256;
    private static final int MAX_NAME_LENGTH = 128;
    private static final int MAX_OFFHAND_LENGTH = 96;
    private static final long POLL_INTERVAL_NANOS = 50_000_000L;
    private static final long INIT_RETRY_MS = 2000L;
    private static final long WAKE_INTERVAL_MS = 250L;
    private static final long SHOW_RETRY_MS = 250L;
    private static final int MAX_SHOW_ATTEMPTS = 80;

    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final Paint nameFillPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint nameStrokePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint hpPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint iconPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Bitmap[][] armorIcons = new Bitmap[MATERIALS.length][PIECES.length];
    private final boolean[][] armorAttempted = new boolean[MATERIALS.length][PIECES.length];
    private final Map<String, Bitmap> itemIcons = new HashMap<>();
    private final RectF iconRect = new RectF();
    private final Label[] labels = new Label[MAX_LABELS];
    private final int[] fieldStarts = new int[9];
    private final int[] fieldEnds = new int[9];
    private final ColorFilter leatherFilter =
            new PorterDuffColorFilter(0xFFA0643C, PorterDuff.Mode.MULTIPLY);
    private final ColorFilter otherFilter =
            new PorterDuffColorFilter(0xFF8B8F98, PorterDuff.Mode.MULTIPLY);

    private float density = 1f;
    private int nameColor = 0xFF4E83FF;
    private int nameSize = 11;
    private int armorSize = 15;
    private int nameOutlineColor = 0xFF0A0A12;
    private float armorIconPx = 15f;
    private float iconGap = 1.3f;
    private float hpBaselineOffset = 11f;
    private boolean showArmor = true;
    private boolean showOffhand = true;
    private boolean attached;
    private boolean showPending;
    private boolean frameCallbackPosted;
    private boolean paused;
    private boolean initRequestPending;
    private boolean initRetryScheduled;
    private boolean nativeStateApplied;
    private volatile boolean showing;
    private volatile boolean moduleEnabled;
    private int showAttempts;
    private int labelCount;
    private int pollFailures;
    private long lastPollNanos;
    private String[] lastRawLabels = EMPTY_LABELS;

    private static final class Label {
        float x;
        float y;
        float health;
        int healthTenths = -1;
        int healthTextTenths = -1;
        int armorMask;
        int armorIconCount;
        boolean friend;
        String entry = "";
        int nameStart;
        int nameEnd;
        float nameWidth;
        boolean nameWidthValid;
        String offhand = "";
        String offhandKey = "";
        String healthText = "";
    }

    private final Runnable showRunnable = new Runnable() {
        @Override
        public void run() {
            showPending = false;
            if (!showing || attached) return;
            if (!(getContext() instanceof Activity)) {
                showing = false;
                return;
            }
            Activity activity = (Activity) getContext();
            if (activity.isFinishing() || activity.isDestroyed()) {
                showing = false;
                return;
            }
            try {
                ViewGroup root = activity.findViewById(android.R.id.content);
                if (root == null || !root.isAttachedToWindow()) {
                    retryShow();
                    return;
                }
                if (getParent() != null) {
                    if (!attached) retryShow();
                    return;
                }
                FrameLayout.LayoutParams params = new FrameLayout.LayoutParams(
                        FrameLayout.LayoutParams.MATCH_PARENT,
                        FrameLayout.LayoutParams.MATCH_PARENT);
                root.addView(NameTagsOverlay.this, params);
            } catch (RuntimeException ignored) {
                retryShow();
            }
        }
    };

    private final Runnable wakeRunnable = this::postFrameCallback;
    private final Runnable initRetryRunnable = () -> {
        initRetryScheduled = false;
        requestNativeInit();
    };

    private final Choreographer.FrameCallback frameCallback = new Choreographer.FrameCallback() {
        @Override
        public void doFrame(long frameTimeNanos) {
            frameCallbackPosted = false;
            if (!attached || !moduleEnabled) return;
            if (!gameplayVisible()) {
                if (!paused) {
                    paused = true;
                    clearVisualState();
                }
                scheduleWake();
                return;
            }
            paused = false;
            if (lastPollNanos == 0L || frameTimeNanos - lastPollNanos >= POLL_INTERVAL_NANOS) {
                lastPollNanos = frameTimeNanos;
                pollLabels();
            }
            postFrameCallback();
        }
    };

    public NameTagsOverlay(Activity activity) {
        super(activity);
        setWillNotDraw(false);
        setBackgroundColor(Color.TRANSPARENT);
        setClickable(false);
        setFocusable(false);
        setImportantForAccessibility(IMPORTANT_FOR_ACCESSIBILITY_NO);
        setElevation(90f);
        density = activity.getResources().getDisplayMetrics().density;
        Typeface typeface = Typeface.create("sans-serif-medium", Typeface.BOLD);
        nameFillPaint.setStyle(Paint.Style.FILL);
        nameFillPaint.setTextAlign(Paint.Align.CENTER);
        nameFillPaint.setTypeface(typeface);
        nameStrokePaint.setStyle(Paint.Style.STROKE);
        nameStrokePaint.setStrokeJoin(Paint.Join.ROUND);
        nameStrokePaint.setTextAlign(Paint.Align.CENTER);
        nameStrokePaint.setTypeface(typeface);
        hpPaint.setStyle(Paint.Style.FILL);
        hpPaint.setTextAlign(Paint.Align.CENTER);
        hpPaint.setTypeface(typeface);
        iconPaint.setFilterBitmap(true);
        iconPaint.setDither(true);
        for (int i = 0; i < MAX_LABELS; i++) {
            labels[i] = new Label();
        }
        InbuiltModManager manager = InbuiltModManager.getInstance(getContext());
        moduleEnabled = manager.isNameTagsEnabled();
        loadConfig();
    }

    public void applyConfigurationChanges() {
        if (Looper.myLooper() != Looper.getMainLooper()) {
            mainHandler.post(this::applyConfigurationChanges);
            return;
        }
        loadConfig();
        if (attached && moduleEnabled && gameplayVisible()) {
            lastPollNanos = 0L;
            pollLabels();
        }
        invalidate();
        if (attached) postFrameCallback();
    }

    private void loadConfig() {
        InbuiltModManager manager = InbuiltModManager.getInstance(getContext());
        nameColor = manager.getNameTagColor();
        nameSize = manager.getNameTagSize();
        armorSize = manager.getNameTagArmorSize();
        nameOutlineColor = manager.getNameTagOutlineColor();
        showArmor = manager.isNameTagShowArmor();
        showOffhand = manager.isNameTagShowOffhand();
        configurePaints();
        invalidateLabelMetrics();
    }

    private void configurePaints() {
        float namePx = nameSize * density;
        nameFillPaint.setTextSize(namePx);
        nameStrokePaint.setTextSize(namePx);
        nameStrokePaint.setStrokeWidth(Math.max(2f, nameSize * 0.16f) * density);
        nameStrokePaint.setColor(nameOutlineColor);
        hpPaint.setTextSize(Math.max(8f, nameSize * 0.82f) * density);
        armorIconPx = Math.max(8, armorSize) * density;
        iconGap = 1.3f * density;
        hpBaselineOffset = dp(11f) + namePx * 0.15f;
    }

    private void invalidateLabelMetrics() {
        for (int i = 0; i < labelCount; i++) {
            labels[i].nameWidthValid = false;
        }
    }

    public void show() {
        if (Looper.myLooper() != Looper.getMainLooper()) {
            mainHandler.post(this::show);
            return;
        }
        if (showing && (attached || showPending)) return;
        showing = true;
        showPending = true;
        showAttempts = 0;
        mainHandler.removeCallbacks(showRunnable);
        mainHandler.postDelayed(showRunnable, 100L);
    }

    private void retryShow() {
        if (++showAttempts < MAX_SHOW_ATTEMPTS) {
            showPending = true;
            mainHandler.postDelayed(showRunnable, SHOW_RETRY_MS);
        } else {
            showing = false;
        }
    }

    public void hide() {
        if (Looper.myLooper() != Looper.getMainLooper()) {
            mainHandler.post(this::hide);
            return;
        }
        showing = false;
        showPending = false;
        attached = false;
        paused = false;
        nativeStateApplied = false;
        initRetryScheduled = false;
        frameCallbackPosted = false;
        mainHandler.removeCallbacks(showRunnable);
        mainHandler.removeCallbacks(wakeRunnable);
        mainHandler.removeCallbacks(initRetryRunnable);
        try {
            Choreographer.getInstance().removeFrameCallback(frameCallback);
        } catch (RuntimeException ignored) {
        }
        if (EspMod.isInitialized()) EspMod.setNameTags(false);
        clearVisualState();
        try {
            if (getParent() instanceof ViewGroup) {
                ((ViewGroup) getParent()).removeView(this);
            }
        } catch (RuntimeException ignored) {
        }
    }

    public void setModuleEnabled(boolean enabled) {
        if (Looper.myLooper() != Looper.getMainLooper()) {
            mainHandler.post(() -> setModuleEnabled(enabled));
            return;
        }
        if (moduleEnabled == enabled) {
            if (enabled && attached && EspMod.isInitialized() && !nativeStateApplied) {
                applyNativeState();
                lastPollNanos = 0L;
                postFrameCallback();
            }
            return;
        }
        moduleEnabled = enabled;
        nativeStateApplied = false;
        if (!enabled) {
            if (EspMod.isInitialized()) EspMod.setNameTags(false);
            mainHandler.removeCallbacks(wakeRunnable);
            clearVisualState();
            return;
        }
        if (attached) {
            paused = false;
            lastPollNanos = 0L;
            if (EspMod.isInitialized()) applyNativeState();
            else requestNativeInit();
            postFrameCallback();
        }
    }

    @Override
    protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        attached = true;
        showing = true;
        showPending = false;
        paused = false;
        nativeStateApplied = false;
        clearVisualState();
        loadConfig();
        InbuiltModManager manager = InbuiltModManager.getInstance(getContext());
        moduleEnabled = manager.isNameTagsEnabled();
        updateSurfaceSize(getWidth(), getHeight());
        requestNativeInit();
        lastPollNanos = 0L;
        postFrameCallback();
    }

    @Override
    protected void onDetachedFromWindow() {
        attached = false;
        paused = false;
        frameCallbackPosted = false;
        nativeStateApplied = false;
        initRetryScheduled = false;
        showPending = false;
        mainHandler.removeCallbacks(showRunnable);
        mainHandler.removeCallbacks(wakeRunnable);
        mainHandler.removeCallbacks(initRetryRunnable);
        try {
            Choreographer.getInstance().removeFrameCallback(frameCallback);
        } catch (RuntimeException ignored) {
        }
        if (EspMod.isInitialized()) EspMod.setNameTags(false);
        super.onDetachedFromWindow();
    }

    private void requestNativeInit() {
        if (!attached) return;
        if (EspMod.isInitialized()) {
            applyNativeState();
            return;
        }
        if (initRequestPending || initRetryScheduled) return;
        initRequestPending = true;
        try {
            EspMod.initializeAsync(ok -> mainHandler.post(() -> {
                initRequestPending = false;
                if (!attached) return;
                if (ok && EspMod.isInitialized()) {
                    applyNativeState();
                    lastPollNanos = 0L;
                    postFrameCallback();
                } else {
                    scheduleInitRetry();
                }
            }));
        } catch (RuntimeException ignored) {
            initRequestPending = false;
            scheduleInitRetry();
        }
    }

    private void scheduleInitRetry() {
        if (!attached || initRetryScheduled) return;
        initRetryScheduled = true;
        mainHandler.postDelayed(initRetryRunnable, INIT_RETRY_MS);
    }

    private void applyNativeState() {
        if (!attached || !EspMod.isInitialized()) return;
        // NameTags use the same ESP scan; keep the 100 block range used by
        // the previous implementation so names do not disappear earlier than boxes.
        EspMod.setRange(100.0f);
        int w = getWidth();
        int h = getHeight();
        if (w > 0 && h > 0) EspMod.setNameTagScreenSize(w, h);
        EspMod.setNameTags(moduleEnabled && showing);
        nativeStateApplied = true;
    }

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        super.onSizeChanged(w, h, oldw, oldh);
        if (oldw > 0 && oldh > 0 && (w != oldw || h != oldh)) {
            clearVisualState();
        }
        updateSurfaceSize(w, h);
        lastPollNanos = 0L;
        if (attached) postFrameCallback();
    }

    private void updateSurfaceSize(int w, int h) {
        if (w > 0 && h > 0 && EspMod.isInitialized()) {
            EspMod.setNameTagScreenSize(w, h);
        }
    }

    private void postFrameCallback() {
        if (frameCallbackPosted || !attached || !moduleEnabled) return;
        try {
            frameCallbackPosted = true;
            Choreographer.getInstance().postFrameCallback(frameCallback);
        } catch (RuntimeException ignored) {
            frameCallbackPosted = false;
        }
    }

    private void scheduleWake() {
        mainHandler.removeCallbacks(wakeRunnable);
        mainHandler.postDelayed(wakeRunnable, WAKE_INTERVAL_MS);
    }

    private boolean gameplayVisible() {
        boolean hudOpen = PreloaderInput.isHudScreenOpen();
        boolean pauseOpen = PreloaderInput.isPauseMenuOpen();
        boolean menuOpen = PreloaderInput.isShowingMenu();
        InbuiltOverlayManager manager = InbuiltOverlayManager.getInstance();
        boolean modMenu = manager != null && manager.isModMenuShowing();
        return hudOpen && !pauseOpen && !menuOpen && !modMenu;
    }

    private void clearVisualState() {
        labelCount = 0;
        lastRawLabels = EMPTY_LABELS;
        pollFailures = 0;
        invalidate();
    }

    private void pollLabels() {
        String[] next = null;
        boolean failed = false;
        if (moduleEnabled && attached && gameplayVisible() && EspMod.isInitialized()) {
            try {
                next = EspMod.getNameTags();
            } catch (Throwable ignored) {
                failed = true;
            }
        }
        if (failed) {
            if (++pollFailures >= 3) clearVisualState();
            return;
        }
        pollFailures = 0;
        if (next == null) {
            if (labelCount != 0 || lastRawLabels.length != 0) {
                labelCount = 0;
                lastRawLabels = EMPTY_LABELS;
                invalidate();
            }
            return;
        }
        if (!Arrays.equals(lastRawLabels, next)) {
            lastRawLabels = next;
            labelCount = parseLabels(next);
            invalidate();
        }
    }

    private int parseLabels(String[] raw) {
        int count = 0;
        int limit = Math.min(raw.length, MAX_LABELS);
        for (int i = 0; i < limit; i++) {
            String entry = raw[i];
            if (entry == null || entry.length() < 3) continue;
            if (parseInto(labels[count], entry)) count++;
        }
        return count;
    }

    private boolean parseInto(Label label, String entry) {
        int len = entry.length();
        int fieldCount = 0;
        int start = 0;
        for (int i = 0; i < len && fieldCount < 8; i++) {
            if (entry.charAt(i) == '\t') {
                fieldStarts[fieldCount] = start;
                fieldEnds[fieldCount] = i;
                fieldCount++;
                start = i + 1;
            }
        }
        fieldStarts[fieldCount] = start;
        fieldEnds[fieldCount] = len;
        fieldCount++;
        if (fieldCount < 4) return false;

        double x = parseDecimal(entry, fieldStarts[0], fieldEnds[0]);
        double y = parseDecimal(entry, fieldStarts[1], fieldEnds[1]);
        if (!Double.isFinite(x) || !Double.isFinite(y)) return false;
        float fx = (float) x;
        float fy = (float) y;
        if (!Float.isFinite(fx) || !Float.isFinite(fy)) return false;
        int viewW = getWidth();
        int viewH = getHeight();
        if (viewW > 0 && (fx < -128f || fx > viewW + 128f)) return false;
        if (viewH > 0 && (fy < -128f || fy > viewH + 128f)) return false;

        int nameField;
        int armorMask = 0;
        boolean friend = false;
        int healthTenths = -1;
        int offStart = 0;
        int offEnd = 0;
        if (fieldCount >= 9) {
            nameField = 8;
            double health = parseDecimal(entry, fieldStarts[4], fieldEnds[4]);
            if (Double.isFinite(health) && health > 0.0 && health <= 1_000_000.0) {
                healthTenths = (int) Math.round(health * 10.0);
            }
            long mask = parseHexUnsigned(entry, fieldStarts[5], fieldEnds[5]);
            if (mask >= 0L) armorMask = (int) mask;
            double friendValue = parseDecimal(entry, fieldStarts[6], fieldEnds[6]);
            friend = friendValue > 0.5;
            offStart = fieldStarts[7];
            offEnd = fieldEnds[7];
        } else if (fieldCount >= 7) {
            nameField = 6;
            long mask = parseHexUnsigned(entry, fieldStarts[5], fieldEnds[5]);
            if (mask >= 0L) armorMask = (int) mask;
        } else if (fieldCount == 6) {
            nameField = 5;
        } else if (fieldCount == 5) {
            nameField = 4;
        } else {
            nameField = 3;
        }

        int nameStart = fieldStarts[nameField];
        int nameEnd = fieldEnds[nameField];
        int nameLen = nameEnd - nameStart;
        if (nameLen <= 0) return false;
        if (nameLen > MAX_NAME_LENGTH) nameEnd = nameStart + MAX_NAME_LENGTH;
        int stableNameLen = nameEnd - nameStart;
        boolean sameName = label.nameWidthValid
                && (label.nameEnd - label.nameStart) == stableNameLen
                && label.entry.regionMatches(label.nameStart, entry, nameStart, stableNameLen);

        int offLen = offEnd - offStart;
        boolean sameOffhand = offLen >= 0
                && label.offhand.length() == offLen
                && (offLen == 0 || entry.regionMatches(offStart, label.offhand, 0, offLen));
        if (!sameOffhand) {
            String rawOffhand = offLen > 0 && offLen <= MAX_OFFHAND_LENGTH
                    ? entry.substring(offStart, offEnd) : "";
            label.offhand = rawOffhand;
            label.offhandKey = itemKey(rawOffhand);
        }

        label.x = fx;
        label.y = fy;
        label.armorMask = armorMask;
        label.armorIconCount = countArmorIcons(armorMask);
        label.friend = friend;
        if (label.healthTenths != healthTenths) {
            label.healthTenths = healthTenths;
            label.healthTextTenths = -1;
        }
        label.entry = entry;
        label.nameStart = nameStart;
        label.nameEnd = nameEnd;
        if (!sameName) label.nameWidthValid = false;
        return true;
    }

    private static double parseDecimal(String s, int start, int end) {
        int i = start;
        while (i < end && s.charAt(i) <= ' ') i++;
        while (end > i && s.charAt(end - 1) <= ' ') end--;
        if (i >= end) return Double.NaN;
        boolean negative = false;
        char c = s.charAt(i);
        if (c == '-' || c == '+') {
            negative = c == '-';
            i++;
        }
        double value = 0.0;
        int digits = 0;
        while (i < end) {
            c = s.charAt(i);
            if (c < '0' || c > '9') break;
            value = value * 10.0 + (c - '0');
            digits++;
            i++;
        }
        if (i < end && s.charAt(i) == '.') {
            i++;
            double scale = 0.1;
            while (i < end) {
                c = s.charAt(i);
                if (c < '0' || c > '9') break;
                value += (c - '0') * scale;
                scale *= 0.1;
                digits++;
                i++;
            }
        }
        if (digits == 0 || i != end || !Double.isFinite(value)) return Double.NaN;
        return negative ? -value : value;
    }

    private static long parseHexUnsigned(String s, int start, int end) {
        int i = start;
        while (i < end && s.charAt(i) <= ' ') i++;
        while (end > i && s.charAt(end - 1) <= ' ') end--;
        if (i >= end) return -1L;
        long value = 0L;
        int digits = 0;
        for (; i < end; i++) {
            char c = s.charAt(i);
            int d;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
            else return -1L;
            if (digits >= 8) return -1L;
            value = (value << 4) | d;
            digits++;
        }
        return digits == 0 ? -1L : value;
    }

    @Override
    protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        if (!moduleEnabled || labelCount == 0 || getWidth() <= 0 || getHeight() <= 0) return;
        try {
            for (int i = 0; i < labelCount; i++) {
                try {
                    drawLabel(canvas, labels[i]);
                } catch (Throwable ignored) {
                }
            }
        } catch (Throwable ignored) {
        }
    }

    private void drawLabel(Canvas canvas, Label label) {
        if (!label.nameWidthValid) {
            label.nameWidth = nameFillPaint.measureText(
                    label.entry, label.nameStart, label.nameEnd);
            label.nameWidthValid = true;
        }
        final float nameWidth = label.nameWidth;
        final float baseline = label.y;
        final float centerY = baseline + (nameFillPaint.ascent() + nameFillPaint.descent()) * 0.5f;

        if (showArmor && label.armorIconCount > 0) {
            final float iconsWidth = label.armorIconCount * armorIconPx
                    + (label.armorIconCount - 1) * iconGap;
            final float ix = label.x - iconsWidth * 0.5f;
            final float iy = baseline + nameFillPaint.ascent() - dp(4f) - armorIconPx;
            drawArmorRow(canvas, label.armorMask, label.armorIconCount, ix, iy);
        }

        canvas.drawText(label.entry, label.nameStart, label.nameEnd,
                label.x, baseline, nameStrokePaint);
        nameFillPaint.setColor(label.friend ? FRIEND_COLOR : nameColor);
        canvas.drawText(label.entry, label.nameStart, label.nameEnd,
                label.x, baseline, nameFillPaint);

        if (label.healthTenths >= 0) {
            ensureHealthText(label);
            hpPaint.setColor(label.friend ? FRIEND_COLOR : 0xFFFF5A5A);
            canvas.drawText(label.healthText, label.x, baseline + hpBaselineOffset, hpPaint);
        }

        if (showOffhand && !label.offhandKey.isEmpty()) {
            Bitmap item = itemIcon(label.offhandKey);
            if (item != null) {
                final float ix = label.x - nameWidth * 0.5f - dp(3f) - armorIconPx;
                iconRect.set(ix, centerY - armorIconPx * 0.5f,
                        ix + armorIconPx, centerY + armorIconPx * 0.5f);
                drawIcon(canvas, item, iconRect, null);
            }
        }
    }

    private static void ensureHealthText(Label label) {
        if (label.healthTextTenths == label.healthTenths) return;
        int tenths = label.healthTenths;
        label.healthText = "HP " + (tenths / 10) + "." + (char) ('0' + (tenths % 10));
        label.healthTextTenths = tenths;
    }

    private int countArmorIcons(int mask) {
        int count = 0;
        for (int slot = 0; slot < 4; slot++) {
            if (((mask >>> (slot * 8)) & 0xFF) != 0) count++;
        }
        return count;
    }

    private void drawArmorRow(Canvas canvas, int mask, int count,
                              float cursor, float top) {
        for (int slot = 0; slot < 4; slot++) {
            int material = (mask >>> (slot * 8)) & 0xFF;
            if (material == 0) continue;
            Bitmap icon = armorIcon(material, slot);
            if (icon != null) {
                iconRect.set(cursor, top, cursor + armorIconPx, top + armorIconPx);
                drawIcon(canvas, icon, iconRect,
                        material == 1 ? leatherFilter
                                : material == 9 ? otherFilter : null);
            }
            cursor += armorIconPx + iconGap;
            if (--count <= 0) break;
        }
    }

    private void drawIcon(Canvas canvas, Bitmap bitmap, RectF dst, ColorFilter filter) {
        iconPaint.setColorFilter(filter);
        canvas.drawBitmap(bitmap, null, dst, iconPaint);
        iconPaint.setColorFilter(null);
    }

    private Bitmap itemIcon(String key) {
        if (key == null || key.isEmpty()) return null;
        if (itemIcons.containsKey(key)) return itemIcons.get(key);
        Bitmap bitmap = null;
        try {
            for (String candidate : itemCandidates(key)) {
                int resource = getResources().getIdentifier(
                        "item_" + candidate, "drawable", getContext().getPackageName());
                if (resource != 0) {
                    bitmap = BitmapFactory.decodeResource(getResources(), resource);
                    break;
                }
            }
        } catch (RuntimeException | OutOfMemoryError ignored) {
            bitmap = null;
        }
        itemIcons.put(key, bitmap);
        return bitmap;
    }

    private static String itemKey(String raw) {
        if (raw == null) return "";
        String key = raw.trim().toLowerCase(Locale.US).replace(' ', '_');
        int colon = key.indexOf(':');
        if (colon >= 0) key = key.substring(colon + 1);
        return key.length() > 64 ? "" : key;
    }

    private static String[] itemCandidates(String key) {
        ArrayList<String> out = new ArrayList<>();
        out.add(key);
        if (key.endsWith("_bucket")) {
            out.add("bucket_" + key.substring(0, key.length() - 7));
        }
        if (key.endsWith("_boat")) {
            out.add("boat_" + key.substring(0, key.length() - 5));
        }
        if (key.startsWith("wooden_")) {
            out.add("wood_" + key.substring(7));
        }
        if (key.startsWith("golden_")) {
            out.add("gold_" + key.substring(7));
        }
        if (key.startsWith("cooked_")) {
            out.add(key.substring(7) + "_cooked");
        }
        if (key.startsWith("raw_")) {
            out.add(key.substring(4) + "_raw");
        }
        if (key.equals("totem_of_undying")) {
            out.add("totem");
        }
        if (key.equals("enchanted_book")) {
            out.add("book_enchanted");
        }
        if (key.equals("writable_book")) {
            out.add("book_writable");
        }
        if (key.equals("written_book")) {
            out.add("book_written");
        }
        if (key.equals("potion")) {
            out.add("potion_bottle_drinkable");
        }
        if (key.equals("splash_potion")) {
            out.add("potion_bottle_splash");
        }
        if (key.equals("lingering_potion")) {
            out.add("potion_bottle_lingering");
        }
        if (key.equals("golden_apple")) {
            out.add("apple_golden");
        }
        if (key.equals("enchanted_golden_apple")) {
            out.add("apple_golden");
        }
        if (key.startsWith("music_disc_")) {
            out.add("record_" + key.substring(11));
        }
        if (key.endsWith("_spawn_egg")) {
            out.add("spawn_egg");
        }
        return out.toArray(new String[0]);
    }

    private Bitmap armorIcon(int material, int slot) {
        if (material <= 0 || material >= MATERIALS.length ||
                slot < 0 || slot >= PIECES.length) {
            return null;
        }
        if (armorAttempted[material][slot]) return armorIcons[material][slot];
        armorAttempted[material][slot] = true;
        Bitmap bitmap = null;
        try {
            int resource = getResources().getIdentifier(
                    "armor_" + MATERIALS[material] + "_" + PIECES[slot],
                    "drawable", getContext().getPackageName());
            if (resource == 0 && material == 9) {
                resource = getResources().getIdentifier(
                        "armor_iron_" + PIECES[slot], "drawable",
                        getContext().getPackageName());
            }
            if (resource == 0 && material == 8) {
                resource = getResources().getIdentifier(
                        "armor_iron_" + PIECES[slot], "drawable",
                        getContext().getPackageName());
            }
            if (resource != 0) {
                bitmap = BitmapFactory.decodeResource(getResources(), resource);
                armorIcons[material][slot] = bitmap;
            }
        } catch (RuntimeException | OutOfMemoryError ignored) {
            bitmap = null;
        }
        return bitmap;
    }

    private float dp(float value) {
        return value * density;
    }
}
