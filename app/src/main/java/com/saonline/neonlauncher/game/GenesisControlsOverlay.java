package com.saonline.neonlauncher.game;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RadialGradient;
import android.graphics.RectF;
import android.graphics.Shader;
import android.util.SparseIntArray;
import android.view.InputDevice;
import android.view.MotionEvent;
import android.view.View;

/**
 * Unified Project Genesis multi-touch controls overlay replacing native GTA SA Mobile buttons
 * both on foot and in vehicles. Styled in the Project Genesis emerald-green obsidian-glass theme
 * with ergonomic arc geometry, context-aware weapon aim/fire icons, and simultaneous camera swipe.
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

    // Project Genesis Emerald Obsidian-Glass Palette (zero blue/violet)
    private static final int EMERALD_FILL = 0xDC10B981;
    private static final int EMERALD_BRIGHT = 0xFF6EE7B7;
    private static final int EMERALD_BORDER_IDLE = 0x9634D399;
    private static final int EMERALD_GLOW = 0x4234D399;
    private static final int CAR_IDLE_TOP = 0xDA0E2B22;
    private static final int CAR_IDLE_BOTTOM = 0xE6071712;
    private static final int CRIMSON_FILL = 0xDCDC2626;
    private static final int CRIMSON_BRIGHT = 0xFFFCA5A5;
    private static final int CRIMSON_BORDER_IDLE = 0x94F87171;
    private static final int AMBER_FILL = 0xDCD97706;
    private static final int AMBER_BRIGHT = 0xFFFCD34D;
    private static final int AMBER_BORDER_IDLE = 0x90FBBF24;
    private static final int DARK_GLASS_TOP = 0xCC0C1915;
    private static final int DARK_GLASS_BOTTOM = 0xDC050B09;
    private static final int SHADOW_COLOR = 0x62000000;

    private static final class Control {
        final int id;
        final boolean circle;
        final int accentFill;
        final int accentStroke;
        final int idleStroke;
        final RectF rect = new RectF();
        float cx, cy, radius;
        boolean pressed;

        Control(int id, boolean circle, int accentFill, int accentStroke, int idleStroke) {
            this.id = id;
            this.circle = circle;
            this.accentFill = accentFill;
            this.accentStroke = accentStroke;
            this.idleStroke = idleStroke;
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
    private boolean hasAimWeapon;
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

    // Vehicle controls
    private final Control cSteerLeft = new Control(BTN_STEER_LEFT, false, EMERALD_FILL, EMERALD_BRIGHT, EMERALD_BORDER_IDLE);
    private final Control cSteerRight = new Control(BTN_STEER_RIGHT, false, EMERALD_FILL, EMERALD_BRIGHT, EMERALD_BORDER_IDLE);
    private final Control cGas = new Control(BTN_GAS, false, EMERALD_FILL, EMERALD_BRIGHT, EMERALD_BORDER_IDLE);
    private final Control cBrake = new Control(BTN_BRAKE, false, CRIMSON_FILL, CRIMSON_BRIGHT, CRIMSON_BORDER_IDLE);
    private final Control cHandbrake = new Control(BTN_HANDBRAKE, true, AMBER_FILL, AMBER_BRIGHT, AMBER_BORDER_IDLE);
    private final Control cHorn = new Control(BTN_HORN, true, EMERALD_FILL, EMERALD_BRIGHT, EMERALD_BORDER_IDLE);
    private final Control cExit = new Control(BTN_EXIT, false, CRIMSON_FILL, CRIMSON_BRIGHT, CRIMSON_BORDER_IDLE);
    private final Control[] vehicleControls = {
            cGas, cBrake, cSteerLeft, cSteerRight, cHandbrake, cHorn, cExit
    };

    // On-foot controls
    private final Control cFire = new Control(BTN_FIRE, true, EMERALD_FILL, EMERALD_BRIGHT, 0xBB34D399);
    private final Control cJump = new Control(BTN_JUMP, true, EMERALD_FILL, EMERALD_BRIGHT, EMERALD_BORDER_IDLE);
    private final Control cRun = new Control(BTN_RUN, true, EMERALD_FILL, EMERALD_BRIGHT, EMERALD_BORDER_IDLE);
    private final Control cDuck = new Control(BTN_DUCK, true, AMBER_FILL, AMBER_BRIGHT, AMBER_BORDER_IDLE);
    private final Control cAim = new Control(BTN_AIM, true, EMERALD_FILL, EMERALD_BRIGHT, EMERALD_BORDER_IDLE);
    private final Control cCar = new Control(BTN_CAR, false, EMERALD_FILL, EMERALD_BRIGHT, 0xEE34D399);
    private final Control[] footControls = {
            cFire, cJump, cRun, cDuck, cAim, cCar
    };

    // Reusable drawing objects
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
        updateState(visible, inVeh, nearVeh, false);
    }

    public void updateState(boolean visible, boolean inVeh, boolean nearVeh, boolean canAim) {
        boolean visChanged = (activeVisible != visible);
        boolean modeChanged = (inVehicle != inVeh);
        boolean nearChanged = (nearVehicle != nearVeh);
        boolean aimChanged = (hasAimWeapon != canAim);
        if (!visChanged && !modeChanged && !nearChanged && !aimChanged) return;

        activeVisible = visible;
        inVehicle = inVeh;
        nearVehicle = nearVeh;
        hasAimWeapon = canAim;
        if (!visible || modeChanged) {
            resetAll();
        } else if (aimChanged && !canAim && cAim.pressed) {
            for (int i = pointerMap.size() - 1; i >= 0; --i) {
                if (pointerMap.valueAt(i) == BTN_AIM) pointerMap.put(pointerMap.keyAt(i), -1);
            }
            syncPressedFlags();
            pushState(false);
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
        float bottomEdge = h - insetBottom - dp(20);

        // --- In-vehicle cockpit layout (compact lower cluster well below top-right money HUD) ---
        float steerW = dp(74);
        float steerH = dp(62);
        float steerGap = dp(14);
        float steerBottom = bottomEdge - dp(2);
        cSteerLeft.rect.set(leftEdge, steerBottom - steerH, leftEdge + steerW, steerBottom);
        cSteerRight.rect.set(leftEdge + steerW + steerGap, steerBottom - steerH,
                leftEdge + steerW * 2 + steerGap, steerBottom);

        float gasW = dp(58);
        float gasH = dp(82);
        float brakeW = dp(54);
        float brakeH = dp(62);
        float pedalGap = dp(12);
        cGas.rect.set(rightEdge - gasW, bottomEdge - gasH, rightEdge, bottomEdge);
        cBrake.rect.set(cGas.rect.left - pedalGap - brakeW, bottomEdge - brakeH,
                cGas.rect.left - pedalGap, bottomEdge);

        // Keep Handbrake, Horn, and Exit in the lower band (top >= bottomEdge - 120dp) so they never overlap the HUD money row
        float hbR = dp(22);
        float hbCy = cBrake.rect.top - dp(12) - hbR;
        setCircleControl(cHandbrake, cBrake.rect.centerX(), hbCy, hbR);

        float hornR = dp(21);
        float hornCx = cBrake.rect.left - dp(14) - hornR;
        float hornCy = bottomEdge - hornR - dp(6);
        setCircleControl(cHorn, hornCx, hornCy, hornR);

        float exitW = dp(50);
        float exitH = dp(40);
        float exitRight = Math.min(cHandbrake.rect.left - dp(14), hornCx + hornR);
        cExit.rect.set(exitRight - exitW, hbCy - exitH * 0.5f, exitRight, hbCy + exitH * 0.5f);

        // --- On-foot ergonomic thumb-arc layout (wide unobstructed camera zone, zero button overlap) ---
        stickRadius = dp(54);
        knobRadius = dp(22);
        stickCx = leftEdge + stickRadius + dp(8);
        stickCy = bottomEdge - stickRadius - dp(6);
        if (stickPointerId == -1) {
            stickKnobX = stickCx;
            stickKnobY = stickCy;
        }

        // Primary Fire / Punch anchor at lower-right
        float fireR = dp(36);
        float fireCx = rightEdge - fireR - dp(4);
        float fireCy = bottomEdge - fireR - dp(4);
        setCircleControl(cFire, fireCx, fireCy, fireR);

        // Smooth thumb arc around primary action
        float runR = dp(25);
        setCircleControl(cRun, fireCx - dp(84), bottomEdge - runR - dp(6), runR);

        float jumpR = dp(25);
        setCircleControl(cJump, fireCx - dp(58), fireCy - dp(64), jumpR);

        float aimR = dp(23);
        setCircleControl(cAim, fireCx - dp(2), fireCy - dp(84), aimR);

        float duckR = dp(22);
        setCircleControl(cDuck, cRun.cx - dp(62), bottomEdge - duckR - dp(6), duckR);

        // Prominent vehicle-entry pill placed cleanly left of Jump and above Duck/Run (18dp+ gap)
        float carW = dp(64);
        float carH = dp(44);
        float carRight = cJump.rect.left - dp(18);
        float carBottom = Math.min(cRun.rect.top, cDuck.rect.top) - dp(14);
        cCar.rect.set(carRight - carW, carBottom - carH, carRight, carBottom);
    }

    /**
     * Processes overlay multi-touch while letting any non-button finger pass cleanly through
     * to NvEventQueueActivity.dispatchGameTouch for simultaneous camera rotation.
     */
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
        final float slop = dp(8);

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
                syncPressedFlags();
                pushState(false);
                invalidate();
                return true;
            }
            return false;
        }

        if (action == MotionEvent.ACTION_MOVE) {
            int ownedInEvent = 0;
            for (int i = 0; i < event.getPointerCount(); ++i) {
                int pid = event.getPointerId(i);
                int prev = pointerMap.get(pid, BTN_NONE);
                if (prev == BTN_NONE) continue;
                ownedInEvent++;
                float x = event.getX(i) + offX;
                float y = event.getY(i) + offY;
                if (prev == BTN_STICK) {
                    updateStick(x, y);
                } else if (inVehicle && (prev == BTN_STEER_LEFT || prev == BTN_STEER_RIGHT)) {
                    // Seamless thumb-slide across Left <-> Right steering pills
                    float midX = (cSteerLeft.rect.right + cSteerRight.rect.left) * 0.5f;
                    if (x >= cSteerLeft.rect.left - dp(24) && x <= cSteerRight.rect.right + dp(24)
                            && y >= cSteerLeft.rect.top - dp(32) && y <= cSteerLeft.rect.bottom + dp(24)) {
                        pointerMap.put(pid, x < midX ? BTN_STEER_LEFT : BTN_STEER_RIGHT);
                    } else {
                        pointerMap.put(pid, -1);
                    }
                } else if (prev != BTN_CAR) {
                    int nowBtn = hitTestButtonsOnly(x, y, slop);
                    if (nowBtn != prev && nowBtn != BTN_CAR) {
                        pointerMap.put(pid, nowBtn != BTN_NONE ? nowBtn : -1);
                    }
                }
            }
            if (ownedInEvent > 0) {
                syncPressedFlags();
                pushState(false);
                invalidate();
                // If another finger is swiping the camera, return false so GTA receives its move!
                return ownedInEvent == event.getPointerCount();
            }
            return false;
        }

        if (action == MotionEvent.ACTION_POINTER_UP) {
            int pid = event.getPointerId(actionIdx);
            if (pointerMap.indexOfKey(pid) >= 0) {
                int prev = pointerMap.get(pid, BTN_NONE);
                pointerMap.delete(pid);
                if (prev == BTN_STICK || pid == stickPointerId) {
                    stickPointerId = -1;
                    stickKnobX = stickCx;
                    stickKnobY = stickCy;
                }
                syncPressedFlags();
                pushState(false);
                invalidate();
                return true;
            }
            return false;
        }

        if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
            int pid = event.getPointerCount() > 0 ? event.getPointerId(0) : -1;
            boolean wasOwned = (action == MotionEvent.ACTION_UP) && (pointerMap.indexOfKey(pid) >= 0);
            if (pointerMap.size() > 0 || stickPointerId != -1) {
                pointerMap.clear();
                stickPointerId = -1;
                stickKnobX = stickCx;
                stickKnobY = stickCy;
                syncPressedFlags();
                pushState(false);
                invalidate();
            }
            return wasOwned;
        }

        return false;
    }

    private int hitTest(float x, float y, float slop) {
        if (!inVehicle && stickPointerId == -1) {
            float dx = x - stickCx;
            float dy = y - stickCy;
            float r = stickRadius + dp(14);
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
                if (c.id == BTN_AIM && !hasAimWeapon) continue;
                if (c.hit(x, y, slop)) return c.id;
            }
        }
        return BTN_NONE;
    }

    private void updateStick(float x, float y) {
        float dx = x - stickCx;
        float dy = y - stickCy;
        float dist = (float) Math.hypot(dx, dy);
        float maxMove = stickRadius - knobRadius * 0.42f;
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
            if (id <= 0) continue;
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
            float maxMove = Math.max(1f, stickRadius - knobRadius * 0.42f);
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
        boolean aim = !inVehicle && hasAimWeapon && cAim.pressed;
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
                if (c.id == BTN_AIM && !hasAimWeapon) continue;
                drawControl(canvas, c);
            }
        }
    }

    private void drawThumbstick(Canvas canvas) {
        boolean held = stickPointerId != -1;
        // Soft drop shadow
        fillPaint.setShader(null);
        fillPaint.setColor(0x4A000000);
        canvas.drawCircle(stickCx, stickCy + dp(2.5f), stickRadius + dp(0.5f), fillPaint);

        // Outer dark-emerald frosted glass base
        fillPaint.setShader(new RadialGradient(
                stickCx, stickCy, Math.max(1f, stickRadius),
                held ? 0x600A241C : 0x4E091511,
                held ? 0x9E0A221B : 0x84050B09,
                Shader.TileMode.CLAMP));
        canvas.drawCircle(stickCx, stickCy, stickRadius, fillPaint);
        fillPaint.setShader(null);

        // Outer emerald rim + inner concentric precision guide ring
        strokePaint.setStrokeWidth(dp(held ? 2.1f : 1.5f));
        strokePaint.setColor(held ? EMERALD_BRIGHT : EMERALD_BORDER_IDLE);
        canvas.drawCircle(stickCx, stickCy, stickRadius, strokePaint);

        strokePaint.setStrokeWidth(dp(1.0f));
        strokePaint.setColor(held ? 0x366EE7B7 : 0x1E6EE7B7);
        canvas.drawCircle(stickCx, stickCy, stickRadius * 0.58f, strokePaint);

        // 4 subtle cardinal directional chevrons
        iconStroke.setStrokeWidth(dp(1.7f));
        iconStroke.setColor(held ? 0xCC6EE7B7 : 0x5834D399);
        float cOff = stickRadius - dp(9.5f);
        float cSpan = dp(3.8f);
        drawChevronUp(canvas, stickCx, stickCy - cOff, cSpan);
        drawChevronDown(canvas, stickCx, stickCy + cOff, cSpan);
        drawChevronLeft(canvas, stickCx - cOff, stickCy, cSpan);
        drawChevronRight(canvas, stickCx + cOff, stickCy, cSpan);

        // Live tether line + soft emerald halo when deflected
        if (held) {
            iconStroke.setStrokeWidth(dp(2.0f));
            iconStroke.setColor(0x5A34D399);
            canvas.drawLine(stickCx, stickCy, stickKnobX, stickKnobY, iconStroke);

            fillPaint.setColor(EMERALD_GLOW);
            canvas.drawCircle(stickKnobX, stickKnobY, knobRadius + dp(5.5f), fillPaint);
        }

        // Movable sculpted puck
        fillPaint.setShader(new LinearGradient(
                stickKnobX, stickKnobY - knobRadius, stickKnobX, stickKnobY + knobRadius,
                held ? 0xF210B981 : 0xDC15332A, held ? 0xF2047857 : 0xDC0A1814,
                Shader.TileMode.CLAMP));
        canvas.drawCircle(stickKnobX, stickKnobY, knobRadius, fillPaint);
        fillPaint.setShader(null);

        strokePaint.setStrokeWidth(dp(1.8f));
        strokePaint.setColor(held ? 0xFFA7F3D0 : 0xB434D399);
        canvas.drawCircle(stickKnobX, stickKnobY, knobRadius, strokePaint);

        // Inner grip ring on puck
        strokePaint.setStrokeWidth(dp(1.2f));
        strokePaint.setColor(held ? 0x88FFFFFF : 0x556EE7B7);
        canvas.drawCircle(stickKnobX, stickKnobY, dp(6.2f), strokePaint);
        iconStroke.setColor(Color.WHITE);
    }

    private void drawControl(Canvas canvas, Control c) {
        canvas.save();
        float cx = c.rect.centerX();
        float cy = c.rect.centerY();
        if (c.pressed) {
            canvas.scale(0.92f, 0.92f, cx, cy);
        }

        float rad = dp(c.id == BTN_GAS || c.id == BTN_BRAKE ? 16 : (c.id == BTN_CAR ? 16 : 19));

        // Drop shadow
        fillPaint.setShader(null);
        fillPaint.setColor(SHADOW_COLOR);
        if (c.circle) {
            canvas.drawCircle(cx, cy + dp(2.4f), c.radius + dp(0.5f), fillPaint);
        } else {
            tmpRect.set(c.rect);
            tmpRect.offset(0, dp(2.4f));
            canvas.drawRoundRect(tmpRect, rad, rad, fillPaint);
        }

        // Ambient emerald aura on CAR button when idle so vehicle entry stands out cleanly
        if (c.id == BTN_CAR && !c.pressed) {
            fillPaint.setColor(0x2610B981);
            tmpRect.set(c.rect);
            tmpRect.inset(-dp(3.0f), -dp(3.0f));
            canvas.drawRoundRect(tmpRect, rad + dp(3), rad + dp(3), fillPaint);
        }

        // Active outer halo when pressed
        if (c.pressed) {
            fillPaint.setColor((c.accentStroke & 0x00FFFFFF) | 0x42000000);
            if (c.circle) {
                canvas.drawCircle(cx, cy, c.radius + dp(4.5f), fillPaint);
            } else {
                tmpRect.set(c.rect);
                tmpRect.inset(-dp(3.8f), -dp(3.8f));
                canvas.drawRoundRect(tmpRect, rad + dp(3.5f), rad + dp(3.5f), fillPaint);
            }
        }

        // Tempered dark-glass body gradient
        int idleTop = (c.id == BTN_CAR) ? CAR_IDLE_TOP : DARK_GLASS_TOP;
        int idleBot = (c.id == BTN_CAR) ? CAR_IDLE_BOTTOM : DARK_GLASS_BOTTOM;
        int topCol = c.pressed ? c.accentFill : idleTop;
        int botCol = c.pressed ? ((c.accentFill & 0xFF000000) | darken(c.accentFill, 0.68f)) : idleBot;
        fillPaint.setShader(new LinearGradient(cx, c.rect.top, cx, c.rect.bottom,
                topCol, botCol, Shader.TileMode.CLAMP));

        if (c.circle) {
            canvas.drawCircle(cx, cy, c.radius, fillPaint);
        } else {
            canvas.drawRoundRect(c.rect, rad, rad, fillPaint);
        }
        fillPaint.setShader(null);

        // Subtle inner top specular glass highlight + primary Fire inner ring
        strokePaint.setStrokeWidth(dp(1.1f));
        strokePaint.setColor(c.pressed ? 0x4CFFFFFF : 0x246EE7B7);
        if (c.circle) {
            if (c.id == BTN_FIRE) {
                canvas.drawCircle(cx, cy, c.radius - dp(4.2f), strokePaint);
            } else {
                tmpRect.set(cx - c.radius + dp(2.2f), cy - c.radius + dp(2.2f),
                        cx + c.radius - dp(2.2f), cy + c.radius - dp(2.2f));
                canvas.drawArc(tmpRect, 200, 140, false, strokePaint);
            }
        } else {
            tmpRect.set(c.rect);
            tmpRect.inset(dp(2.0f), dp(2.0f));
            canvas.drawRoundRect(tmpRect, Math.max(dp(4), rad - dp(2)), Math.max(dp(4), rad - dp(2)), strokePaint);
        }

        // Top emerald/crimson accent cap on pedals & steering pills
        if (!c.circle && (c.id == BTN_GAS || c.id == BTN_BRAKE
                || c.id == BTN_STEER_LEFT || c.id == BTN_STEER_RIGHT)) {
            iconStroke.setStrokeWidth(dp(2.4f));
            iconStroke.setColor(c.pressed ? 0xDDFFFFFF : (c.accentStroke & 0x00FFFFFF) | 0x99000000);
            float barHalf = c.rect.width() * 0.22f;
            float barY = c.rect.top + dp(6.5f);
            canvas.drawLine(cx - barHalf, barY, cx + barHalf, barY, iconStroke);
        }

        // Crisp outer rim
        strokePaint.setStrokeWidth(dp(c.pressed ? 2.3f : (c.id == BTN_FIRE || c.id == BTN_CAR ? 1.8f : 1.5f)));
        strokePaint.setColor(c.pressed ? c.accentStroke : c.idleStroke);
        if (c.circle) {
            canvas.drawCircle(cx, cy, c.radius, strokePaint);
        } else {
            canvas.drawRoundRect(c.rect, rad, rad, strokePaint);
        }

        drawIcon(canvas, c, cx, cy);
        canvas.restore();
    }

    private static int darken(int color, float factor) {
        int r = Math.round(Color.red(color) * factor);
        int g = Math.round(Color.green(color) * factor);
        int b = Math.round(Color.blue(color) * factor);
        return (r << 16) | (g << 8) | b;
    }

    private void drawIcon(Canvas canvas, Control c, float cx, float cy) {
        int col = c.pressed ? 0xFFFFFFFF : 0xF4ECFDF5;
        iconPaint.setColor(col);
        iconStroke.setColor(col);
        float size = Math.min(c.rect.width(), c.rect.height());
        float s = size * 0.24f;

        switch (c.id) {
            case BTN_STEER_LEFT:
                iconStroke.setStrokeWidth(dp(3.0f));
                drawChevronLeft(canvas, cx - s * 0.38f, cy + dp(2), s * 0.88f);
                drawChevronLeft(canvas, cx + s * 0.34f, cy + dp(2), s * 0.70f);
                break;

            case BTN_STEER_RIGHT:
                iconStroke.setStrokeWidth(dp(3.0f));
                drawChevronRight(canvas, cx + s * 0.38f, cy + dp(2), s * 0.88f);
                drawChevronRight(canvas, cx - s * 0.34f, cy + dp(2), s * 0.70f);
                break;

            case BTN_GAS:
                drawPedalTreads(canvas, c.rect, col);
                iconStroke.setStrokeWidth(dp(2.8f));
                drawChevronUp(canvas, cx, cy - dp(15), s * 0.72f);
                drawChevronUp(canvas, cx, cy - dp(7), s * 0.72f);
                break;

            case BTN_BRAKE:
                drawPedalTreads(canvas, c.rect, col);
                iconStroke.setStrokeWidth(dp(2.6f));
                drawChevronDown(canvas, cx, cy - dp(9), s * 0.68f);
                break;

            case BTN_HANDBRAKE:
                iconPaint.setTextSize(dp(16.0f));
                canvas.drawText("P", cx, cy + dp(5.6f), iconPaint);
                iconStroke.setStrokeWidth(dp(2.0f));
                tmpRect.set(cx - s * 1.18f, cy - s * 1.18f, cx + s * 1.18f, cy + s * 1.18f);
                canvas.drawArc(tmpRect, 142, 76, false, iconStroke);
                canvas.drawArc(tmpRect, -38, 76, false, iconStroke);
                break;

            case BTN_HORN:
                path.reset();
                path.moveTo(cx - s * 0.85f, cy - s * 0.26f);
                path.lineTo(cx - s * 0.32f, cy - s * 0.26f);
                path.lineTo(cx + s * 0.24f, cy - s * 0.82f);
                path.lineTo(cx + s * 0.24f, cy + s * 0.82f);
                path.lineTo(cx - s * 0.32f, cy + s * 0.26f);
                path.lineTo(cx - s * 0.85f, cy + s * 0.26f);
                path.close();
                canvas.drawPath(path, iconPaint);
                iconStroke.setStrokeWidth(dp(1.9f));
                tmpRect.set(cx + s * 0.08f, cy - s * 0.44f, cx + s * 0.66f, cy + s * 0.44f);
                canvas.drawArc(tmpRect, -48, 96, false, iconStroke);
                tmpRect.set(cx + s * 0.24f, cy - s * 0.74f, cx + s * 0.98f, cy + s * 0.74f);
                canvas.drawArc(tmpRect, -48, 96, false, iconStroke);
                break;

            case BTN_EXIT:
                drawExitDoorIcon(canvas, cx, cy, s * 1.05f);
                break;

            case BTN_FIRE:
                if (hasAimWeapon) {
                    drawBulletIcon(canvas, cx, cy, s * 1.06f);
                } else {
                    drawFistIcon(canvas, cx, cy, s * 1.04f);
                }
                break;

            case BTN_JUMP:
                iconStroke.setStrokeWidth(dp(2.6f));
                drawChevronUp(canvas, cx, cy - s * 0.26f, s * 0.80f);
                canvas.drawLine(cx, cy - s * 0.56f, cx, cy + s * 0.48f, iconStroke);
                canvas.drawLine(cx - s * 0.68f, cy + s * 0.80f, cx + s * 0.68f, cy + s * 0.80f, iconStroke);
                break;

            case BTN_RUN:
                iconStroke.setStrokeWidth(dp(2.6f));
                drawChevronRight(canvas, cx - s * 0.36f, cy, s * 0.68f);
                drawChevronRight(canvas, cx + s * 0.28f, cy, s * 0.68f);
                // Speed trail ticks
                iconStroke.setStrokeWidth(dp(2.0f));
                canvas.drawLine(cx - s * 0.98f, cy - s * 0.34f, cx - s * 0.66f, cy - s * 0.34f, iconStroke);
                canvas.drawLine(cx - s * 1.06f, cy + s * 0.34f, cx - s * 0.66f, cy + s * 0.34f, iconStroke);
                break;

            case BTN_DUCK:
                iconStroke.setStrokeWidth(dp(2.5f));
                drawChevronDown(canvas, cx, cy - s * 0.14f, s * 0.78f);
                canvas.drawLine(cx - s * 0.66f, cy + s * 0.58f, cx + s * 0.66f, cy + s * 0.58f, iconStroke);
                break;

            case BTN_AIM:
                iconStroke.setStrokeWidth(dp(2.0f));
                canvas.drawCircle(cx, cy, s * 0.74f, iconStroke);
                canvas.drawLine(cx - s * 1.12f, cy, cx - s * 0.44f, cy, iconStroke);
                canvas.drawLine(cx + s * 0.44f, cy, cx + s * 1.12f, cy, iconStroke);
                canvas.drawLine(cx, cy - s * 1.12f, cx, cy - s * 0.44f, iconStroke);
                canvas.drawLine(cx, cy + s * 0.44f, cx, cy + s * 1.12f, iconStroke);
                canvas.drawCircle(cx, cy, dp(2.0f), iconPaint);
                break;

            case BTN_CAR:
                drawCarIcon(canvas, cx, cy + dp(1), s * 1.16f);
                break;

            default:
                break;
        }
    }

    private void drawPedalTreads(Canvas canvas, RectF r, int col) {
        iconStroke.setStrokeWidth(dp(2.2f));
        iconStroke.setColor((col & 0x00FFFFFF) | 0x62000000);
        float left = r.left + r.width() * 0.24f;
        float right = r.right - r.width() * 0.24f;
        float startY = r.centerY() + dp(5);
        for (int i = 0; i < 3; ++i) {
            float y = startY + i * dp(7.5f);
            if (y < r.bottom - dp(9)) {
                canvas.drawLine(left, y, right, y, iconStroke);
            }
        }
        iconStroke.setColor(col);
    }

    private void drawExitDoorIcon(Canvas canvas, float cx, float cy, float s) {
        iconStroke.setStrokeWidth(dp(2.2f));
        path.reset();
        path.moveTo(cx + s * 0.05f, cy - s * 0.78f);
        path.lineTo(cx - s * 0.82f, cy - s * 0.78f);
        path.lineTo(cx - s * 0.82f, cy + s * 0.78f);
        path.lineTo(cx + s * 0.05f, cy + s * 0.78f);
        canvas.drawPath(path, iconStroke);
        canvas.drawLine(cx - s * 0.30f, cy, cx + s * 0.86f, cy, iconStroke);
        drawChevronRight(canvas, cx + s * 0.62f, cy, s * 0.48f);
    }

    private void drawBulletIcon(Canvas canvas, float cx, float cy, float s) {
        canvas.save();
        canvas.rotate(38f, cx, cy);
        // Cartridge casing
        tmpRect.set(cx - s * 0.36f, cy - s * 0.14f, cx + s * 0.36f, cy + s * 0.86f);
        canvas.drawRoundRect(tmpRect, dp(2.0f), dp(2.0f), iconPaint);
        // Rim groove
        tmpRect.set(cx - s * 0.40f, cy + s * 0.72f, cx + s * 0.40f, cy + s * 0.94f);
        canvas.drawRoundRect(tmpRect, dp(1.5f), dp(1.5f), iconPaint);
        // Ogive bullet tip
        path.reset();
        path.moveTo(cx - s * 0.34f, cy - s * 0.22f);
        path.quadTo(cx - s * 0.32f, cy - s * 0.82f, cx, cy - s * 1.04f);
        path.quadTo(cx + s * 0.32f, cy - s * 0.82f, cx + s * 0.34f, cy - s * 0.22f);
        path.close();
        canvas.drawPath(path, iconPaint);
        canvas.restore();
    }

    private void drawFistIcon(Canvas canvas, float cx, float cy, float s) {
        // Sculpted palm block + wrist cuff
        tmpRect.set(cx - s * 0.84f, cy - s * 0.16f, cx + s * 0.80f, cy + s * 0.60f);
        canvas.drawRoundRect(tmpRect, s * 0.30f, s * 0.30f, iconPaint);
        tmpRect.set(cx - s * 0.52f, cy + s * 0.44f, cx + s * 0.50f, cy + s * 0.94f);
        canvas.drawRoundRect(tmpRect, s * 0.22f, s * 0.22f, iconPaint);

        // 4 curled knuckles with clean separation
        float kw = s * 0.35f;
        float gap = s * 0.065f;
        float startX = cx - (kw * 2f + gap * 1.5f);
        float[] kh = {0.46f, 0.62f, 0.58f, 0.44f};
        for (int i = 0; i < 4; ++i) {
            float l = startX + i * (kw + gap);
            tmpRect.set(l, cy - s * (0.16f + kh[i]), l + kw, cy + s * 0.12f);
            canvas.drawRoundRect(tmpRect, kw * 0.46f, kw * 0.46f, iconPaint);
        }

        // Tucked thumb crease line for crisp silhouette definition
        iconStroke.setStrokeWidth(dp(1.8f));
        iconStroke.setColor(0x99060D0B);
        canvas.drawLine(cx - s * 0.42f, cy + s * 0.12f, cx + s * 0.38f, cy + s * 0.12f, iconStroke);
        canvas.drawLine(cx + s * 0.38f, cy + s * 0.12f, cx + s * 0.38f, cy + s * 0.34f, iconStroke);
        iconStroke.setColor(Color.WHITE);
    }

    private void drawCarIcon(Canvas canvas, float cx, float cy, float s) {
        // Sleek sports coupe silhouette
        path.reset();
        path.moveTo(cx - s * 1.14f, cy + s * 0.12f);
        path.lineTo(cx - s * 0.80f, cy - s * 0.12f);
        path.lineTo(cx - s * 0.42f, cy - s * 0.62f);
        path.lineTo(cx + s * 0.34f, cy - s * 0.62f);
        path.lineTo(cx + s * 0.74f, cy - s * 0.14f);
        path.lineTo(cx + s * 1.14f, cy + s * 0.08f);
        path.lineTo(cx + s * 1.14f, cy + s * 0.44f);
        path.lineTo(cx - s * 1.14f, cy + s * 0.44f);
        path.close();
        canvas.drawPath(path, iconPaint);

        // Cabin window cutout
        int savedCol = iconPaint.getColor();
        iconPaint.setColor(0xC8060D0B);
        path.reset();
        path.moveTo(cx - s * 0.58f, cy - s * 0.14f);
        path.lineTo(cx - s * 0.32f, cy - s * 0.46f);
        path.lineTo(cx + s * 0.26f, cy - s * 0.46f);
        path.lineTo(cx + s * 0.56f, cy - s * 0.14f);
        path.close();
        canvas.drawPath(path, iconPaint);
        iconPaint.setColor(savedCol);

        // Wheels
        canvas.drawCircle(cx - s * 0.64f, cy + s * 0.52f, s * 0.25f, iconPaint);
        canvas.drawCircle(cx + s * 0.64f, cy + s * 0.52f, s * 0.25f, iconPaint);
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

    private void drawChevronLeft(Canvas c, float cx, float cy, float r) {
        path.reset();
        path.moveTo(cx + r * 0.45f, cy - r * 0.82f);
        path.lineTo(cx - r * 0.45f, cy);
        path.lineTo(cx + r * 0.45f, cy + r * 0.82f);
        c.drawPath(path, iconStroke);
    }

    private void drawChevronRight(Canvas c, float cx, float cy, float r) {
        path.reset();
        path.moveTo(cx - r * 0.45f, cy - r * 0.82f);
        path.lineTo(cx + r * 0.45f, cy);
        path.lineTo(cx - r * 0.45f, cy + r * 0.82f);
        c.drawPath(path, iconStroke);
    }
}
