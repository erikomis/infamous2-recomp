package io.github.erikomis.infamous2recomp;

import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.RectF;
import android.hardware.input.InputManager;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.view.HapticFeedbackConstants;
import android.view.InputDevice;
import android.view.MotionEvent;
import android.view.View;

/**
 * On-screen controls for inFAMOUS 2, drawn over the Vulkan surface (taken
 * from Resistance 2's port, same author). State goes to infamous2_touch.cpp,
 * which exposes it as an SDL virtual game controller (so cellPad sees an
 * ordinary pad on the first free port).
 *
 * Layout rules (tablet, landscape):
 *  - Left thumb: Mover ring bottom-left, L1 Mirar / L2 above it, a
 *    compact D-pad and the rare buttons out of the thumb arc.
 *  - Right thumb: aim by dragging anywhere on the right half that is not a
 *    button -- finger speed becomes right-stick push, a still finger stops
 *    the turn. Atirar is big on the right edge, the other actions beside it.
 *  - Mirar (L1) is a tap that toggles (one finger fewer on glass); L2 is a
 *    hold button. The layout editor can switch either.
 *  - Long-press the eye (top centre) to edit the layout: drag anything, size,
 *    opacity, aim speed. Tap the eye to hide/show the controls.
 *  - Yields port 0 and hides when a physical controller connects.
 */
public class TouchPad extends View implements InputManager.InputDeviceListener {
    static native int nativeAttach();
    static native void nativeDetach();
    static native void nativeState(int buttons, int lx, int ly, int rx, int ry, int l2, int r2);

    // SDL_GameControllerButton bits.
    static final int A = 0, B = 1, X = 2, Y = 3, BACK = 4, START = 6,
            L3 = 7, R3 = 8, L1 = 9, R1 = 10, UP = 11, DOWN = 12, LEFT = 13, RIGHT = 14;
    // Pseudo buttons for analog triggers.
    static final int L2 = 30, R2 = 31;

    static final class Btn {
        final int bit; final String glyph, label; final int color; final boolean pill;
        float cx, cy, r, hw, hh;        // as drawn
        float r0, hw0, hh0, s = 1f;     // default size and the editor's scale
        Btn(int bit, String glyph, String label, int color, boolean pill) {
            this.bit = bit; this.glyph = glyph; this.label = label;
            this.color = color; this.pill = pill;
        }
        String key() { return "b" + bit; }
        void size() { r = r0 * s; hw = hw0 * s; hh = hh0 * s; }
        boolean hit(float x, float y, float slop) {
            if (pill) return Math.abs(x - cx) <= hw * slop && Math.abs(y - cy) <= hh * slop;
            float dx = x - cx, dy = y - cy;
            return dx * dx + dy * dy <= (r * slop) * (r * slop);
        }
    }

    /** Fixed-anchor movement stick: deflection is measured from the ring centre. */
    static final class MoveStick {
        float homeX, homeY, cx, cy, kx, ky, radius, radius0, s = 1f;
        int pointer = -1, ax, ay;
        void reset() { pointer = -1; ax = ay = 0; cx = kx = homeX; cy = ky = homeY; }
        void anchor(int pid) { pointer = pid; cx = homeX; cy = homeY; }
        void move(float x, float y) {
            float dx = x - cx, dy = y - cy;
            float d = (float) Math.sqrt(dx * dx + dy * dy);
            float cd = Math.min(d, radius);
            if (d > 0.001f) {
                kx = cx + (dx / d) * cd;
                ky = cy + (dy / d) * cd;
            } else {
                kx = cx; ky = cy;
            }
            ax = ay = 0;
            float m = cd / radius;
            final float dead = 0.18f, full = 0.80f;
            if (m < dead) return;
            float k = Math.min(1f, (m - dead) / (full - dead));
            ax = Math.round((dx / d) * k * 32767f);
            ay = Math.round((dy / d) * k * 32767f);
        }
    }

    // inFAMOUS 2: L1 aim, R1 fire while aiming, X jump, Square melee. The
    // other buttons carry only their PS3 glyph.
    private final Btn[] btns = {
        new Btn(A, "✕", "Pular", Color.rgb(125, 175, 255), false),
        new Btn(B, "○", "", Color.rgb(255, 115, 115), false),
        new Btn(X, "□", "Golpe", Color.rgb(235, 140, 225), false),
        new Btn(Y, "△", "", Color.rgb(95, 225, 175), false),
        new Btn(R1, "R1", "Disparar", Color.rgb(255, 150, 70), false),
        new Btn(R2, "R2", "", Color.rgb(255, 215, 95), false),
        new Btn(R3, "R3", "", Color.rgb(225, 225, 225), false),
        new Btn(L1, "L1", "Mirar", Color.rgb(235, 235, 235), false),
        new Btn(L2, "L2", "", Color.rgb(235, 235, 235), false),
        new Btn(UP, "▲", "", Color.WHITE, false),
        new Btn(DOWN, "▼", "", Color.WHITE, false),
        new Btn(LEFT, "◀", "", Color.WHITE, false),
        new Btn(RIGHT, "▶", "", Color.WHITE, false),
        new Btn(BACK, "SELECT", "", Color.WHITE, true),
        new Btn(START, "START", "", Color.WHITE, true),
    };
    private final Btn eye = new Btn(-1, "◉", "", Color.WHITE, true);
    private final MoveStick moveStick = new MoveStick();

    /** The aim area: finger velocity (dt-normalized, smoothed) -> right stick. */
    private final RectF lookZone = new RectF();
    private int lookPointer = -1;
    private float lookX, lookY, lookFull, lookMinStep, lookSens;
    private float lookVx, lookVy;               // smoothed px per 16 ms
    private long lookMoved;                     // uptime of the last accepted move
    private int lookAx, lookAy;
    private static final float LOOK_DEAD = 0.16f;   // past the game's stick dead zone cleanly
    private static final long LOOK_HOLD_MS = 28;    // a finger still this long stops the turn
    private final Runnable lookDecay = new Runnable() {
        @Override public void run() {
            if (lookPointer < 0) return;
            if (SystemClock.uptimeMillis() - lookMoved >= LOOK_HOLD_MS
                    && (lookAx != 0 || lookAy != 0 || lookVx != 0f || lookVy != 0f)) {
                lookVx = lookVy = 0f;
                lookAx = lookAy = 0;
                send();
            }
            ui.postDelayed(this, 12);
        }
    };

    private float padX, padY, padR, padArm, padS = 1f, padDg0, padDr0;
    private int padPointer = -1, padBits;
    private static final int PAD_MASK = (1 << UP) | (1 << DOWN) | (1 << LEFT) | (1 << RIGHT);
    private final int[] owner = new int[32];
    private int pressed;
    private boolean hidden, physical, attached;
    private int sentButtons = -1, sentLx, sentLy, sentRx, sentRy, sentL2, sentR2;
    private float u = 1f;

    // Delayed release: keep buttons pressed for at least 250ms so the game registers them.
    // Both times are SystemClock.uptimeMillis(), the Handler's own clock: the
    // release runs at exactly releaseAt and a press in between cancels it.
    private static final int MIN_HOLD_MS = 250;
    private final long[] releaseAt = new long[32];
    private final long[] pressedAt = new long[32];

    // Toggles: a tap on L2 sprints until tapped again (or the Mover is let
    // go), a tap on L1 zooms until tapped again. Either can be a hold button.
    private boolean sprintOn, zoomOn, sprintToggle, zoomToggle;
    private int opacity;                       // base alpha of the controls

    // ---- layout editor ------------------------------------------------------
    private static final long EDIT_PRESS_MS = 550;
    private boolean editing;
    private int eyePointer = -1;
    private boolean eyeLong;
    private final Runnable eyeHeld = new Runnable() {
        @Override public void run() {
            if (eyePointer < 0) return;
            eyeLong = true;
            enterEdit();
        }
    };
    private static final Object PAD_EL = new Object(), MOVE_EL = new Object();
    private Object sel;                        // Btn, PAD_EL, MOVE_EL or null (= everything)
    private int dragPointer = -1;
    private float dragX, dragY;
    private boolean dragMoved;
    private static final int E_SIZE_DN = 0, E_SIZE_UP = 1, E_OPA_DN = 2, E_OPA_UP = 3,
            E_AIM_DN = 4, E_AIM_UP = 5, E_ZOOM = 6, E_RUN = 7, E_RESET = 8, E_DONE = 9;
    private final Btn[] edBtns = new Btn[10];

    private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint stroke = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint text = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF pillRect = new RectF();
    private final Handler ui = new Handler(Looper.getMainLooper());
    private final SharedPreferences prefs;

    public TouchPad(Context c) {
        super(c);
        prefs = c.getSharedPreferences("touchpad", Context.MODE_PRIVATE);
        hidden = prefs.getBoolean("hidden", false);
        sprintToggle = prefs.getBoolean("sprintToggle", false);
        zoomToggle = prefs.getBoolean("zoomToggle", true);
        opacity = prefs.getInt("opacity", 0x54);
        lookSens = prefs.getFloat("lookSens", 1f);
        stroke.setStyle(Paint.Style.STROKE);
        text.setTextAlign(Paint.Align.CENTER);
        java.util.Arrays.fill(owner, -1);
        for (int i = 0; i < edBtns.length; i++) edBtns[i] = new Btn(-1, "", "", Color.WHITE, true);
        InputManager im = (InputManager) c.getSystemService(Context.INPUT_SERVICE);
        if (im != null) im.registerInputDeviceListener(this, ui);
        physical = hasPhysicalController();
        ui.post(attachLoop);
    }

    private final Runnable attachLoop = new Runnable() {
        @Override public void run() {
            if (physical) { if (attached) { nativeDetach(); attached = false; } return; }
            if (!attached) attached = nativeAttach() != 0;
            if (!attached) ui.postDelayed(this, 500);
            else { sentButtons = -1; send(); }
        }
    };

    private static boolean hasPhysicalController() {
        for (int id : InputDevice.getDeviceIds()) {
            InputDevice d = InputDevice.getDevice(id);
            if (d == null || d.isVirtual()) continue;
            int s = d.getSources();
            if ((s & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
                    || (s & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK) return true;
        }
        return false;
    }

    private void devicesChanged() {
        boolean p = hasPhysicalController();
        if (p == physical) return;
        physical = p;
        editing = false;
        releaseAll();
        ui.removeCallbacks(attachLoop);
        ui.post(attachLoop);
        invalidate();
    }

    @Override public void onInputDeviceAdded(int id) { devicesChanged(); }
    @Override public void onInputDeviceRemoved(int id) { devicesChanged(); }
    @Override public void onInputDeviceChanged(int id) { devicesChanged(); }

    // ---- layout -------------------------------------------------------------

    @Override
    protected void onSizeChanged(int w, int h, int ow, int oh) {
        u = Math.min(w, h) / 100f;   // 1u = 1% of the short side
        defaultLayout(w, h);
        loadLayout(w, h);
        applySizes();

        lookZone.set(w * 0.45f, 14f * u, w, h);   // the buttons are hit-tested first
        lookMinStep = 0.08f * u;
        lookRelease();

        // Editor panel: two columns in the middle of the screen, where no
        // control sits by default.
        float colX = 12.5f * u, rowY = 8.2f * u, top = h / 2f - 14f * u;
        for (int i = 0; i < edBtns.length; i++) {
            Btn b = edBtns[i];
            b.cx = w / 2f + (i % 2 == 0 ? -colX : colX);
            b.cy = top + (i / 2) * rowY;
            b.hw0 = 11.5f * u; b.hh0 = 3.3f * u;
            b.size();
        }

        text.setTextSize(3.4f * u);
        stroke.setStrokeWidth(0.34f * u);
        invalidate();
    }

    /** The default tablet layout, before the editor's changes. */
    private void defaultLayout(int w, int h) {
        // Top bar: SELECT / eye / START, kept inside the game image.
        float topY = 7.4f * u;
        placePill(BACK,  w / 2f - 13.5f * u, topY, 5.0f * u, 2.4f * u);
        placePill(START, w / 2f + 13.5f * u, topY, 5.0f * u, 2.4f * u);
        eye.cx = w / 2f; eye.cy = topY; eye.hw0 = 3.2f * u; eye.hh0 = 2.4f * u; eye.size();

        // Left column: L1/L2 sit well above the Mover ring, in reach of the thumb.
        place(L1, 9.0f * u, h - 46.0f * u, 5.6f * u);
        place(L2, 23.0f * u, h - 46.0f * u, 5.6f * u);

        // D-pad below the energy meter.
        padX = 13.0f * u; padY = 37.0f * u; padDg0 = 5.0f * u; padDr0 = 3.3f * u; padS = 1f;

        moveStick.radius0 = 15.0f * u;
        moveStick.s = 1f;
        moveStick.homeX = 18.0f * u;
        moveStick.homeY = h - 18.0f * u;

        // The bottom-right corner (about 30u square) is inFAMOUS 2's minimap:
        // nothing sits there.
        // Right column 1 (outer edge, thumb rest): Disparar, R2, Circle.
        place(R1, w - 11.0f * u, h - 42.0f * u, 8.4f * u);   // Disparar (big)
        place(R2, w - 12.5f * u, h - 61.0f * u, 5.6f * u);
        place(B,  w - 12.0f * u, h - 75.0f * u, 5.2f * u);   // Circle

        // Right column 2 (inner, left of the minimap): Pular, Golpe.
        place(A,  w - 38.0f * u, h - 24.0f * u, 6.4f * u);   // Pular
        place(X,  w - 30.0f * u, h - 40.0f * u, 5.4f * u);   // Golpe

        // Rare buttons: top-right corner, clear of both thumbs' resting spot.
        place(Y,  w - 26.0f * u, 12.0f * u, 4.8f * u);       // Triangle
        place(R3, w - 11.0f * u, 12.0f * u, 4.8f * u);       // R3
        for (Btn b : btns) b.s = 1f;
    }

    private void place(int bit, float x, float y, float r) {
        for (Btn b : btns) if (b.bit == bit) { b.cx = x; b.cy = y; b.r0 = r; }
    }

    private void placePill(int bit, float x, float y, float hw, float hh) {
        for (Btn b : btns) if (b.bit == bit) { b.cx = x; b.cy = y; b.hw0 = hw; b.hh0 = hh; }
    }

    private static boolean isPadArrow(Btn b) { return ((1 << b.bit) & PAD_MASK) != 0; }

    /** Sizes from scales; the D-pad arrows follow the pad. */
    private void applySizes() {
        for (Btn b : btns) b.size();
        float dg = padDg0 * padS, dr = padDr0 * padS;
        for (Btn b : btns) {
            if (b.bit == UP)    { b.cx = padX;      b.cy = padY - dg; b.r = dr; }
            if (b.bit == DOWN)  { b.cx = padX;      b.cy = padY + dg; b.r = dr; }
            if (b.bit == LEFT)  { b.cx = padX - dg; b.cy = padY;      b.r = dr; }
            if (b.bit == RIGHT) { b.cx = padX + dg; b.cy = padY;      b.r = dr; }
        }
        padArm = dg; padR = dg + dr * 1.15f;
        moveStick.radius = moveStick.radius0 * moveStick.s;
        moveStick.reset();
        lookFull = 2.6f * u / lookSens;
    }

    private static String keyOf(Object el) {
        if (el == PAD_EL) return "pad";
        if (el == MOVE_EL) return "move";
        return ((Btn) el).key();
    }

    /** Saved positions are fractions of the screen, so a rotation or another
     * screen keeps them in place; sizes are scales of the default. */
    private void loadLayout(int w, int h) {
        for (Btn b : btns) {
            if (isPadArrow(b)) continue;
            float[] v = loadEl(b.key());
            if (v != null) { b.cx = v[0] * w; b.cy = v[1] * h; b.s = v[2]; }
        }
        float[] v = loadEl("pad");
        if (v != null) { padX = v[0] * w; padY = v[1] * h; padS = v[2]; }
        v = loadEl("move");
        if (v != null) { moveStick.homeX = v[0] * w; moveStick.homeY = v[1] * h; moveStick.s = v[2]; }
    }

    private float[] loadEl(String key) {
        String s = prefs.getString("L_" + key, null);
        if (s == null) return null;
        String[] p = s.split(",");
        if (p.length != 3) return null;
        try {
            return new float[] { Float.parseFloat(p[0]), Float.parseFloat(p[1]), Float.parseFloat(p[2]) };
        } catch (NumberFormatException e) {
            return null;
        }
    }

    private void saveEl(Object el) {
        float x, y, s;
        if (el == PAD_EL) { x = padX; y = padY; s = padS; }
        else if (el == MOVE_EL) { x = moveStick.homeX; y = moveStick.homeY; s = moveStick.s; }
        else { Btn b = (Btn) el; x = b.cx; y = b.cy; s = b.s; }
        prefs.edit().putString("L_" + keyOf(el),
                (x / getWidth()) + "," + (y / getHeight()) + "," + s).apply();
    }

    // ---- drawing ------------------------------------------------------------

    @Override
    protected void onDraw(Canvas c) {
        if (physical) return;
        if (editing) { drawEditor(c); return; }
        drawButton(c, eye, hidden ? 0x40 : Math.max(opacity, 0x50), false);
        if (hidden) return;
        drawMoveStick(c, opacity);
        if (lookPointer >= 0) {     // where the aiming finger is
            fill.setColor(Color.argb(0x30, 255, 255, 255));
            c.drawCircle(lookX, lookY, 4.5f * u, fill);
        }
        drawPad(c, opacity);
        for (Btn b : btns) drawButton(c, b, opacity, isDown(b.bit) || shownOn(b.bit));
        if (sprintOn) badge(c, "L2", moveStick.homeX, moveStick.homeY - moveStick.radius - 2.2f * u);
        if (zoomOn) badge(c, "MIRANDO", w2(), 13.5f * u);
    }

    private float w2() { return getWidth() / 2f; }

    private boolean shownOn(int bit) { return (bit == L2 && sprintOn) || (bit == L1 && zoomOn); }

    private void badge(Canvas c, String s, float x, float y) {
        float size = text.getTextSize();
        text.setTextSize(size * 0.7f);
        text.setColor(Color.argb(0xF0, 120, 255, 120));
        c.drawText(s, x, y, text);
        text.setTextSize(size);
    }

    private void drawPad(Canvas c, int alpha) {
        fill.setColor(Color.argb(Math.min(0xFF, alpha * 0x1E / 0x54), 0, 0, 0));
        c.drawCircle(padX, padY, padR, fill);
        stroke.setColor(Color.argb(Math.min(0xFF, alpha * 0x40 / 0x54), 255, 255, 255));
        c.drawCircle(padX, padY, padR, stroke);
    }

    private void drawButton(Canvas c, Btn b, int alpha, boolean down) {
        int a1 = Math.min(0xFF, alpha + 0x50), a2 = Math.min(0xFF, alpha + 0x70), a3 = Math.min(0xFF, alpha + 0x4A);
        fill.setColor(down ? Color.argb(0x92, 255, 255, 255) : Color.argb(alpha / 2, 0, 0, 0));
        stroke.setColor(Color.argb(a1, Color.red(b.color), Color.green(b.color), Color.blue(b.color)));
        if (b.pill) {
            pillRect.set(b.cx - b.hw, b.cy - b.hh, b.cx + b.hw, b.cy + b.hh);
            c.drawRoundRect(pillRect, b.hh, b.hh, fill);
            c.drawRoundRect(pillRect, b.hh, b.hh, stroke);
        } else {
            c.drawCircle(b.cx, b.cy, b.r, fill);
            c.drawCircle(b.cx, b.cy, b.r, stroke);
        }
        float size = text.getTextSize();
        if (b.pill) {
            text.setTextSize(b.glyph.length() > 6 ? b.hh * 0.62f : b.hh * 0.95f);
        } else {
            text.setTextSize(b.glyph.length() > 2 ? size * 0.62f : b.r * 0.84f);
        }
        text.setColor(Color.argb(a2, Color.red(b.color), Color.green(b.color), Color.blue(b.color)));
        c.drawText(b.glyph, b.cx, b.cy + text.getTextSize() * 0.35f, text);
        if (!b.label.isEmpty() && !b.pill) {
            text.setTextSize(size * 0.46f * Math.max(0.8f, Math.min(1.3f, b.s)));
            text.setColor(Color.argb(a3, 255, 255, 255));
            c.drawText(b.label, b.cx, b.cy + b.r + size * 0.52f, text);
        }
        text.setTextSize(size);
    }

    private void drawMoveStick(Canvas c, int alpha) {
        boolean on = moveStick.pointer >= 0;
        float k = alpha / (float) 0x54;
        fill.setColor(Color.argb(Math.min(0xFF, (int) (0x24 * k)), 0, 0, 0));
        c.drawCircle(moveStick.cx, moveStick.cy, moveStick.radius, fill);
        stroke.setColor(Color.argb(on ? 0xB0 : Math.min(0xFF, (int) (0x60 * k)), 255, 255, 255));
        c.drawCircle(moveStick.cx, moveStick.cy, moveStick.radius, stroke);
        fill.setColor(Color.argb(on ? 0xB4 : Math.min(0xFF, (int) (0x50 * k)), 255, 255, 255));
        c.drawCircle(moveStick.kx, moveStick.ky, moveStick.radius * 0.36f, fill);
    }

    private void drawEditor(Canvas c) {
        c.drawColor(Color.argb(0x70, 0, 0, 0));
        drawButton(c, eye, 0xA0, false);
        drawMoveStick(c, opacity);
        drawPad(c, opacity);
        for (Btn b : btns) drawButton(c, b, opacity, false);
        // The selection (or everything) gets a yellow halo.
        stroke.setColor(Color.argb(0xE0, 255, 220, 60));
        if (sel == null) {
            stroke.setColor(Color.argb(0x70, 255, 220, 60));
        }
        for (Object el : elements())
            if (sel == null || sel == el) haloOf(c, el);

        float size = text.getTextSize();
        text.setColor(Color.WHITE);
        text.setTextSize(size * 0.8f);
        float top = edBtns[0].cy - edBtns[0].hh - 5.5f * u;
        c.drawText("Editar controles: arraste para mover", w2(), top, text);
        text.setTextSize(size * 0.62f);
        c.drawText(sel == null ? "Nada escolhido: Tamanho muda todos. Toque num controle para escolher."
                               : "Tamanho muda só o escolhido. Toque fora para escolher todos.",
                w2(), top + 3.4f * u, text);
        text.setTextSize(size);
        for (int i = 0; i < edBtns.length; i++) {
            Btn b = edBtns[i];
            fill.setColor(Color.argb(0xC8, 20, 20, 24));
            stroke.setColor(Color.argb(0xD0, i == E_DONE ? 120 : 255, 255, i == E_DONE ? 120 : 255));
            pillRect.set(b.cx - b.hw, b.cy - b.hh, b.cx + b.hw, b.cy + b.hh);
            c.drawRoundRect(pillRect, b.hh, b.hh, fill);
            c.drawRoundRect(pillRect, b.hh, b.hh, stroke);
            text.setColor(Color.WHITE);
            text.setTextSize(b.hh * 0.78f);
            c.drawText(edLabel(i), b.cx, b.cy + text.getTextSize() * 0.35f, text);
        }
        text.setTextSize(size);
    }

    private String edLabel(int i) {
        switch (i) {
            case E_SIZE_DN: return "Tamanho −";
            case E_SIZE_UP: return "Tamanho +";
            case E_OPA_DN:  return "Opacidade −";
            case E_OPA_UP:  return "Opacidade + (" + Math.round(opacity * 100f / 0xC0) + "%)";
            case E_AIM_DN:  return "Mira −";
            case E_AIM_UP:  return "Mira + (" + String.format(java.util.Locale.ROOT, "%.1fx", lookSens) + ")";
            case E_ZOOM:    return zoomToggle ? "Mirar: alternar" : "Mirar: segurar";
            case E_RUN:     return sprintToggle ? "L2: alternar" : "L2: segurar";
            case E_RESET:   return "Voltar ao padrão";
            default:        return "Pronto";
        }
    }

    private java.util.List<Object> elements() {
        java.util.ArrayList<Object> l = new java.util.ArrayList<>();
        for (Btn b : btns) if (!isPadArrow(b)) l.add(b);
        l.add(PAD_EL);
        l.add(MOVE_EL);
        return l;
    }

    private void haloOf(Canvas c, Object el) {
        float pad = 1.0f * u;
        if (el == PAD_EL) { c.drawCircle(padX, padY, padR + pad, stroke); return; }
        if (el == MOVE_EL) { c.drawCircle(moveStick.homeX, moveStick.homeY, moveStick.radius + pad, stroke); return; }
        Btn b = (Btn) el;
        if (b.pill) {
            pillRect.set(b.cx - b.hw - pad, b.cy - b.hh - pad, b.cx + b.hw + pad, b.cy + b.hh + pad);
            c.drawRoundRect(pillRect, b.hh + pad, b.hh + pad, stroke);
        } else {
            c.drawCircle(b.cx, b.cy, b.r + pad, stroke);
        }
    }

    private boolean isDown(int bit) { return (pressed & (1 << bit)) != 0; }

    // ---- touch --------------------------------------------------------------

    /** ANDROID_BENCH_NO_TOUCH=1 (files/env.txt): fps runs swallow every touch,
     *  so a hand on the screen cannot walk Cole off the measuring spot. */
    static boolean benchNoTouch;

    @Override
    public boolean onTouchEvent(MotionEvent e) {
        if (benchNoTouch) return true;
        if (physical) return false;
        int action = e.getActionMasked();
        int idx = e.getActionIndex();
        int pid = e.getPointerId(idx);
        switch (action) {
            case MotionEvent.ACTION_DOWN:
            case MotionEvent.ACTION_POINTER_DOWN:
                down(pid, e.getX(idx), e.getY(idx));
                break;
            case MotionEvent.ACTION_MOVE:
                for (int i = 0; i < e.getPointerCount(); i++) moved(e.getPointerId(i), e.getX(i), e.getY(i));
                break;
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP:
                up(pid);
                break;
            case MotionEvent.ACTION_CANCEL:
                eyePointer = -1; ui.removeCallbacks(eyeHeld);
                dragPointer = -1;
                releaseAll();
                break;
        }
        send();
        invalidate();
        return true;
    }

    private void down(int pid, float x, float y) {
        if (eye.hit(x, y, 1.4f)) {
            // Tap: hide/show (or leave the editor). Long press: the editor.
            eyePointer = pid; eyeLong = false;
            ui.removeCallbacks(eyeHeld);
            ui.postDelayed(eyeHeld, EDIT_PRESS_MS);
            return;
        }
        if (editing) { editDown(pid, x, y); return; }
        if (hidden) return;
        if (padPointer < 0 && inPad(x, y)) {
            padPointer = pid;
            padMove(x, y);
            return;
        }
        for (Btn b : btns)
            if (!isPadArrow(b) && b.hit(x, y, 1.18f)) {
                press(b.bit, pid);
                performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP);
                return;
            }
        final boolean leftZone = x < getWidth() * 0.45f && y > getHeight() * 0.35f;
        if (moveStick.pointer < 0 && leftZone) {
            moveStick.anchor(pid);
            moveStick.move(x, y);
        } else if (lookPointer < 0 && lookZone.contains(x, y)) {
            lookPointer = pid; lookX = x; lookY = y; lookVx = lookVy = 0f; lookAx = lookAy = 0;
            lookMoved = SystemClock.uptimeMillis();
            ui.removeCallbacks(lookDecay);
            ui.postDelayed(lookDecay, 12);
        }
    }

    /** Smoothed finger speed (px per 16 ms) -> stick push, past the dead zone. */
    private static int lookAxis(float v, float full) {
        float n = v / full;
        float m = Math.min(1f, Math.abs(n));
        if (m < 0.03f) return 0;                            // sensor jitter
        float out = LOOK_DEAD + (1f - LOOK_DEAD) * m;
        return Math.round(Math.signum(n) * out * 32767f);
    }

    private void lookRelease() {
        lookPointer = -1; lookVx = lookVy = 0f; lookAx = lookAy = 0;
        ui.removeCallbacks(lookDecay);
    }

    private void moved(int pid, float x, float y) {
        if (editing) { editMove(pid, x, y); return; }
        if (pid == moveStick.pointer) { moveStick.move(x, y); return; }
        if (pid == lookPointer) {
            float dx = x - lookX, dy = y - lookY;
            if (dx * dx + dy * dy < lookMinStep * lookMinStep) return;
            long now = SystemClock.uptimeMillis();
            float dt = Math.max(6f, Math.min(48f, (float) (now - lookMoved)));
            float scale = 16f / dt;
            lookX = x; lookY = y;
            lookVx = lookVx * 0.35f + (dx * scale) * 0.65f;
            lookVy = lookVy * 0.35f + (dy * scale) * 0.65f;
            lookAx = lookAxis(lookVx, lookFull);
            lookAy = lookAxis(lookVy, lookFull);
            lookMoved = now;
            return;
        }
        if (pid == padPointer) { padMove(x, y); return; }
        // A finger held on a face button slides to the next one.
        int held = -1;
        for (int bit = 0; bit < 32; bit++) if (owner[bit] == pid) held = bit;
        if (held < 0 || held == R1 || held == R2 || held == R3 || held == L1 || held == L2
                || held == BACK || held == START) return;
        for (Btn b : btns)
            if (b.bit != held && !b.pill && b.bit != R1 && b.bit != R2 && b.bit != R3
                    && b.bit != L1 && b.bit != L2 && !isPadArrow(b) && b.hit(x, y, 1.0f)) {
                releaseImmediate(held); // slide = immediate
                press(b.bit, pid);
                return;
            }
    }

    private void up(int pid) {
        if (pid == eyePointer) {
            eyePointer = -1;
            ui.removeCallbacks(eyeHeld);
            if (!eyeLong) {
                if (editing) leaveEdit();
                else {
                    hidden = !hidden;
                    prefs.edit().putBoolean("hidden", hidden).apply();
                    if (hidden) releaseAll();
                    performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP);
                }
            }
            return;
        }
        if (editing) { editUp(pid); return; }
        if (pid == moveStick.pointer) {
            moveStick.reset();
            if (sprintOn && sprintToggle) sprintOn = false;   // stopping ends the run
        }
        if (pid == lookPointer) lookRelease();
        if (pid == padPointer) { padPointer = -1; padSet(0); }
        for (int bit = 0; bit < 32; bit++) if (owner[bit] == pid) release(bit);
    }

    private boolean inPad(float x, float y) {
        float dx = x - padX, dy = y - padY;
        return dx * dx + dy * dy <= padR * padR;
    }

    private void padMove(float x, float y) {
        float dx = x - padX, dy = y - padY;
        int bits = 0;
        if (dx * dx + dy * dy > padArm * padArm * 0.0625f) {
            final float t = 2.414f;
            float ax = Math.abs(dx), ay = Math.abs(dy);
            if (dx > 0 && ay < t * ax) bits |= 1 << RIGHT;
            if (dx < 0 && ay < t * ax) bits |= 1 << LEFT;
            if (dy > 0 && ax < t * ay) bits |= 1 << DOWN;
            if (dy < 0 && ax < t * ay) bits |= 1 << UP;
        }
        padSet(bits);
    }

    private void padSet(int bits) {
        if (bits == padBits) return;
        if (bits != 0) performHapticFeedback(HapticFeedbackConstants.CLOCK_TICK);
        padBits = bits;
        pressed = (pressed & ~PAD_MASK) | bits;
    }

    // Buttons that need minimum hold time (action buttons that the game misses on short taps)
    private static boolean needsHold(int bit) {
        return bit == A || bit == B || bit == X || bit == Y || bit == R1 || bit == R2 || bit == R3 || bit == L1;
    }

    private void press(int bit, int pid) {
        if (bit == L2 && sprintToggle) {
            sprintOn = !sprintOn;
            performHapticFeedback(sprintOn ? HapticFeedbackConstants.LONG_PRESS : HapticFeedbackConstants.KEYBOARD_TAP);
            return;
        }
        if (bit == L1 && zoomToggle) {
            zoomOn = !zoomOn;
            return;
        }
        owner[bit] = pid;
        pressed |= 1 << bit;
        releaseAt[bit] = 0; // cancel any pending delayed release
        pressedAt[bit] = SystemClock.uptimeMillis();
    }

    // The finger is gone: a short tap stays pressed until MIN_HOLD_MS after
    // the press. Both clocks are uptimeMillis, the Handler's own, so the
    // release can never run early and leave the button stuck, and a new
    // press inside the 250 ms is not released by the old timer.
    private void release(int bit) {
        owner[bit] = -1;
        final long due = pressedAt[bit] + MIN_HOLD_MS;
        if (!needsHold(bit) || SystemClock.uptimeMillis() >= due) {
            releaseImmediate(bit);
            return;
        }
        releaseAt[bit] = due;
        ui.postAtTime(() -> {
            if (releaseAt[bit] != due) return; // pressed again, or released already
            releaseImmediate(bit);
            send();
            invalidate();
        }, due);
    }

    private void releaseImmediate(int bit) {
        owner[bit] = -1;
        pressed &= ~(1 << bit);
        releaseAt[bit] = 0;
    }

    private void releaseAll() {
        java.util.Arrays.fill(owner, -1);
        java.util.Arrays.fill(releaseAt, 0);
        pressed = 0;
        sprintOn = zoomOn = false;
        padPointer = -1; padBits = 0;
        moveStick.reset();
        lookRelease();
        send();
    }

    private void send() {
        if (!attached) return;
        int buttons = pressed & 0x7FFF;
        if (zoomOn) buttons |= 1 << L1;
        // L2 is a trigger axis, not a button: sprint goes out through l2.
        int l2Trigger = (isDown(L2) || sprintOn) ? 32767 : 0;
        int r2 = isDown(R2) ? 32767 : 0;
        int moveX = editing ? 0 : moveStick.ax, moveY = editing ? 0 : moveStick.ay;
        int rx = editing ? 0 : lookAx, ry = editing ? 0 : lookAy;
        if (editing) { buttons = 0; l2Trigger = 0; r2 = 0; }

        if (buttons == sentButtons && moveX == sentLx && moveY == sentLy
                && rx == sentRx && ry == sentRy && l2Trigger == sentL2 && r2 == sentR2) return;
        sentButtons = buttons; sentLx = moveX; sentLy = moveY;
        sentRx = rx; sentRy = ry; sentL2 = l2Trigger; sentR2 = r2;
        nativeState(buttons, moveX, moveY, rx, ry, l2Trigger, r2);
    }

    // ---- layout editor ------------------------------------------------------

    private void enterEdit() {
        releaseAll();
        editing = true;
        hidden = false;
        prefs.edit().putBoolean("hidden", false).apply();
        sel = null;
        dragPointer = -1;
        performHapticFeedback(HapticFeedbackConstants.LONG_PRESS);
        send();
        invalidate();
    }

    private void leaveEdit() {
        editing = false;
        sel = null;
        dragPointer = -1;
        performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP);
        sentButtons = -1;
        send();
        invalidate();
    }

    private Object elementAt(float x, float y) {
        for (Btn b : btns) if (!isPadArrow(b) && b.hit(x, y, 1.1f)) return b;
        if (inPad(x, y)) return PAD_EL;
        float dx = x - moveStick.homeX, dy = y - moveStick.homeY;
        if (dx * dx + dy * dy <= moveStick.radius * moveStick.radius) return MOVE_EL;
        return null;
    }

    private void editDown(int pid, float x, float y) {
        for (int i = 0; i < edBtns.length; i++)
            if (edBtns[i].hit(x, y, 1.05f)) { editAction(i); return; }
        if (dragPointer >= 0) return;
        Object el = elementAt(x, y);
        sel = el;
        if (el != null) {
            dragPointer = pid; dragX = x; dragY = y; dragMoved = false;
            performHapticFeedback(HapticFeedbackConstants.CLOCK_TICK);
        }
    }

    private void editMove(int pid, float x, float y) {
        if (pid != dragPointer || sel == null) return;
        float dx = x - dragX, dy = y - dragY;
        dragX = x; dragY = y;
        if (dx == 0f && dy == 0f) return;
        dragMoved = true;
        float w = getWidth(), h = getHeight();
        if (sel == PAD_EL) {
            padX = clamp(padX + dx, 0, w); padY = clamp(padY + dy, 0, h);
        } else if (sel == MOVE_EL) {
            moveStick.homeX = clamp(moveStick.homeX + dx, 0, w);
            moveStick.homeY = clamp(moveStick.homeY + dy, 0, h);
        } else {
            Btn b = (Btn) sel;
            b.cx = clamp(b.cx + dx, 0, w); b.cy = clamp(b.cy + dy, 0, h);
        }
        applySizes();
    }

    private void editUp(int pid) {
        if (pid != dragPointer) return;
        dragPointer = -1;
        if (dragMoved && sel != null) saveEl(sel);
    }

    private static float clamp(float v, float lo, float hi) { return Math.max(lo, Math.min(hi, v)); }

    private void scaleEl(Object el, float k) {
        if (el == PAD_EL) padS = clamp(padS * k, 0.5f, 2.2f);
        else if (el == MOVE_EL) moveStick.s = clamp(moveStick.s * k, 0.5f, 2.2f);
        else { Btn b = (Btn) el; b.s = clamp(b.s * k, 0.5f, 2.2f); }
        saveEl(el);
    }

    private void editAction(int i) {
        performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP);
        SharedPreferences.Editor ed = prefs.edit();
        switch (i) {
            case E_SIZE_DN:
            case E_SIZE_UP: {
                float k = i == E_SIZE_UP ? 1.1f : 1f / 1.1f;
                if (sel != null) scaleEl(sel, k);
                else for (Object el : elements()) scaleEl(el, k);
                break;
            }
            case E_OPA_DN: opacity = Math.max(0x18, opacity - 0x12); ed.putInt("opacity", opacity); break;
            case E_OPA_UP: opacity = Math.min(0xC0, opacity + 0x12); ed.putInt("opacity", opacity); break;
            case E_AIM_DN: lookSens = clamp(lookSens / 1.15f, 0.3f, 3f); ed.putFloat("lookSens", lookSens); break;
            case E_AIM_UP: lookSens = clamp(lookSens * 1.15f, 0.3f, 3f); ed.putFloat("lookSens", lookSens); break;
            case E_ZOOM: zoomToggle = !zoomToggle; ed.putBoolean("zoomToggle", zoomToggle); break;
            case E_RUN: sprintToggle = !sprintToggle; ed.putBoolean("sprintToggle", sprintToggle); break;
            case E_RESET: {
                for (String k : prefs.getAll().keySet()) if (k.startsWith("L_")) ed.remove(k);
                ed.remove("opacity").remove("lookSens").remove("zoomToggle").remove("sprintToggle");
                ed.apply();
                ed = null;
                opacity = 0x54; lookSens = 1f; zoomToggle = sprintToggle = true;
                sel = null;
                defaultLayout(getWidth(), getHeight());
                break;
            }
            default: leaveEdit(); break;
        }
        if (ed != null) ed.apply();
        applySizes();
        invalidate();
    }
}
