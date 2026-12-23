package org.levimc.launcher.core.mods.inbuilt.overlay;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.util.AttributeSet;
import android.view.MotionEvent;
import android.view.View;

public class InventoryJoystickView extends View {
    public interface Listener {
        void onInput(float right, float forward);
    }

    private final Paint basePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint ringPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint knobPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private Listener listener;
    private float centerX;
    private float centerY;
    private float knobX;
    private float knobY;
    private int pointerId = -1;

    public InventoryJoystickView(Context context) {
        this(context, null);
    }

    public InventoryJoystickView(Context context, AttributeSet attrs) {
        super(context, attrs);
        setClickable(true);
        float density = context.getResources().getDisplayMetrics().density;
        basePaint.setColor(0x8820242E);
        basePaint.setStyle(Paint.Style.FILL);
        ringPaint.setColor(0xFF4E83FF);
        ringPaint.setStyle(Paint.Style.STROKE);
        ringPaint.setStrokeWidth(Math.max(1f, 2f * density));
        knobPaint.setColor(0xFFE8EAF1);
        knobPaint.setStyle(Paint.Style.FILL);
    }

    public void setListener(Listener listener) {
        this.listener = listener;
    }

    public void reset() {
        pointerId = -1;
        knobX = centerX;
        knobY = centerY;
        if (listener != null) listener.onInput(0f, 0f);
        invalidate();
    }

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        super.onSizeChanged(w, h, oldw, oldh);
        centerX = w / 2f;
        centerY = h / 2f;
        if (pointerId == -1) {
            knobX = centerX;
            knobY = centerY;
        }
    }

    @Override
    protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        float radius = Math.min(getWidth(), getHeight()) * 0.46f;
        if (radius <= 0f) return;
        canvas.drawCircle(centerX, centerY, radius, basePaint);
        canvas.drawCircle(centerX, centerY, radius, ringPaint);
        canvas.drawCircle(knobX, knobY, radius * 0.34f, knobPaint);
    }

    @Override
    public boolean onTouchEvent(MotionEvent event) {
        InbuiltOverlayManager manager = InbuiltOverlayManager.getInstance();
        if (manager != null && manager.isHudEditorMode()) {
            return false;
        }
        int action = event.getActionMasked();
        int actionIndex = event.getActionIndex();
        switch (action) {
            case MotionEvent.ACTION_DOWN:
                pointerId = event.getPointerId(actionIndex);
                update(event.getX(actionIndex), event.getY(actionIndex));
                return true;
            case MotionEvent.ACTION_MOVE:
                if (pointerId != -1) {
                    int index = event.findPointerIndex(pointerId);
                    if (index >= 0) update(event.getX(index), event.getY(index));
                }
                return true;
            case MotionEvent.ACTION_POINTER_UP:
                if (pointerId != -1 && event.getPointerId(actionIndex) == pointerId) {
                    reset();
                }
                return true;
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_CANCEL:
                reset();
                return true;
            default:
                return true;
        }
    }

    @Override
    protected void onVisibilityChanged(View changedView, int visibility) {
        super.onVisibilityChanged(changedView, visibility);
        if (visibility != VISIBLE) {
            if (pointerId != -1) {
                pointerId = -1;
                knobX = centerX;
                knobY = centerY;
                invalidate();
            }
            if (listener != null) listener.onInput(0f, 0f);
        }
    }

    @Override
    protected void onDetachedFromWindow() {
        pointerId = -1;
        super.onDetachedFromWindow();
    }

    private void update(float x, float y) {
        float maxTravel = Math.min(getWidth(), getHeight()) * 0.30f;
        if (maxTravel <= 0f) return;
        float dx = x - centerX;
        float dy = y - centerY;
        float distance = (float) Math.hypot(dx, dy);
        float factor = distance > maxTravel ? maxTravel / distance : 1f;
        float clampedX = dx * factor;
        float clampedY = dy * factor;
        knobX = centerX + clampedX;
        knobY = centerY + clampedY;
        float right = clampedX / maxTravel;
        float forward = -clampedY / maxTravel;
        if (Math.hypot(right, forward) < 0.06f) {
            right = 0f;
            forward = 0f;
        }
        if (listener != null) listener.onInput(right, forward);
        invalidate();
    }
}
