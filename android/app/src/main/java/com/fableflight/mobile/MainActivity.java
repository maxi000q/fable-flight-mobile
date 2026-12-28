package com.fableflight.mobile;

import android.annotation.SuppressLint;
import android.app.Activity;
import android.app.ActivityManager;
import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Typeface;
import android.opengl.GLSurfaceView;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.speech.tts.TextToSpeech;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.zip.GZIPInputStream;

import javax.microedition.khronos.egl.EGL10;
import javax.microedition.khronos.egl.EGLConfig;
import javax.microedition.khronos.egl.EGLDisplay;
import javax.microedition.khronos.opengles.GL10;

/**
 * FableFlight mobile — an open-world flight simulator of the real Earth.
 * The Java layer owns the menus, the HUD, the touch controls, live METAR
 * weather and ATC speech (Android TTS); the C++ engine owns the flight
 * physics, the world and the GLES3 renderer.
 */
public class MainActivity extends Activity implements TextToSpeech.OnInitListener {
    static final String TAG = "FableFlight";

    GLSurfaceView gl;
    HudView hud;
    SharedPreferences prefs;
    TextToSpeech tts;
    boolean ttsReady = false;
    ExecutorService net = Executors.newSingleThreadExecutor();
    Handler ui = new Handler(Looper.getMainLooper());

    // flight state mirror (from nativeState())
    double ias, tas, alt, agl, vs, hdg, gLoad, mach, fuelFrac, stall, gear, flaps,
           onGround, damage, n1, throttle, lat, lon, aptDist, aptBrg;
    int engineOn, paused;

    // touch control values
    double tPitch, tRoll, tYaw, tThrottle;
    long lastHudUpdate;
    String aptInfo = "";
    String qualityNote = "";

    // ---------------------------------------------------------------- lifecycle
    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        prefs = getSharedPreferences("fable", MODE_PRIVATE);
        tts = new TextToSpeech(this, this);

        // First launch: the quality picker. Six levels, from a phone that can
        // barely run a browser to one that gives the PC feel.
        if (!prefs.contains("quality")) {
            setContentView(buildQualityPicker());
            return;
        }

        startFlight(prefs.getInt("aircraft", 0));
    }

    void startFlight(int acIndex) {
        // The engine's renderer needs OpenGL ES 3.0. A device without it gets
        // a clear message instead of a surface that can never be built.
        try {
            int glEs = ((ActivityManager) getSystemService(Context.ACTIVITY_SERVICE))
                    .getDeviceConfigurationInfo().reqGlEsVersion;
            if (glEs < 0x00030000) {
                setContentView(buildFatalError("This device does not support OpenGL ES 3.0, "
                        + "which Fable Flight's renderer needs. The menus and the quality "
                        + "picker run, but the flight itself cannot draw."));
                return;
            }
        } catch (Exception ignored) { }
        gl = new GLSurfaceView(this);
        gl.setEGLContextClientVersion(3);
        // A forgiving config chooser (pickConfig below): the exact
        // 8/8/8 + 24-bit-depth request has no match on a few phones, and the
        // stock chooser then fails to build a surface — a black screen.
        gl.setEGLConfigChooser(this::pickConfig);
        // Keep the GL context across a pause: returning to the game resumes
        // the flight where it was instead of respawning on the runway.
        gl.setPreserveEGLContextOnPause(true);
        gl.setRenderer(new Renderer(acIndex));
        gl.setRenderMode(GLSurfaceView.RENDERMODE_CONTINUOUSLY);

        hud = new HudView(this);
        hud.setLayoutParams(new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        FrameLayout root = new FrameLayout(this);
        root.addView(gl);
        root.addView(hud);
        // the action bar rides on top of the HUD overlay, so its buttons take
        // their own touches and the rest of the screen stays stick and throttle
        root.addView(buildActionBar());
        setContentView(root);
    }

    // ---------------------------------------------------------------- action bar
    // What the desktop game binds to keys — engine, gear, flaps, brakes,
    // camera, pause — as a compact strip of buttons along the bottom edge,
    // each one a GlBridge.action to the native engine. The strip overlays
    // the HUD view, so its touches never reach the stick or throttle.
    View buildActionBar() {
        String[] labels = {"ENGINE", "GEAR", "FLAPS+", "FLAPS-", "BRAKES", "BOOST", "CAM", "PAUSE"};
        int[] actions = {7, 0, 1, 2, 3, 8, 9, 10};
        LinearLayout bar = new LinearLayout(this);
        bar.setOrientation(LinearLayout.HORIZONTAL);
        bar.setBackgroundColor(0xC00F131A);
        bar.setGravity(android.view.Gravity.CENTER);
        int h = (int) (48 * getResources().getDisplayMetrics().density);
        FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, h, android.view.Gravity.BOTTOM);
        bar.setLayoutParams(lp);
        for (int i = 0; i < labels.length; i++) {
            final int a = actions[i];
            final String label = labels[i];
            Button b = new Button(this);
            LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(0,
                    ViewGroup.LayoutParams.MATCH_PARENT, 1f);
            blp.setMargins(2, 6, 2, 6);
            b.setLayoutParams(blp);
            b.setText(labels[i]);
            b.setTextColor(0xFFE8ECF2);
            b.setTextSize(12);
            b.setPadding(4, 4, 4, 4);
            b.setBackgroundColor(0xFF1C222C);
            b.setOnClickListener(v -> {
                GlBridge.action(a);
                String msg = GlBridge.message();
                Toast.makeText(this, msg.isEmpty() ? label : msg,
                        Toast.LENGTH_SHORT).show();
            });
            bar.addView(b);
        }
        return bar;
    }

    @Override
    protected void onResume() { super.onResume(); if (gl != null) gl.onResume(); }
    @Override
    protected void onPause() { super.onPause(); if (gl != null) gl.onPause(); }
    @Override
    protected void onDestroy() { super.onDestroy(); if (tts != null) tts.shutdown(); }

    // ---------------------------------------------------------------- quality picker
    // The six levels, potato to tank. The names and notes mirror the engine's
    // QSET table (fable_engine.hpp), which sets resolution, shadows, clouds,
    // traffic, terrain LOD and the fps cap per level.
    static final String[] QUALITY_NAMES = {
        "Potato", "Very Low", "Low", "Medium", "High", "Ultra"
    };
    static final String[] QUALITY_NOTES = {
        "For the weakest phones. 40% resolution, flat shading, no shadows or clouds, no traffic, 30 fps cap. Blurry, but it flies.",
        "For old phones. 50% resolution, no shadows, billboard clouds, 2 AI aircraft around you.",
        "For mainstream phones. 60% resolution, coarse shadows, quick clouds, light traffic.",
        "For fast phones. 75% resolution, shadows, layered clouds, full traffic, sea shimmer.",
        "For flagship phones. 100% resolution, shadows, storm clouds, contrails, birds, full detail.",
        "For gaming phones. 125% render scale and everything drawn further out — the PC feel. Needs a tank of a phone."
    };

    View buildQualityPicker() {
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setBackgroundColor(0xFF0F131A);
        box.setPadding(0, 90, 0, 0);

        TextView title = new TextView(this);
        title.setText("FABLE FLIGHT");
        title.setTextColor(0xFFF5C518);
        title.setTextSize(38);
        title.setTypeface(Typeface.create("sans-serif-condensed", Typeface.BOLD));
        title.setPadding(28, 0, 0, 4);
        box.addView(title);

        TextView sub = new TextView(this);
        sub.setText("Choose your quality on first launch.\nYou can change it any time in Settings.");
        sub.setTextColor(0xFF929CAB);
        sub.setTextSize(14);
        sub.setPadding(30, 0, 0, 24);
        box.addView(sub);

        for (int i = 0; i < 6; i++) {
            final int q = i;
            Button b = new Button(this);
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            lp.setMargins(24, 10, 24, 10);
            b.setLayoutParams(lp);
            b.setText(QUALITY_NAMES[i]);
            b.setTextColor(0xFFE8ECF2);
            b.setTextSize(18);
            b.setBackgroundColor(0xFF1C222C);
            b.setPadding(28, 20, 28, 20);
            final String note = QUALITY_NOTES[i];
            b.setOnClickListener(v -> {
                prefs.edit().putInt("quality", q).apply();
                Toast.makeText(this, "Quality: " + QUALITY_NAMES[q], Toast.LENGTH_SHORT).show();
                // next: pick an aircraft
                setContentView(buildAircraftPicker());
            });
            box.addView(b);

            TextView n = new TextView(this);
            n.setText(note);
            n.setTextColor(0xFF76808F);
            n.setTextSize(12);
            n.setPadding(38, 0, 0, 6);
            n.setMaxLines(3);
            box.addView(n);
        }

        ScrollView sc = new ScrollView(this);
        sc.addView(box);
        return sc;
    }

    // ---------------------------------------------------------------- aircraft picker
    // the 19 aircraft, from src/aircraft/*/mod.rs (the same names and
    // blurbs the desktop game shows; the native side holds the numbers)
    static final String[][] AIRCRAFT = {
        {"Cessna 172RG", "Four-seat single, 180 hp, retractable gear. Forgiving and slow: 125 kt flat out."},
        {"Robin DR 400/180", "French four-seat wooden tourer and glider tug, 180 hp, fixed gear."},
        {"Piper PA-28-181 Archer III", "Four-seat low-wing tourer and trainer, 180 hp, fixed gear."},
        {"Beechcraft A36 Bonanza", "Six-seat single, 300 hp, retractable gear. 170 kt cruise."},
        {"Boeing 747-400", "Four-engine wide-body airliner, 290 t. Mach 0.85 cruise, 150 kt approach."},
        {"Lockheed C-130H Hercules", "Four-engine turboprop military transport, 70 t. 280 kt cruise."},
        {"F/A-18C Hornet", "Twin-engine carrier fighter, 15.5 t. Afterburner, 135 kt approach."},
        {"F-4E Phantom II", "Twin-engine two-seat fighter, 17 t. Afterburner, 150 kt approach."},
        {"F-22A Raptor", "Twin-engine stealth fighter, 25 t. Afterburner, 145 kt approach."},
        {"B-2A Spirit", "Four-engine flying-wing stealth bomber, 110 t. 145 kt approach."},
        {"SpaceX Starship", "Two-stage rocket, 121 m and 5,000 t on the pad. Throttle up to lift off."},
        {"Concorde", "Four-engine supersonic airliner, 137 t. Mach 2 at 55,000 ft with reheat."},
        {"SR-71A Blackbird", "Two-seat Mach 3 reconnaissance aircraft, 50 t. Cruises in afterburner."},
        {"X-15", "Rocket research aircraft, 15 t, dropped from a B-52. 85 s of propellant."},
        {"Gulfstream G650", "Twin-engine long-range business jet, 36 t. Mach 0.90 cruise."},
        {"Airbus A350-900", "Long-range twin-aisle airliner, 220 t. Mach 0.85 cruise, 140 kt approach."},
        {"Airbus A320neo", "Short-haul single-aisle airliner, 70 t. Mach 0.78 cruise, 135 kt approach."},
        {"Airbus A380-800", "Double-deck four-engine airliner, 450 t. Mach 0.85 cruise, 150 kt approach."},
        {"Airbus H145", "Light twin-engine helicopter: five-bladed rotor, Fenestron. The throttle is the collective."},
    };

    View buildAircraftPicker() {
        List<String[]> list = new ArrayList<>();
        for (String[] a : AIRCRAFT) list.add(a);
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setBackgroundColor(0xFF0F131A);
        box.setPadding(0, 60, 0, 0);

        TextView title = new TextView(this);
        title.setText("AIRCRAFT");
        title.setTextColor(0xFFF5C518);
        title.setTextSize(30);
        title.setTypeface(Typeface.create("sans-serif-condensed", Typeface.BOLD));
        title.setPadding(28, 0, 0, 14);
        box.addView(title);

        for (int i = 0; i < list.size(); i++) {
            final int idx = i;
            String[] a = list.get(i);
            Button b = new Button(this);
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            lp.setMargins(24, 6, 24, 6);
            b.setLayoutParams(lp);
            b.setText(a[0]);
            b.setTextColor(0xFFE8ECF2);
            b.setTextSize(16);
            b.setBackgroundColor(0xFF1C222C);
            b.setPadding(24, 16, 24, 16);
            b.setOnClickListener(v -> {
                prefs.edit().putInt("aircraft", idx).apply();
                startFlight(idx);
            });
            box.addView(b);

            TextView blurb = new TextView(this);
            blurb.setText(a[1]);
            blurb.setTextColor(0xFF929CAB);
            blurb.setTextSize(12);
            blurb.setPadding(38, 0, 0, 4);
            blurb.setMaxLines(3);
            box.addView(blurb);
        }

        ScrollView sc = new ScrollView(this);
        sc.addView(box);
        return sc;
    }

    // ---------------------------------------------------------------- EGL config
    // Best-fit EGL config for the surface: take every config the display
    // offers and score them — prefer 8-bit colour, a 24-bit depth and the
    // GLES3 renderable bit — rather than demanding the exact 8/8/8 + depth-24
    // match the stock chooser asks for, which a few phones simply don't have
    // (and the game then never gets a surface: a black screen). 0x04 is the
    // GLES2 renderable bit, 0x40 the GLES3 bit.
    EGLConfig pickConfig(EGL10 egl, EGLDisplay dpy) {
        int[] count = new int[1];
        if (!egl.eglGetConfigs(dpy, null, 0, count) || count[0] == 0) return null;
        EGLConfig[] configs = new EGLConfig[count[0]];
        egl.eglGetConfigs(dpy, configs, count[0], count);
        EGLConfig best = null;
        int bestScore = -1;
        for (EGLConfig c : configs) {
            int renderable = attr(egl, dpy, c, EGL10.EGL_RENDERABLE_TYPE);
            if ((renderable & 0x04) == 0) continue;   // not renderable by GLES
            int depth = attr(egl, dpy, c, EGL10.EGL_DEPTH_SIZE);
            if (depth < 16) continue;                 // the engine depth-tests
            int r = attr(egl, dpy, c, EGL10.EGL_RED_SIZE);
            int g = attr(egl, dpy, c, EGL10.EGL_GREEN_SIZE);
            int b = attr(egl, dpy, c, EGL10.EGL_BLUE_SIZE);
            int a = attr(egl, dpy, c, EGL10.EGL_ALPHA_SIZE);
            int score = (r >= 8 && g >= 8 && b >= 8 ? 2 : 0) + (a >= 8 ? 1 : 0)
                    + (depth >= 24 ? 2 : 0) + ((renderable & 0x40) != 0 ? 4 : 0);
            if (score > bestScore) { bestScore = score; best = c; }
        }
        return best != null ? best : configs[0];
    }

    static int attr(EGL10 egl, EGLDisplay dpy, EGLConfig c, int name) {
        int[] out = new int[1];
        return egl.eglGetConfigAttrib(dpy, c, name, out) ? out[0] : 0;
    }

    // ---------------------------------------------------------------- failure screens
    // Both are English and styled like the pickers: what failed, why, and
    // what to try. They should be unreachable now — the four-ABI, 16 KB
    // aligned build loads on every device — but if a device ever refuses,
    // it gets an explanation instead of a black screen.
    void showEngineFailure() {
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setBackgroundColor(0xFF0F131A);
        box.setPadding(28, 90, 28, 0);

        TextView title = new TextView(this);
        title.setText("THE ENGINE COULD NOT START");
        title.setTextColor(0xFFFF7A5C);
        title.setTextSize(26);
        title.setTypeface(Typeface.create("sans-serif-condensed", Typeface.BOLD));
        title.setPadding(0, 0, 0, 14);
        box.addView(title);

        TextView reason = new TextView(this);
        reason.setText("The native engine failed to load on this device.\n\n"
                + GlBridge.loadError() + "\n\nPick your quality again to retry.");
        reason.setTextColor(0xFF929CAB);
        reason.setTextSize(14);
        reason.setPadding(0, 0, 0, 24);
        box.addView(reason);

        Button retry = new Button(this);
        retry.setText("Back to the quality picker");
        retry.setTextColor(0xFFE8ECF2);
        retry.setTextSize(16);
        retry.setBackgroundColor(0xFF1C222C);
        retry.setPadding(24, 16, 24, 16);
        retry.setOnClickListener(v -> {
            prefs.edit().remove("quality").apply();
            setContentView(buildQualityPicker());
        });
        box.addView(retry);

        ScrollView sc = new ScrollView(this);
        sc.addView(box);
        setContentView(sc);
    }

    View buildFatalError(String message) {
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setBackgroundColor(0xFF0F131A);
        box.setPadding(28, 90, 28, 0);
        TextView title = new TextView(this);
        title.setText("FABLE FLIGHT");
        title.setTextColor(0xFFF5C518);
        title.setTextSize(38);
        title.setTypeface(Typeface.create("sans-serif-condensed", Typeface.BOLD));
        title.setPadding(0, 0, 0, 4);
        box.addView(title);
        TextView body = new TextView(this);
        body.setText(message);
        body.setTextColor(0xFF929CAB);
        body.setTextSize(14);
        body.setPadding(0, 0, 0, 24);
        box.addView(body);
        ScrollView sc = new ScrollView(this);
        sc.addView(box);
        return sc;
    }

    // ---------------------------------------------------------------- renderer
    class Renderer implements GLSurfaceView.Renderer {
        final int ac;
        long last;
        Renderer(int ac) { this.ac = ac; }

        @Override public void onSurfaceCreated(GL10 unused, EGLConfig cfg) {
            if (!GlBridge.init(ac)) {
                // native side failed to load: explain on a screen, not a
                // toast over a black surface
                ui.post(() -> showEngineFailure());
                return;
            }
            GlBridge.setQuality(prefs.getInt("quality", 2));
            // spawn on the runway at KSFO (or wherever the player last was):
            // wheels on the ground, engine off, brakes set — never a mid-air drop
            double la = Double.longBitsToDouble(prefs.getLong("lat", Double.doubleToRawLongBits(37.6188)));
            double lo = Double.longBitsToDouble(prefs.getLong("lon", Double.doubleToRawLongBits(-122.3709)));
            double hd = Double.longBitsToDouble(prefs.getLong("hdg", Double.doubleToRawLongBits(70.0)));
            GlBridge.spawnAt(la, lo, hd, 2.0);      // 2 m over the terrain: on the wheels
            GlBridge.setControls(0, 0, 0, 0);
            fetchMetar(la, lo);
            loadAirports();
            atcSay("Fable flight. Welcome aboard.");
        }

        @Override public void onSurfaceChanged(GL10 unused, int w, int h) {
            GlBridge.resize(w, h);
        }

        @Override public void onDrawFrame(GL10 unused) {
            long now = System.nanoTime();
            double dt = last == 0 ? 0.016 : (now - last) / 1e9;
            last = now;
            dt = Math.min(dt, 0.05);   // clamp after a pause
            GlBridge.setControls(tPitch, tRoll, tYaw, tThrottle);
            GlBridge.render(dt);
            if (now - lastHudUpdate > 100_000_000L) {
                lastHudUpdate = now;
                readState();
                ui.post(() -> { if (hud != null) hud.invalidate(); });
            }
        }
    }

    void readState() {
        double[] s = GlBridge.state();
        if (s == null || s.length < 28) return;
        ias = s[0]; tas = s[1]; alt = s[2]; agl = s[3]; vs = s[4]; hdg = s[5];
        gLoad = s[8]; mach = s[9]; fuelFrac = s[11]; stall = s[12];
        gear = s[13]; flaps = s[14]; onGround = s[15]; damage = s[16];
        n1 = s[17]; engineOn = (int) s[18]; throttle = s[19];
        lat = s[20]; lon = s[21]; aptDist = s[22]; aptBrg = s[23];
        paused = (int) s[24];
        // remember where the player is
        prefs.edit().putLong("lat", Double.doubleToRawLongBits(lat))
                   .putLong("lon", Double.doubleToRawLongBits(lon)).apply();
    }

    // ---------------------------------------------------------------- HUD overlay
    class HudView extends View {
        final Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
        final Paint bg = new Paint();
        HudView(Context c) {
            super(c);
            bg.setColor(0xE6111318);
            setClickable(true);
        }

        @SuppressLint("ClickableViewAccessibility")
        @Override public boolean onTouchEvent(MotionEvent e) {
            // touch controls: left half = virtual stick (pitch/roll), right half = throttle strip
            int w = getWidth(), h = getHeight();
            float x = e.getX(), y = e.getY();
            if (w / 2.0 > x) {
                // stick: -1..1 from the centre
                tPitch = clamp((y - h / 2.0) / (h / 3.0), -1, 1);   // down = pull
                tRoll = clamp((x - w / 4.0) / (w / 6.0), -1, 1);
            } else {
                // throttle: top of the right strip is full
                tThrottle = clamp(1.0 - y / (double) h, 0, 1);
            }
            if (e.getAction() == MotionEvent.ACTION_UP) { tPitch = 0; tRoll = 0; }
            return true;
        }

        @Override protected void onDraw(Canvas c) {
            int w = getWidth(), h = getHeight();
            // IAS / ALT / HDG / VS block, top-left
            p.setTypeface(Typeface.MONOSPACE);
            p.setColor(0xFFFFFFFF);
            p.setTextSize(46);
            drawBox(c, 12, 24, w * 0.62f, 210);
            c.drawText(String.format(Locale.US, "IAS  %3d kt", (int) (ias / 0.5144444)), 24, 62, p);
            c.drawText(String.format(Locale.US, "ALT %5.0f ft", alt * 3.28084), 24, 112, p);
            c.drawText(String.format(Locale.US, "HDG  %03d°", (int) hdg), 24, 162, p);
            c.drawText(String.format(Locale.US, "VS  %+4.0f fpm", vs * 196.85), 24, 210, p);

            // engine / fuel, top-right
            p.setColor(0xFFFFFFFF);
            drawBox(c, w - 330, 24, 320, 150);
            c.drawText(String.format(Locale.US, "N1 %3.0f%%", n1 * 100), w - 318, 62, p);
            c.drawText(String.format(Locale.US, "FUEL %2.0f%%", fuelFrac * 100), w - 318, 112, p);
            c.drawText(String.format(Locale.US, "G  %+.1f", gLoad), w - 318, 150, p);

            // nearest airport, bottom-left
            p.setColor(0xFF84B8FF);
            p.setTextSize(34);
            if (!aptInfo.isEmpty()) c.drawText(aptInfo, 16, h - 120, p);
            p.setColor(0xFF929CAB);
            c.drawText(String.format(Locale.US, "%.4f, %.4f  %s", lat, lon,
                    onGround > 0.5 ? "ON GROUND" : String.format(Locale.US, "AGL %.0f ft", agl * 3.28084)), 16, h - 70, p);

            // warnings
            p.setColor(0xFFFF7A5C);
            p.setTextSize(48);
            if (stall > 0.3) c.drawText("STALL", w / 2f - 70, h / 2f - 200, p);
            if (damage > 0.05) c.drawText(String.format(Locale.US, "DAMAGE %d%%", (int) (damage * 100)), w / 2f - 100, h / 2f + 200, p);
            if (paused > 0.5) { p.setColor(0xFFF5C518); c.drawText("PAUSED", w / 2f - 90, 90, p); }

            // touch hint
            p.setColor(0x7F76808F);
            p.setTextSize(24);
            c.drawText("left half: stick (pitch/roll)   right half: throttle strip", 16, h - 20, p);
        }

        void drawBox(Canvas c, float x, float y, float w, float h) {
            bg.setAlpha(0x88);
            c.drawRect(x, y, x + w, y + h, bg);
            bg.setAlpha(255);
        }
    }

    // ---------------------------------------------------------------- ATC speech
    // The desktop game's ATC speaks with Kokoro ONNX voices and hears a real
    // microphone through whisper; a phone cannot carry either, so ATC speaks
    // through Android's TTS — every call the desktop makes, same words.
    void atcSay(String line) {
        if (ttsReady && tts != null) {
            tts.speak(line.replace("|", " ").replace("°", " degrees "), TextToSpeech.QUEUE_ADD, null, "atc");
        }
        ui.post(() -> Toast.makeText(this, line.length() > 60 ? line.substring(0, 60) : line, Toast.LENGTH_SHORT).show());
    }

    @Override public void onInit(int status) {
        ttsReady = status == TextToSpeech.SUCCESS;
        if (ttsReady) {
            tts.setLanguage(Locale.US);
            tts.setSpeechRate(1.05f);
        }
    }

    // ---------------------------------------------------------------- live weather
    // The same METAR feed the desktop uses (aviationweather.gov), through the
    // phone's network. Falls back to calm skies offline.
    void fetchMetar(double lat, double lon) {
        final double la = lat, lo = lon;
        net.execute(() -> {
            try {
                String url = "https://aviationweather.gov/api/data/metar?bbox="
                        + String.format(Locale.US, "%.3f,%.3f,%.3f,%.3f", la - 0.5, lo - 0.5, la + 0.5, lo + 0.5)
                        + "&format=json";
                java.io.InputStream in = new java.net.URL(url).openStream();
                String raw = new String(readAll(in));
                in.close();
                parseMetar(raw);
            } catch (Exception e) {
                // offline: calm
                GlBridge.setWeather(0, 0, 0, 99999, 15, 8, 101325);
            }
        });
    }

    static byte[] readAll(java.io.InputStream in) throws Exception {
        java.io.ByteArrayOutputStream o = new java.io.ByteArrayOutputStream();
        byte[] b = new byte[8192];
        int n;
        while ((n = in.read(b)) > 0) o.write(b, 0, n);
        return o.toByteArray();
    }

    void parseMetar(String json) {
        try {
            org.json.JSONArray arr = new org.json.JSONArray(json);
            if (arr.length() == 0) {
                GlBridge.setWeather(0, 0, 0, 99999, 15, 8, 101325);
                return;
            }
            org.json.JSONObject m = arr.getJSONObject(0);
            double wdir = m.optDouble("wdir", 0);
            double wspd = m.optDouble("wspd", 0);
            double gust = m.optDouble("wgst", 0);
            double vis = m.optDouble("visft", 99999) * 0.3048;
            double temp = m.optDouble("temp", 15);
            double dew = m.optDouble("dewp", 8);
            double altim = m.optDouble("altim", 1013) * 33.8639;   // inHg -> Pa
            GlBridge.setWeather(wdir, wspd, gust, vis, temp, dew, altim);
            String raw = m.optString("rawId", "");
            ui.post(() -> atcSay("Weather: wind " + (int) wspd + " knots at " + (int) wdir
                    + " degrees, visibility " + (int) (vis / 1000) + " kilometres"));
        } catch (Exception ignored) { }
    }

    // ---------------------------------------------------------------- airports database
    // The desktop game's airports.tsv.gz (OurAirports, public domain), the same
    // file: only the ident/name/lat/lon/runway columns a phone needs.
    void loadAirports() {
        net.execute(() -> {
            try {
                java.io.InputStream gz = getAssets().open("airports.tsv.gz");
                BufferedReader r = new BufferedReader(new InputStreamReader(new GZIPInputStream(gz)));
                List<String> idents = new ArrayList<>(), names = new ArrayList<>();
                List<Double> lats = new ArrayList<>(), lons = new ArrayList<>(), longest = new ArrayList<>();
                List<Integer> kinds = new ArrayList<>(), rwys = new ArrayList<>();
                String line;
                int curRwys = 0; double curLongest = 0;
                while ((line = r.readLine()) != null) {
                    String[] f = line.split("\t", -1);
                    if (f[0].equals("A") && f.length >= 11) {
                        try {
                            double la = Double.parseDouble(f[4]), lo = Double.parseDouble(f[5]);
                            idents.add(f[1]); names.add(f[7].isEmpty() ? f[1] : f[7]);
                            lats.add(la); lons.add(lo);
                            kinds.add(f[3].equals("L") ? 2 : f[3].equals("M") ? 1 : 0);
                            rwys.add(0); longest.add(0.0);
                            curRwys = 0; curLongest = 0;
                        } catch (NumberFormatException ignored) { }
                    } else if (f[0].equals("R") && f.length >= 13 && !idents.isEmpty()) {
                        try {
                            double len = Double.parseDouble(f[1]) * 0.3048;
                            if (len > curLongest) curLongest = len;
                            curRwys++;
                            int last = rwys.size() - 1;
                            rwys.set(last, curRwys);
                            longest.set(last, curLongest);
                        } catch (NumberFormatException ignored) { }
                    }
                }
                r.close();
                // push to the engine
                String[] idArr = idents.toArray(new String[0]);
                String[] nmArr = names.toArray(new String[0]);
                double[] laArr = new double[lats.size()], loArr = new double[lons.size()], lgArr = new double[longest.size()];
                int[] kdArr = new int[kinds.size()], rwArr = new int[rwys.size()];
                for (int i = 0; i < laArr.length; i++) {
                    laArr[i] = lats.get(i); loArr[i] = lons.get(i); lgArr[i] = longest.get(i);
                    kdArr[i] = kinds.get(i); rwArr[i] = rwys.get(i);
                }
                GlBridge.addAirports(idArr, nmArr, laArr, loArr, kdArr, rwArr, lgArr);
            } catch (Exception e) {
                android.util.Log.w(TAG, "airport db: " + e);
            }
        });
    }

    static double clamp(double v, double lo, double hi) { return v < lo ? lo : (v > hi ? hi : v); }
}
