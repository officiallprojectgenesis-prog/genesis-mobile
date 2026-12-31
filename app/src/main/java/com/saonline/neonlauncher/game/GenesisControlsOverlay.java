package com.saonline.neonlauncher.game;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RectF;
import android.graphics.Shader;
import android.util.SparseIntArray;
import android.view.InputDevice;
import android.view.MotionEvent;
import android.view.View;

/**
 * Unified Project Genesis multi-touch controls overlay replacing native GTA SA Mobile buttons
 * both on foot and in vehicles. Styled in the Project Genesis emerald-green dark-glass theme
 * with custom vector icons (including Fist attack and Car enter/exit icons).
 */
public final class GenesisControlsOverlay extends View {
    public interface Listener {
        void onVehicleControls(int steering, int accelerate, int brake, boolean handBrake, boolean horn);
        void onExitVehicle(boolean pressed);
        void onEnterVehicle();
        void onWalk(int x, int y);
        void onOnFootActions(boolean sprint, boolean jump, boolean attack, boolean duck, boolean aim);
    }

    private static final int BTN_NONE = 0;
    private static final int BTN_STICK = 1;
    // In-vehicle
    private static final int BTN_STEER_LEFT = 10;
    private static final int BTN_STEER_RIGHT = 11;
    private static final int BTN_GAS = 12;
    private static final int BTN_BRAKE = 13;
    private static final int BTN_HANDBRAKE = 14;
    private static final int BTN_HORN = 15;
    private static final int BTN_EXIT = 16;
    // On-foot
    private static final int BTN_FIRE = 20;
    private static final int BTN_JUMP = 21;
    private static final int BTN_RUN = 22;
    private static final int BTN_DUCK = 23;
    private static final int BTN_AIM = 24;
    private static final int BTN_CAR = 25;

    // Project Genesis Emerald Theme
    private static final int EMERALD_FILL = 0xCC10B981;
    private static final int EMERALD_BRIGHT = 0xFF6EE7B7;
    private static final int EMERALD_BORDER_IDLE = 0x7334D399;
    private static final int EMERALD_GLOW = 0x3834D399;
    private static final int DARK_GLASS_TOP = 0xB80E1B18;
    private static final int DARK_GLASS_BOTTOM = 0xB808110F;
    private static final int SHADOW_COLOR = 0x55000000;

    private static final class Control {
        final int id;
        final boolean circle;
        final int accentFill;
        final int accentStroke;
        final RectF rect = new RectF();
        float cx, cy, radius;
        boolean pressed;

        Control(int id, boolean circle, int accentFill, int accentStroke) {
            this.id = id;
            this.circle = circle;
            this.accentFill = accentFill;
            this.accentStroke = accentStroke;
        }

        boolean hit(float x, float y, float slop) {
            if (circle) {
                float dx = x - cx;
                float dy = y - cy;
                float r = radius + slop;
                return (dx * dx + dy * dy) <= r * r;
            }
            return x >= rect.left - slop && x <= rect.right + slop
                    && y >= rect.top - slop && y <= rect.bottom + slop;
        }
    }

    private final Listener listener;
    private final float density;
    private final SparseIntArray pointerMap = new SparseIntArray();
    private final int[] screenOrigin = new int[2];

    private boolean activeVisible;
    private boolean inVehicle;
    private boolean nearVehicle;
    private int insetLeft, insetRight, insetBottom;

    // Analog thumbstick state (on-foot)
    private float stickCx, stickCy, stickRadius, knobRadius;
    private float stickKnobX, stickKnobY;
    private int stickPointerId = -1;
    private int lastWalkX, lastWalkY;

    // Cached last-sent states to avoid redundant JNI calls
    private int lastSteer, lastAccel, lastBrake;
    private boolean lastHb, lastHorn, lastExit;
    private boolean lastSprint, lastJump, lastAttack, lastDuck, lastAim;

    // Controls — all emerald green theme (red for brake/exit, amber for handbrake/crouch)
    private final Control cSteerLeft = new Control(BTN_STEER_LEFT, false, EMERALD_FILL, EMERALD_BRIGHT);
    private final Control cSteerRight = new Control(BTN_STEER_RIGHT, false, EMERALD_FILL, EMERALD_BRIGHT);
    private final Control cGas = new Control(BTN_GAS, false, EMERALD_FILL, EMERALD_BRIGHT);
    private final Control cBrake = new Control(BTN_BRAKE, false, 0xCCDC2626, 0xFFFCA5A5);
    private final Control cHandbrake = new Control(BTN_HANDBRAKE, true, 0xCCD97706, 0xFFFCD34D);
    private final Control cHorn = new Control(BTN_HORN, true, EMERALD_FILL, EMERALD_BRIGHT);
    private final Control cExit = new Control(BTN_EXIT, false, 0xCCDC2626, 0xFFFCA5A5);
    private final Control[] vehicleControls = {
            cGas, cBrake, cSteerLeft, cSteerRight, cHandbrake, cHorn, cExit
    };

    private final Control cFire = new Control(BTN_FIRE, true, EMERALD_FILL, EMERALD_BRIGHT);
    private final Control cJump = new Control(BTN_JUMP, true, EMERALD_FILL, EMERALD_BRIGHT);
    private final Control cRun = new Control(BTN_RUN, true, EMERALD_FILL, EMERALD_BRIGHT);
    private final Control cDuck = new Control(BTN_DUCK, true, 0xCCD97706, 0xFFFCD34D);
    private final Control cAim = new Control(BTN_AIM, true, EMERALD_FILL, EMERALD_BRIGHT);
    private final Control cCar = new Control(BTN_CAR, false, EMERALD_FILL, EMERALD_BRIGHT);
    private final Control[] footControls = {
            cFire, cJump, cRun, cDuck, cAim, cCar
    };

    // Paints (reused every frame)
    private final Paint fillPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint strokePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint iconPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint iconStroke = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Path path = new Path();
    private final RectF tmpRect = new RectF();

    public GenesisControlsOverlay(Context context, Listener listener) {
        super(context);
        this.listener = listener;
        this.density = context.getResources().getDisplayMetrics().density;
        setWillNotDraw(false);
        setClickable(false);
        setFocusable(false);

        strokePaint.setStyle(Paint.Style.STROKE);
        iconPaint.setStyle(Paint.Style.FILL);
        iconPaint.setColor(Color.WHITE);
        iconPaint.setTextAlign(Paint.Align.CENTER);
        iconPaint.setFakeBoldText(true);
        iconStroke.setStyle(Paint.Style.STROKE);
        iconStroke.setStrokeCap(Paint.Cap.ROUND);
        iconStroke.setStrokeJoin(Paint.Join.ROUND);
        iconStroke.setColor(Color.WHITE);
    }

    private float dp(float v) {
        return v * density;
    }

    public void setCutoutInsets(int left, int right, int bottom) {
        if (insetLeft == left && insetRight == right && insetBottom == bottom) return;
        insetLeft = left;
        insetRight = right;
        insetBottom = bottom;
        layoutControls(getWidth(), getHeight());
        invalidate();
    }

    public void updateState(boolean visible, boolean inVeh, boolean nearVeh) {
        boolean visChanged = (activeVisible != visible);
        boolean modeChanged = (inVehicle != inVeh);
        boolean nearChanged = (nearVehicle != nearVeh);
        if (!visChanged && !modeChanged && !nearChanged) return;

        activeVisible = visible;
        inVehicle = inVeh;
        nearVehicle = nearVeh;
        if (!visible || modeChanged) {
            resetAll();
        }
        setVisibility(visible ? VISIBLE : GONE);
        invalidate();
    }

    public void resetAll() {
        pointerMap.clear();
        stickPointerId = -1;
        stickKnobX = stickCx;
        stickKnobY = stickCy;
        for (Control c : vehicleControls) c.pressed = false;
        for (Control c : footControls) c.pressed = false;
        pushState(false);
        invalidate();
    }

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        super.onSizeChanged(w, h, oldw, oldh);
        layoutControls(w, h);
    }

    private void setCircleControl(Control c, float cx, float cy, float radius) {
        c.cx = cx;
        c.cy = cy;
        c.radius = radius;
        c.rect.set(cx - radius, cy - radius, cx + radius, cy + radius);
    }

    private void layoutControls(int w, int h) {
        if (w <= 0 || h <= 0) return;
        float leftEdge = insetLeft + dp(24);
        float rightEdge = w - insetRight - dp(24);
        float bottomEdge = h - insetBottom - dp(24);

        // --- In-vehicle layout ---
        float steerSize = dp(76);
        float steerGap = dp(14);
        cSteerLeft.rect.set(leftEdge, bottomEdge - steerSize, leftEdge + steerSize, bottomEdge);
        cSteerRight.rect.set(leftEdge + steerSize + steerGap, bottomEdge - steerSize,
                leftEdge + steerSize * 2 + steerGap, bottomEdge);

        float gasSize = dp(86);
        float brakeSize = dp(70);
        float pedalGap = dp(14);
        cGas.rect.set(rightEdge - gasSize, bottomEdge - gasSize, rightEdge, bottomEdge);
        cBrake.rect.set(cGas.rect.left - pedalGap - brakeSize, bottomEdge - brakeSize,
                cGas.rect.left - pedalGap, bottomEdge);

        float hbR = dp(28);
        float auxY = cGas.rect.top - dp(14) - hbR;
        setCircleControl(cHandbrake, cGas.rect.centerX(), auxY, hbR);
        float hornR = dp(25);
        setCircleControl(cHorn, cBrake.rect.centerX(), auxY + dp(3), hornR);
        float exitW = dp(62);
        float exitH = dp(46);
        float exitLeft = cBrake.rect.left - dp(14) - exitW;
        cExit.rect.set(exitLeft, auxY - exitH * 0.5f + dp(3), exitLeft + exitW, auxY + exitH * 0.5f + dp(3));

        // --- On-foot layout (GTA-style ergonomic right arc + left analog stick) ---
        stickRadius = dp(64);
        knobRadius = dp(26);
        stickCx = leftEdge + stickRadius + dp(8);
        stickCy = bottomEdge - stickRadius - dp(6);
        if (stickPointerId == -1) {
            stickKnobX = stickCx;
            stickKnobY = stickCy;
        }

        float fireR = dp(40);
        setCircleControl(cFire, rightEdge - fireR - dp(4), bottomEdge - fireR - dp(4), fireR);
        float runR = dp(29);
        setCircleControl(cRun, cFire.cx - dp(88), bottomEdge - runR - dp(8), runR);
        float jumpR = dp(29);
        setCircleControl(cJump, cFire.cx - dp(70), cFire.cy - dp(78), jumpR);
        float aimR = dp(26);
        setCircleControl(cAim, cFire.cx + dp(2), cFire.cy - dp(94), aimR);
        float duckR = dp(26);
        setCircleControl(cDuck, cRun.cx - dp(72), bottomEdge - duckR - dp(14), duckR);
        float carW = dp(76);
        float carH = dp(50);
        float carLeft = cDuck.cx - carW * 0.5f;
        float carTop = cJump.cy - carH * 0.5f - dp(4);
        cCar.rect.set(carLeft, carTop, carLeft + carW, carTop + carH);
    }

    public boolean handleTouchEvent(MotionEvent event) {
        if (!activeVisible || getVisibility() != VISIBLE
                || !event.isFromSource(InputDevice.SOURCE_TOUCHSCREEN)) {
            if (pointerMap.size() > 0 || stickPointerId != -1) resetAll();
            return false;
        }
        getLocationOnScreen(screenOrigin);
        final float offX = event.getRawX() - event.getX(0) - screenOrigin[0];
        final float offY = event.getRawY() - event.getY(0) - screenOrigin[1];
        final int action = event.getActionMasked();
        final int actionIdx = event.getActionIndex();
        final float slop = dp(10);
        boolean touched = false;

        if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN) {
            int pid = event.getPointerId(actionIdx);
            float x = event.getX(actionIdx) + offX;
            float y = event.getY(actionIdx) + offY;
            int hit = hitTest(x, y, slop);
            if (hit != BTN_NONE) {
                pointerMap.put(pid, hit);
                if (hit == BTN_STICK) {
                    stickPointerId = pid;
                    updateStick(x, y);
                } else if (hit == BTN_CAR) {
                    if (listener != null) listener.onEnterVehicle();
                }
                touched = true;
            }
        } else if (action == MotionEvent.ACTION_MOVE) {
            for (int i = 0; i < event.getPointerCount(); ++i) {
                int pid = event.getPointerId(i);
                int prev = pointerMap.get(pid, BTN_NONE);
                if (prev == BTN_NONE) continue;
                float x = event.getX(i) + offX;
                float y = event.getY(i) + offY;
                if (prev == BTN_STICK) {
                    updateStick(x, y);
                } else {
                    int nowBtn = hitTestButtonsOnly(x, y, slop);
                    if (nowBtn != prev && nowBtn != BTN_CAR) {
                        if (nowBtn != BTN_NONE) pointerMap.put(pid, nowBtn);
                        else pointerMap.delete(pid);
                    }
                }
                touched = true;
            }
        } else if (action == MotionEvent.ACTION_POINTER_UP) {
            int pid = event.getPointerId(actionIdx);
            if (pointerMap.indexOfKey(pid) >= 0) {
                int prev = pointerMap.get(pid, BTN_NONE);
                pointerMap.delete(pid);
                if (prev == BTN_STICK || pid == stickPointerId) {
                    stickPointerId = -1;
                    stickKnobX = stickCx;
                    stickKnobY = stickCy;
                }
                touched = true;
            }
        } else if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
            if (pointerMap.size() > 0 || stickPointerId != -1) {
                pointerMap.clear();
                stickPointerId = -1;
                stickKnobX = stickCx;
                stickKnobY = stickCy;
                touched = true;
            }
        }

        if (touched) {
            syncPressedFlags();
            pushState(false);
            invalidate();
            if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
                return pointerMap.size() == 0 && event.getPointerCount() == 1;
            }
            return pointerMap.size() == event.getPointerCount();
        }
        return false;
    }

    private int hitTest(float x, float y, float slop) {
        if (!inVehicle && stickPointerId == -1) {
            float dx = x - stickCx;
            float dy = y - stickCy;
            float r = stickRadius + dp(20);
            if (dx * dx + dy * dy <= r * r) return BTN_STICK;
        }
        return hitTestButtonsOnly(x, y, slop);
    }

    private int hitTestButtonsOnly(float x, float y, float slop) {
        if (inVehicle) {
            for (Control c : vehicleControls) {
                if (c.hit(x, y, slop)) return c.id;
            }
        } else {
            for (Control c : footControls) {
                if (c.id == BTN_CAR && !nearVehicle) continue;
                if (c.hit(x, y, slop)) return c.id;
            }
        }
        return BTN_NONE;
    }

    private void updateStick(float x, float y) {
        float dx = x - stickCx;
        float dy = y - stickCy;
        float dist = (float) Math.hypot(dx, dy);
        float maxMove = stickRadius - knobRadius * 0.45f;
        if (dist > maxMove && dist > 0.001f) {
            dx = dx / dist * maxMove;
            dy = dy / dist * maxMove;
        }
        stickKnobX = stickCx + dx;
        stickKnobY = stickCy + dy;
    }

    private void syncPressedFlags() {
        for (Control c : vehicleControls) c.pressed = false;
        for (Control c : footControls) c.pressed = false;
        Control[] active = inVehicle ? vehicleControls : footControls;
        for (int i = 0; i < pointerMap.size(); ++i) {
            int id = pointerMap.valueAt(i);
            for (Control c : active) {
                if (c.id == id) {
                    c.pressed = true;
                    break;
                }
            }
        }
    }

    private void pushState(boolean force) {
        if (listener == null) return;
        int steer = inVehicle ? ((cSteerRight.pressed ? 128 : 0) - (cSteerLeft.pressed ? 128 : 0)) : 0;
        int accel = (inVehicle && cGas.pressed) ? 255 : 0;
        int brake = (inVehicle && cBrake.pressed) ? 255 : 0;
        boolean hb = inVehicle && cHandbrake.pressed;
        boolean horn = inVehicle && cHorn.pressed;
        boolean exit = inVehicle && cExit.pressed;
        if (force || steer != lastSteer || accel != lastAccel || brake != lastBrake
                || hb != lastHb || horn != lastHorn) {
            lastSteer = steer;
            lastAccel = accel;
            lastBrake = brake;
            lastHb = hb;
            lastHorn = horn;
            listener.onVehicleControls(steer, accel, brake, hb, horn);
        }
        if (force || exit != lastExit) {
            lastExit = exit;
            listener.onExitVehicle(exit);
        }

        int wx = 0, wy = 0;
        if (!inVehicle && stickPointerId != -1) {
            float maxMove = Math.max(1f, stickRadius - knobRadius * 0.45f);
            wx = Math.round(Math.max(-1f, Math.min(1f, (stickKnobX - stickCx) / maxMove)) * 128f);
            wy = Math.round(Math.max(-1f, Math.min(1f, (stickKnobY - stickCy) / maxMove)) * 128f);
            if (Math.abs(wx) < 10) wx = 0;
            if (Math.abs(wy) < 10) wy = 0;
        }
        if (force || wx != lastWalkX || wy != lastWalkY) {
            lastWalkX = wx;
            lastWalkY = wy;
            listener.onWalk(wx, wy);
        }
        boolean sprint = !inVehicle && cRun.pressed;
        boolean jump = !inVehicle && cJump.pressed;
        boolean attack = !inVehicle && cFire.pressed;
        boolean duck = !inVehicle && cDuck.pressed;
        boolean aim = !inVehicle && cAim.pressed;
        if (force || sprint != lastSprint || jump != lastJump || attack != lastAttack
                || duck != lastDuck || aim != lastAim) {
            lastSprint = sprint;
            lastJump = jump;
            lastAttack = attack;
            lastDuck = duck;
            lastAim = aim;
            listener.onOnFootActions(sprint, jump, attack, duck, aim);
        }
    }

    @Override
    protected void onDraw(Canvas canvas) {
        if (!activeVisible) return;
        if (inVehicle) {
            for (Control c : vehicleControls) drawControl(canvas, c);
        } else {
            drawThumbstick(canvas);
            for (Control c : footControls) {
                if (c.id == BTN_CAR && !nearVehicle) continue;
                drawControl(canvas, c);
            }
        }
    }

    private void drawThumbstick(Canvas canvas) {
        boolean held = stickPointerId != -1;
        // Soft drop shadow
        fillPaint.setShader(null);
        fillPaint.setColor(0x40000000);
        canvas.drawCircle(stickCx, stickCy + dp(2), stickRadius + dp(1), fillPaint);

        // Outer dark-emerald frosted ring
        fillPaint.setShader(new LinearGradient(
                stickCx, stickCy - stickRadius, stickCx, stickCy + stickRadius,
                held ? 0x7A0E2E26 : 0x5A0E1B18, held ? 0x7A081D18 : 0x5A070F0D,
                Shader.TileMode.CLAMP));
        canvas.drawCircle(stickCx, stickCy, stickRadius, fillPaint);
        fillPaint.setShader(null);

        strokePaint.setStrokeWidth(dp(held ? 2.4f : 1.8f));
        strokePaint.setColor(held ? EMERALD_BRIGHT : EMERALD_BORDER_IDLE);
        canvas.drawCircle(stickCx, stickCy, stickRadius, strokePaint);

        // Subtle emerald directional ticks
        iconStroke.setStrokeWidth(dp(2));
        iconStroke.setColor(held ? 0xCC6EE7B7 : 0x5934D399);
        float tIn = stickRadius - dp(12);
        float tOut = stickRadius - dp(6);
        canvas.drawLine(stickCx, stickCy - tOut, stickCx, stickCy - tIn, iconStroke);
        canvas.drawLine(stickCx, stickCy + tIn, stickCx, stickCy + tOut, iconStroke);
        canvas.drawLine(stickCx - tOut, stickCy, stickCx - tIn, stickCy, iconStroke);
        canvas.drawLine(stickCx + tIn, stickCy, stickCx + tOut, stickCy, iconStroke);

        // Inner movable knob with emerald glow halo
        if (held) {
            fillPaint.setColor(EMERALD_GLOW);
            canvas.drawCircle(stickKnobX, stickKnobY, knobRadius + dp(7), fillPaint);
        }
        fillPaint.setShader(new LinearGradient(
                stickKnobX, stickKnobY - knobRadius, stickKnobX, stickKnobY + knobRadius,
                held ? 0xEE10B981 : 0xC8142B24, held ? 0xEE047857 : 0xC80B1915,
                Shader.TileMode.CLAMP));
        canvas.drawCircle(stickKnobX, stickKnobY, knobRadius, fillPaint);
        fillPaint.setShader(null);

        strokePaint.setStrokeWidth(dp(2.2f));
        strokePaint.setColor(held ? 0xFFA7F3D0 : 0x9934D399);
        canvas.drawCircle(stickKnobX, stickKnobY, knobRadius, strokePaint);
        iconStroke.setColor(Color.WHITE);
    }

    private void drawControl(Canvas canvas, Control c) {
        canvas.save();
        float cx = c.rect.centerX();
        float cy = c.rect.centerY();
        if (c.pressed) {
            canvas.scale(0.92f, 0.92f, cx, cy);
        }

        // Soft drop shadow
        fillPaint.setShader(null);
        fillPaint.setColor(SHADOW_COLOR);
        float rad = dp(18);
        if (c.circle) {
            canvas.drawCircle(cx, cy + dp(2.5f), c.radius + dp(0.5f), fillPaint);
        } else {
            tmpRect.set(c.rect);
            tmpRect.offset(0, dp(2.5f));
            canvas.drawRoundRect(tmpRect, rad, rad, fillPaint);
        }

        // Outer glow halo when pressed
        if (c.pressed) {
            fillPaint.setColor((c.accentStroke & 0x00FFFFFF) | 0x3A000000);
            if (c.circle) {
                canvas.drawCircle(cx, cy, c.radius + dp(5), fillPaint);
            } else {
                tmpRect.set(c.rect);
                tmpRect.inset(-dp(4), -dp(4));
                canvas.drawRoundRect(tmpRect, dp(22), dp(22), fillPaint);
            }
        }

        // Layered glass gradient body
        int topCol = c.pressed ? c.accentFill : DARK_GLASS_TOP;
        int botCol = c.pressed ? ((c.accentFill & 0xFF000000) | darken(c.accentFill, 0.72f)) : DARK_GLASS_BOTTOM;
        fillPaint.setShader(new LinearGradient(cx, c.rect.top, cx, c.rect.bottom,
                topCol, botCol, Shader.TileMode.CLAMP));

        strokePaint.setStrokeWidth(dp(c.pressed ? 2.4f : 1.7f));
        strokePaint.setColor(c.pressed ? c.accentStroke : (c.id == BTN_CAR ? 0xCC34D399 : EMERALD_BORDER_IDLE));

        if (c.circle) {
            canvas.drawCircle(cx, cy, c.radius, fillPaint);
            fillPaint.setShader(null);
            canvas.drawCircle(cx, cy, c.radius, strokePaint);
        } else {
            canvas.drawRoundRect(c.rect, rad, rad, fillPaint);
            fillPaint.setShader(null);
            canvas.drawRoundRect(c.rect, rad, rad, strokePaint);
        }

        drawIcon(canvas, c.id, cx, cy, Math.min(c.rect.width(), c.rect.height()), c.pressed);
        canvas.restore();
    }

    private static int darken(int color, float factor) {
        int r = Math.round(Color.red(color) * factor);
        int g = Math.round(Color.green(color) * factor);
        int b = Math.round(Color.blue(color) * factor);
        return (r << 16) | (g << 8) | b;
    }

    private void drawIcon(Canvas canvas, int id, float cx, float cy, float size, boolean pressed) {
        int col = pressed ? 0xFFFFFFFF : 0xEBECFDF5;
        iconPaint.setColor(col);
        iconStroke.setColor(col);
        float s = size * 0.24f;
        switch (id) {
            case BTN_STEER_LEFT:
                drawTriangle(canvas, cx - s * 0.15f, cy, s * 1.05f, -1, 0);
                break;
            case BTN_STEER_RIGHT:
                drawTriangle(canvas, cx + s * 0.15f, cy, s * 1.05f, 1, 0);
                break;
            case BTN_GAS:
                iconStroke.setStrokeWidth(dp(3.4f));
                drawChevronUp(canvas, cx, cy - s * 0.35f, s * 0.9f);
                drawChevronUp(canvas, cx, cy + s * 0.35f, s * 0.9f);
                break;
            case BTN_BRAKE:
                iconStroke.setStrokeWidth(dp(3.2f));
                drawChevronDown(canvas, cx, cy - s * 0.22f, s * 0.85f);
                canvas.drawLine(cx - s * 0.8f, cy + s * 0.55f, cx + s * 0.8f, cy + s * 0.55f, iconStroke);
                break;
            case BTN_HANDBRAKE:
                iconPaint.setTextSize(dp(20));
                canvas.drawText("P", cx, cy + dp(7), iconPaint);
                break;
            case BTN_HORN:
                path.reset();
                path.moveTo(cx - s * 0.8f, cy - s * 0.3f);
                path.lineTo(cx - s * 0.3f, cy - s * 0.3f);
                path.lineTo(cx + s * 0.25f, cy - s * 0.85f);
                path.lineTo(cx + s * 0.25f, cy + s * 0.85f);
                path.lineTo(cx - s * 0.3f, cy + s * 0.3f);
                path.lineTo(cx - s * 0.8f, cy + s * 0.3f);
                path.close();
                canvas.drawPath(path, iconPaint);
                iconStroke.setStrokeWidth(dp(2.1f));
                tmpRect.set(cx + s * 0.1f, cy - s * 0.45f, cx + s * 0.72f, cy + s * 0.45f);
                canvas.drawArc(tmpRect, -50, 100, false, iconStroke);
                break;
            case BTN_EXIT:
                iconPaint.setTextSize(dp(12.5f));
                canvas.drawText("EXIT", cx, cy + dp(4.5f), iconPaint);
                break;
            case BTN_FIRE:
                // Clean clenched fist icon (replaces crosshair!)
                drawFistIcon(canvas, cx, cy, s);
                break;
            case BTN_JUMP:
                iconStroke.setStrokeWidth(dp(3.0f));
                drawChevronUp(canvas, cx, cy - s * 0.1f, s * 0.85f);
                canvas.drawLine(cx, cy - s * 0.4f, cx, cy + s * 0.75f, iconStroke);
                break;
            case BTN_RUN:
                iconStroke.setStrokeWidth(dp(3.0f));
                drawChevronRight(canvas, cx - s * 0.35f, cy, s * 0.7f);
                drawChevronRight(canvas, cx + s * 0.32f, cy, s * 0.7f);
                break;
            case BTN_DUCK:
                iconStroke.setStrokeWidth(dp(3.0f));
                drawChevronDown(canvas, cx, cy + s * 0.1f, s * 0.85f);
                canvas.drawLine(cx - s * 0.65f, cy + s * 0.6f, cx + s * 0.65f, cy + s * 0.6f, iconStroke);
                break;
            case BTN_AIM:
                iconStroke.setStrokeWidth(dp(2.3f));
                canvas.drawCircle(cx, cy, s * 0.7f, iconStroke);
                canvas.drawCircle(cx, cy, s * 0.2f, iconPaint);
                break;
            case BTN_CAR:
                drawCarIcon(canvas, cx, cy, s * 1.1f);
                break;
            default:
                break;
        }
    }

    private void drawFistIcon(Canvas canvas, float cx, float cy, float s) {
        // Palm + wrist base
        tmpRect.set(cx - s * 0.85f, cy - s * 0.18f, cx + s * 0.78f, cy + s * 0.62f);
        canvas.drawRoundRect(tmpRect, s * 0.28f, s * 0.28f, iconPaint);
        tmpRect.set(cx - s * 0.55f, cy + s * 0.45f, cx + s * 0.52f, cy + s * 1.0f);
        canvas.drawRoundRect(tmpRect, s * 0.22f, s * 0.22f, iconPaint);

        // 4 curled knuckles across top
        float kw = s * 0.36f;
        float startX = cx - s * 0.82f;
        float[] kh = {0.48f, 0.64f, 0.60f, 0.46f};
        for (int i = 0; i < 4; ++i) {
            float l = startX + i * (kw + s * 0.06f);
            tmpRect.set(l, cy - s * (0.18f + kh[i]), l + kw, cy + s * 0.12f);
            canvas.drawRoundRect(tmpRect, kw * 0.45f, kw * 0.45f, iconPaint);
        }

        // Thumb tucked diagonally across the front
        iconStroke.setStrokeWidth(dp(1.8f));
        iconStroke.setColor(0x8808110F);
        canvas.drawLine(cx - s * 0.32f, cy + s * 0.14f, cx + s * 0.42f, cy + s * 0.14f, iconStroke);
        iconStroke.setColor(Color.WHITE);
    }

    private void drawCarIcon(Canvas canvas, float cx, float cy, float s) {
        // Sleek minimal car silhouette
        path.reset();
        path.moveTo(cx - s * 1.05f, cy + s * 0.1f);
        path.lineTo(cx - s * 0.72f, cy - s * 0.15f);
        path.lineTo(cx - s * 0.4f, cy - s * 0.65f);
        path.lineTo(cx + s * 0.4f, cy - s * 0.65f);
        path.lineTo(cx + s * 0.72f, cy - s * 0.15f);
        path.lineTo(cx + s * 1.05f, cy + s * 0.1f);
        path.lineTo(cx + s * 1.05f, cy + s * 0.48f);
        path.lineTo(cx - s * 1.05f, cy + s * 0.48f);
        path.close();
        canvas.drawPath(path, iconPaint);
        // Wheels
        canvas.drawCircle(cx - s * 0.6f, cy + s * 0.56f, s * 0.24f, iconPaint);
        canvas.drawCircle(cx + s * 0.6f, cy + s * 0.56f, s * 0.24f, iconPaint);
    }

    private void drawTriangle(Canvas c, float cx, float cy, float r, float dx, float dy) {
        path.reset();
        path.moveTo(cx + dx * r, cy + dy * r);
        path.lineTo(cx - dx * r * 0.65f - dy * r * 0.85f, cy - dy * r * 0.65f + dx * r * 0.85f);
        path.lineTo(cx - dx * r * 0.65f + dy * r * 0.85f, cy - dy * r * 0.65f - dx * r * 0.85f);
        path.close();
        c.drawPath(path, iconPaint);
    }

    private void drawChevronUp(Canvas c, float cx, float cy, float r) {
        path.reset();
        path.moveTo(cx - r, cy + r * 0.45f);
        path.lineTo(cx, cy - r * 0.45f);
        path.lineTo(cx + r, cy + r * 0.45f);
        c.drawPath(path, iconStroke);
    }

    private void drawChevronDown(Canvas c, float cx, float cy, float r) {
        path.reset();
        path.moveTo(cx - r, cy - r * 0.45f);
        path.lineTo(cx, cy + r * 0.45f);
        path.lineTo(cx + r, cy - r * 0.45f);
        c.drawPath(path, iconStroke);
    }

    private void drawChevronRight(Canvas c, float cx, float cy, float r) {
        path.reset();
        path.moveTo(cx - r * 0.45f, cy - r * 0.85f);
        path.lineTo(cx + r * 0.45f, cy);
        path.lineTo(cx - r * 0.45f, cy + r * 0.85f);
        c.drawPath(path, iconStroke);
    }
}
