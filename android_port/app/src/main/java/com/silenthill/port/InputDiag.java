package com.silenthill.port;

import android.app.Activity;
import android.graphics.Color;
import android.graphics.Typeface;
import android.hardware.input.InputManager;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;
import android.util.SparseArray;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.ViewGroup;
import android.widget.TextView;

import org.libsdl.app.SDLControllerManager;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.OutputStreamWriter;
import java.io.Writer;
import java.util.ArrayDeque;
import java.util.List;

/**
 * Arcade cabinet input diagnostics: every input device Android knows about, and
 * every key and axis event with the device it came from.
 *
 * This is what decides how two players can be bound on an Arcade1Up panel. Its
 * sticks and buttons may arrive as one keyboard-like device, as two, or as
 * gamepads, and SDL only keeps the device identity for the ones it classes as
 * joysticks: key events from anything else reach native code as bare key codes
 * (SDLActivity.handleKeyEvent). So the raw view has to be captured here, before
 * SDL sees it. pc_input_diag.c records SDL's side of the same events.
 *
 * Written to input_diag.log in the data root and shown on screen. Off unless
 * config.cfg says input_diag = 1: the cabinet's panel map is known now.
 */
final class InputDiag implements InputManager.InputDeviceListener {

    private static final String TAG = "SHInput";
    static final String CONFIG_KEY = "input_diag";
    private static final int SHOWN_EVENTS = 14;

    private final Activity act;
    private final long start = SystemClock.uptimeMillis();
    private Writer log;
    private TextView overlay;
    private final ArrayDeque<String> recent = new ArrayDeque<String>();
    private final SparseArray<float[]> lastAxes = new SparseArray<float[]>();

    private InputDiag(Activity act) {
        this.act = act;
    }

    static boolean enabled(File root) {
        String v = AppUpdate.readKey(new File(root, "config.cfg"), CONFIG_KEY);
        return v != null && v.trim().equals("1");
    }

    /** Null when input_diag is off. Call before SDL starts; attach() after. */
    static InputDiag start(Activity act, File root) {
        if (root == null || !enabled(root)) {
            return null;
        }
        InputDiag d = new InputDiag(act);
        try {
            d.log = new OutputStreamWriter(new FileOutputStream(new File(root, "input_diag.log")), "UTF-8");
        } catch (IOException e) {
            Log.w(TAG, "input_diag.log: " + e.getMessage());
        }
        d.line("device " + Build.MANUFACTURER + " " + Build.MODEL + " (" + Build.DEVICE + ", board "
               + Build.BOARD + ", hardware " + Build.HARDWARE + "), Android " + Build.VERSION.RELEASE
               + " API " + Build.VERSION.SDK_INT);
        d.census("startup");

        InputManager im = (InputManager) act.getSystemService(Activity.INPUT_SERVICE);
        if (im != null) {
            im.registerInputDeviceListener(d, new Handler(Looper.getMainLooper()));
        }
        return d;
    }

    /** The on-screen view, over SDL's surface. Touches pass through it. */
    void attach(ViewGroup layout) {
        if (layout == null) {
            return;
        }
        overlay = new TextView(act);
        overlay.setTypeface(Typeface.MONOSPACE);
        overlay.setTextSize(10);
        overlay.setTextColor(Color.rgb(200, 255, 200));
        overlay.setBackgroundColor(Color.argb(170, 0, 0, 0));
        int pad = (int) (6 * act.getResources().getDisplayMetrics().density);
        overlay.setPadding(pad, pad, pad, pad);
        overlay.setFocusable(false);
        overlay.setClickable(false);
        /* SDL's layout is a RelativeLayout, whose default place is top left. */
        layout.addView(overlay, new ViewGroup.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        refresh();
    }

    // ------------------------------------------------------------------------
    // Events (UI thread, before SDL)

    void onKey(KeyEvent e) {
        if (e.getRepeatCount() > 0) {
            return;
        }
        String act = e.getAction() == KeyEvent.ACTION_DOWN ? "down"
                   : e.getAction() == KeyEvent.ACTION_UP ? "up  " : "act" + e.getAction();
        event("KEY " + act + " " + dev(e.getDeviceId()) + " "
              + KeyEvent.keyCodeToString(e.getKeyCode()) + "(" + e.getKeyCode() + ")"
              + " scan=" + e.getScanCode() + " src=" + sources(e.getSource()));
    }

    void onMotion(MotionEvent e) {
        int src = e.getSource();
        if ((src & InputDevice.SOURCE_CLASS_JOYSTICK) == 0
            && (src & InputDevice.SOURCE_DPAD) != InputDevice.SOURCE_DPAD) {
            return;
        }
        InputDevice d = InputDevice.getDevice(e.getDeviceId());
        if (d == null) {
            return;
        }

        List<InputDevice.MotionRange> ranges = d.getMotionRanges();
        float[] last = lastAxes.get(e.getDeviceId());
        if (last == null) {
            last = new float[64];
            lastAxes.put(e.getDeviceId(), last);
        }

        /* Only crossings of half deflection, per axis: an analog stick would
         * otherwise flood the log, and an arcade stick is digital anyway. */
        StringBuilder sb = new StringBuilder();
        for (InputDevice.MotionRange r : ranges) {
            int axis = r.getAxis();
            if (axis >= last.length) continue;
            float v = e.getAxisValue(axis);
            float zone = v > 0.5f ? 1 : v < -0.5f ? -1 : 0;
            if (zone != last[axis]) {
                last[axis] = zone;
                sb.append(' ').append(MotionEvent.axisToString(axis)).append('=')
                  .append(String.format(java.util.Locale.ROOT, "%.2f", v));
            }
        }
        if (sb.length() > 0) {
            event("AXIS " + dev(e.getDeviceId()) + sb);
        }
    }

    @Override public void onInputDeviceAdded(int id)   { census("added #" + id); }
    @Override public void onInputDeviceRemoved(int id) { census("removed #" + id); }
    @Override public void onInputDeviceChanged(int id) { census("changed #" + id); }

    // ------------------------------------------------------------------------

    private void census(String why) {
        line("---- devices (" + why + ") ----");
        for (int id : InputDevice.getDeviceIds()) {
            InputDevice d = InputDevice.getDevice(id);
            if (d == null) continue;

            StringBuilder sb = new StringBuilder();
            sb.append('#').append(id).append(" '").append(d.getName()).append('\'')
              .append(String.format(java.util.Locale.ROOT, " vid=%04x pid=%04x",
                                    d.getVendorId(), d.getProductId()))
              .append(" src=").append(sources(d.getSources()))
              .append(" kbd=").append(d.getKeyboardType() == InputDevice.KEYBOARD_TYPE_ALPHABETIC ? "alpha"
                                    : d.getKeyboardType() == InputDevice.KEYBOARD_TYPE_NON_ALPHABETIC ? "keys" : "none")
              .append(" ctrlNum=").append(d.getControllerNumber())
              .append(" virtual=").append(d.isVirtual() ? 1 : 0)
              .append(" sdlJoystick=").append(SDLControllerManager.isDeviceSDLJoystick(id) ? 1 : 0)
              .append(" desc=").append(d.getDescriptor());
            line(sb.toString());

            StringBuilder axes = new StringBuilder();
            for (InputDevice.MotionRange r : d.getMotionRanges()) {
                axes.append(' ').append(MotionEvent.axisToString(r.getAxis()))
                    .append(String.format(java.util.Locale.ROOT, "[%.0f..%.0f]", r.getMin(), r.getMax()));
            }
            if (axes.length() > 0) line("    axes:" + axes);

            if (d.getKeyboardType() != InputDevice.KEYBOARD_TYPE_ALPHABETIC) {
                StringBuilder keys = new StringBuilder();
                boolean[] has = d.hasKeys(PROBE_KEYS);
                for (int i = 0; i < PROBE_KEYS.length; i++) {
                    if (has[i]) keys.append(' ').append(KeyEvent.keyCodeToString(PROBE_KEYS[i]).replace("KEYCODE_", ""));
                }
                if (keys.length() > 0) line("    keys:" + keys);
            }
        }
        refresh();
    }

    /** What a pad, a panel encoder or a remote might claim. Alphabetic keyboards say yes to all. */
    private static final int[] PROBE_KEYS = {
        KeyEvent.KEYCODE_DPAD_UP, KeyEvent.KEYCODE_DPAD_DOWN, KeyEvent.KEYCODE_DPAD_LEFT,
        KeyEvent.KEYCODE_DPAD_RIGHT, KeyEvent.KEYCODE_DPAD_CENTER,
        KeyEvent.KEYCODE_BUTTON_A, KeyEvent.KEYCODE_BUTTON_B, KeyEvent.KEYCODE_BUTTON_C,
        KeyEvent.KEYCODE_BUTTON_X, KeyEvent.KEYCODE_BUTTON_Y, KeyEvent.KEYCODE_BUTTON_Z,
        KeyEvent.KEYCODE_BUTTON_L1, KeyEvent.KEYCODE_BUTTON_R1, KeyEvent.KEYCODE_BUTTON_L2,
        KeyEvent.KEYCODE_BUTTON_R2, KeyEvent.KEYCODE_BUTTON_THUMBL, KeyEvent.KEYCODE_BUTTON_THUMBR,
        KeyEvent.KEYCODE_BUTTON_START, KeyEvent.KEYCODE_BUTTON_SELECT, KeyEvent.KEYCODE_BUTTON_MODE,
        KeyEvent.KEYCODE_BUTTON_1, KeyEvent.KEYCODE_BUTTON_2, KeyEvent.KEYCODE_BUTTON_3,
        KeyEvent.KEYCODE_BUTTON_4, KeyEvent.KEYCODE_BUTTON_5, KeyEvent.KEYCODE_BUTTON_6,
        KeyEvent.KEYCODE_BUTTON_7, KeyEvent.KEYCODE_BUTTON_8, KeyEvent.KEYCODE_BUTTON_9,
        KeyEvent.KEYCODE_BUTTON_10, KeyEvent.KEYCODE_BUTTON_11, KeyEvent.KEYCODE_BUTTON_12,
        KeyEvent.KEYCODE_BUTTON_13, KeyEvent.KEYCODE_BUTTON_14, KeyEvent.KEYCODE_BUTTON_15,
        KeyEvent.KEYCODE_BUTTON_16, KeyEvent.KEYCODE_ENTER, KeyEvent.KEYCODE_SPACE,
        KeyEvent.KEYCODE_ESCAPE, KeyEvent.KEYCODE_BACK, KeyEvent.KEYCODE_MENU,
        KeyEvent.KEYCODE_HOME, KeyEvent.KEYCODE_VOLUME_UP, KeyEvent.KEYCODE_VOLUME_DOWN,
        KeyEvent.KEYCODE_1, KeyEvent.KEYCODE_2, KeyEvent.KEYCODE_5, KeyEvent.KEYCODE_6,
    };

    private String dev(int id) {
        InputDevice d = InputDevice.getDevice(id);
        return "#" + id + (d != null ? "'" + d.getName() + "'" : "");
    }

    private static String sources(int s) {
        StringBuilder sb = new StringBuilder();
        if ((s & InputDevice.SOURCE_KEYBOARD) == InputDevice.SOURCE_KEYBOARD) sb.append("KEYBOARD|");
        if ((s & InputDevice.SOURCE_DPAD) == InputDevice.SOURCE_DPAD)         sb.append("DPAD|");
        if ((s & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD)   sb.append("GAMEPAD|");
        if ((s & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK) sb.append("JOYSTICK|");
        if ((s & InputDevice.SOURCE_TOUCHSCREEN) == InputDevice.SOURCE_TOUCHSCREEN) sb.append("TOUCH|");
        if ((s & InputDevice.SOURCE_MOUSE) == InputDevice.SOURCE_MOUSE)       sb.append("MOUSE|");
        if (sb.length() == 0) return String.format(java.util.Locale.ROOT, "0x%x", s);
        sb.setLength(sb.length() - 1);
        return sb.toString();
    }

    private void event(String text) {
        line(text);
        recent.addLast(text);
        while (recent.size() > SHOWN_EVENTS) recent.removeFirst();
        refresh();
    }

    private void line(String text) {
        Log.i(TAG, text);
        if (log == null) return;
        try {
            log.write(String.format(java.util.Locale.ROOT, "%8.3f %s\n",
                                    (SystemClock.uptimeMillis() - start) / 1000.0, text));
            log.flush();
        } catch (IOException e) {
            log = null;
        }
    }

    private void refresh() {
        if (overlay == null) return;
        StringBuilder sb = new StringBuilder("INPUT DIAGNOSTICS  (input_diag = 1 in config.cfg shows this)\n");
        for (int id : InputDevice.getDeviceIds()) {
            InputDevice d = InputDevice.getDevice(id);
            if (d == null || d.isVirtual()) continue;
            int s = d.getSources();
            if ((s & (InputDevice.SOURCE_KEYBOARD | InputDevice.SOURCE_CLASS_JOYSTICK)) == 0) continue;
            sb.append(String.format(java.util.Locale.ROOT, "#%d %s %04x:%04x %s%s\n", id, d.getName(),
                                    d.getVendorId(), d.getProductId(), sources(s),
                                    SDLControllerManager.isDeviceSDLJoystick(id) ? " [SDL joystick]" : ""));
        }
        sb.append("--\n");
        for (String r : recent) sb.append(r).append('\n');
        overlay.setText(sb);
    }
}
