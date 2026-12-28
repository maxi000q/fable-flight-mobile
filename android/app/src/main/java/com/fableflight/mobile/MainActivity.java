package com.fableflight.mobile;

import android.annotation.SuppressLint;
import android.app.Activity;
import android.app.ActivityManager;
import android.app.AlertDialog;
import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Typeface;
import android.media.AudioTrack;
import android.opengl.GLSurfaceView;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.speech.tts.TextToSpeech;
import android.view.MotionEvent;
import android.view.ScaleGestureDetector;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.BufferedReader;
import java.io.File;
import java.io.InputStreamReader;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Set;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.zip.GZIPInputStream;

import javax.microedition.khronos.egl.EGL10;
import javax.microedition.khronos.egl.EGLConfig;
import javax.microedition.khronos.egl.EGLDisplay;
import javax.microedition.khronos.opengles.GL10;

/**
 * FableFlight mobile — an open-world flight simulator of the real Earth.
 * The Java layer owns the menus (the desktop game's own structure: Main,
 * Fly with the globe, Aircraft, Logbook, Career, Activities, Settings), the
 * HUD, the touch controls, live METAR weather and ATC speech (Android TTS);
 * the C++ engine owns the flight physics, the world and the GLES3 renderer.
 * The desktop's multiplayer needs relays — the phone carries AI traffic —
 * and the FGAddon hangar downloads need the network: everything here runs
 * offline.
 */
public class MainActivity extends Activity implements TextToSpeech.OnInitListener {
    static final String TAG = "FableFlight";

    GLSurfaceView gl;
    HudView hud;
    SharedPreferences prefs;
    TextToSpeech tts;
    boolean ttsReady = false, ttsOn = true, soundOn = true;
    ExecutorService net = Executors.newSingleThreadExecutor();
    Handler ui = new Handler(Looper.getMainLooper());

    // flight state mirror (from nativeState())
    double ias, tas, alt, agl, vs, hdg, gLoad, mach, fuelFrac, stall, gear, flaps,
           onGround, damage, n1, throttle, lat, lon, aptDist, aptBrg;
    int engineOn, paused, engineKind;
    // the chase camera's orbit, set by the drag control
    double camYaw, camPitch = 0.25;

    // touch control values
    double tPitch, tRoll, tYaw, tThrottle;
    long lastHudUpdate;
    String aptInfo = "";
    String qualityNote = "";

    // the moving map's copy of the airport database (kept as it is parsed)
    static final List<String> mapIdents = new ArrayList<>();
    static final List<Double> mapLats = new ArrayList<>(), mapLons = new ArrayList<>();
    static final List<Integer> mapKinds = new ArrayList<>();

    FrameLayout root;
    MapView map;
    EngineSound audio;
    WorldTiles world;          // the streamed satellite world
    Hangar hangar = new Hangar(this, net);

    // ---------------------------------------------------------------- career
    // The pilot: XP from missions and landings, levels, and the logbook.
    // Everything offline, in the preferences.
    int xp, level, flights, landings;
    double hoursMin, distanceKm;
    Set<String> flownMissions;
    List<String> logbook = new ArrayList<>();
    boolean wasAirborne;          // for landing detection
    double flightTime;            // this flight, seconds
    double flightKm;

    void loadCareer() {
        xp = prefs.getInt("xp", 0);
        flights = prefs.getInt("flights", 0);
        landings = prefs.getInt("landings", 0);
        hoursMin = prefs.getFloat("hoursMin", 0);
        distanceKm = prefs.getFloat("distanceKm", 0);
        flownMissions = prefs.getStringSet("flownMissions", new HashSet<>());
        ttsOn = prefs.getBoolean("ttsOn", true);
        soundOn = prefs.getBoolean("soundOn", true);
        level = levelFor(xp);
        logbook = new ArrayList<>(prefs.getStringSet("logbook", new HashSet<>()));
        logbook.sort(null);   // timestamps sort lexically
    }

    void saveCareer() {
        prefs.edit()
                .putInt("xp", xp).putInt("flights", flights).putInt("landings", landings)
                .putFloat("hoursMin", (float) hoursMin)
                .putFloat("distanceKm", (float) distanceKm)
                .putStringSet("flownMissions", flownMissions)
                .putStringSet("logbook", new HashSet<>(logbook.size() > 40
                        ? logbook.subList(logbook.size() - 40, logbook.size()) : logbook))
                .apply();
    }

    static int levelFor(int xp) { return (int) Math.floor(Math.sqrt(Math.max(xp, 0) / 100.0)); }

    void addXp(int amount) {
        int before = levelFor(xp);
        xp += amount;
        int after = levelFor(xp);
        if (after > before) {
            toast("Level " + after + " — congratulations, pilot.");
            atcSay("Level up. " + after);
        }
        saveCareer();
    }

    void logFlight(String note) {
        flights++;
        hoursMin += flightTime / 60.0;
        distanceKm += flightKm;
        logbook.add(String.format(Locale.US, "%s  %s  %d min  %d km%s",
                new java.text.SimpleDateFormat("yyyy-MM-dd HH:mm", Locale.US)
                        .format(new java.util.Date()),
                AIRCRAFT[prefs.getInt("aircraft", 0)][0],
                (int) (flightTime / 60), (int) flightKm, note.isEmpty() ? "" : "  " + note));
        if (logbook.size() > 40) logbook = new ArrayList<>(logbook.subList(logbook.size() - 40, logbook.size()));
        saveCareer();
    }

    // ---------------------------------------------------------------- missions
    // The desktop's Activities, offline: a set of missions checked against
    // the live flight state, and the approach trainer with a TTS coach.
    static final String[][] MISSIONS = {
        {"firstflight", "First flight",
            "Take off from anywhere, fly for a minute, and land again without bending anything. The classic first solo."},
        {"climb", "High climb",
            "Climb to 3,000 m above the ground. Watch the air get thin."},
        {"speed", "Full send",
            "Pass 480 kt indicated. Choose your aircraft accordingly."},
        {"crosscountry", "Cross-country",
            "Fly 50 km from where you started. The world is yours."},
        {"precision", "Precision landing",
            "Return to an airport and touch down with the sink under 1.5 m/s. Smooth is fast."},
        {"night", "Night flight",
            "Fly between 9 pm and 5 am local. Use the time of day slider or just wait."},
        {"heli", "Rotorwing",
            "Take the H145 to 1,000 m and back down to a landing, engine never above 90%."},
    };
    static final int[] MISSION_XP = {150, 80, 80, 120, 150, 60, 140};

    // the active mission's bookkeeping
    String missionId, missionTitle;
    double missionStartLat, missionStartLon, missionBestAlt, missionBestIas;
    boolean missionAirborne, missionDone;
    int trainerPhase;            // the approach trainer's coaching step
    double trainerStart = -1;    // when the approach began
    boolean trainerDone;

    // ---------------------------------------------------------------- lifecycle
    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        prefs = getSharedPreferences("fable", MODE_PRIVATE);
        tts = new TextToSpeech(this, this);
        loadCareer();

        // First launch: the quality picker. Six levels, from a phone that can
        // barely run a browser to one that gives the PC feel.
        if (!prefs.contains("quality")) {
            setContentView(buildQualityPicker());
            return;
        }

        // The airport database loads here, at boot — the globe, the map and
        // the flight all read it, and nothing waited for a first flight to
        // fill it (the globe used to spin empty forever)
        loadAirports();
        // and every aircraft the hangar downloaded before, back on the list
        registerInstalledHangarAircraft();

        showMainMenu();
    }


    /** Re-register every FGAddon package already on disk (from a previous
     *  session's downloads) so they fly again without the network. */
    void registerInstalledHangarAircraft() {
        net.execute(() -> {
            GlBridge.clearExternals();
            File root = hangar.root();
            File[] pkgs = root == null ? null : root.listFiles();
            if (pkgs == null) return;
            for (File pkg : pkgs) {
                if (!pkg.isDirectory()) continue;
                try {
                    File[] sets = hangar.findSets(pkg);
                    if (sets.length == 0) continue;
                    File ac = hangar.findAc(pkg);
                    if (ac == null) continue;
                    double[] spec = Hangar.specFromSet(sets[0]);
                    float[] mesh = Hangar.meshFromAc(ac);
                    String name = pkg.getName();
                    GlBridge.addExternal(name,
                            "Downloaded from FlightGear's collection (FGAddon).",
                            spec, mesh);
                    Hangar.Entry e = new Hangar.Entry();
                    e.id = name; e.name = name; e.dir = pkg;
                    hangar.installed.add(e);
                } catch (Exception ignored) { }
            }
        });
    }

    // ---------------------------------------------------------------- main menu
    // The desktop game's own tiles: Fly (the globe), Aircraft, Logbook,
    // Career, Activities, Settings — and Quit. A flight already running
    // offers to resume it.
    void showMainMenu() {
        LinearLayout box = menuPage("FABLE FLIGHT", "An open world flight simulator of the real Earth.");

        if (root != null) {
            Button resume = menuTile("RESUME FLIGHT", "Back into the cockpit", 0xFFF5C518);
            resume.setOnClickListener(v -> setContentView(root));
            box.addView(resume);
        }

        Button fly = menuTile("FLY", "Pick a place on the globe and take off", 0xFFF5C518);
        fly.setOnClickListener(v -> setContentView(buildGlobe()));
        box.addView(fly);

        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        row.setLayoutParams(rlp);
        Button aircraft = menuTile("AIRCRAFT", "The hangar", 0xFFE8ECF2);
        aircraft.setOnClickListener(v -> setContentView(buildAircraftPicker(true)));
        LinearLayout.LayoutParams alp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        aircraft.setLayoutParams(alp);
        Button logb = menuTile("LOGBOOK", "The pilot's flights", 0xFFE8ECF2);
        logb.setOnClickListener(v -> setContentView(buildLogbook()));
        LinearLayout.LayoutParams llp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        logb.setLayoutParams(llp);
        row.addView(aircraft);
        row.addView(logb);
        box.addView(row);

        LinearLayout row2 = new LinearLayout(this);
        row2.setOrientation(LinearLayout.HORIZONTAL);
        row2.setLayoutParams(new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        Button career = menuTile("CAREER", "Level " + level + "  ·  " + xp + " XP", 0xFFE8ECF2);
        career.setOnClickListener(v -> setContentView(buildCareer()));
        career.setLayoutParams(alp);
        Button acts = menuTile("ACTIVITIES", flownMissions.size() + " / " + MISSIONS.length + " flown", 0xFFE8ECF2);
        acts.setOnClickListener(v -> setContentView(buildActivities()));
        acts.setLayoutParams(llp);
        row2.addView(career);
        row2.addView(acts);
        box.addView(row2);

        Button hangarBtn = menuTile("HANGAR",
                "Aircraft downloaded from FlightGear's collection (FGAddon) — needs the network",
                0xFFE8ECF2);
        hangarBtn.setOnClickListener(v -> setContentView(buildHangar()));
        box.addView(hangarBtn);

        Button settings = menuTile("SETTINGS", "Graphics, sound, speech", 0xFFE8ECF2);
        settings.setOnClickListener(v -> setContentView(buildSettings()));
        box.addView(settings);

        Button quit = menuTile("QUIT", "See you above the clouds", 0xFF76808F);
        quit.setOnClickListener(v -> finishAffinity());
        box.addView(quit);

        ScrollView sc = new ScrollView(this);
        sc.addView(box);
        setContentView(sc);
    }

    /** A menu page's dark background and its two title lines. */
    LinearLayout menuPage(String title, String sub) {
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setBackgroundColor(0xFF0F131A);
        box.setPadding(0, 90, 0, 30);

        TextView t = new TextView(this);
        t.setText(title);
        t.setTextColor(0xFFF5C518);
        t.setTextSize(38);
        t.setTypeface(Typeface.create("sans-serif-condensed", Typeface.BOLD));
        t.setPadding(28, 0, 0, 4);
        box.addView(t);

        TextView s = new TextView(this);
        s.setText(sub);
        s.setTextColor(0xFF929CAB);
        s.setTextSize(14);
        s.setPadding(30, 0, 0, 24);
        box.addView(s);
        return box;
    }

    /** One of the main menu's tiles: a button with a title and a note line. */
    Button menuTile(String title, String note, int titleColor) {
        Button b = new Button(this);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.setMargins(24, 8, 24, 8);
        b.setLayoutParams(lp);
        b.setText(title);
        b.setTextColor(titleColor);
        b.setTextSize(19);
        b.setTypeface(Typeface.create("sans-serif-condensed", Typeface.BOLD));
        b.setBackgroundColor(0xFF1C222C);
        b.setPadding(28, 22, 28, 22);
        if (!note.isEmpty()) {
            b.setText(title + "\n" + note);
            b.setTextSize(17);
            b.setTextColor(titleColor);
            b.setLineSpacing(2, 1f);
        }
        return b;
    }

    // ---------------------------------------------------------------- globe
    // The desktop's Fly screen: the whole planet, every airport a dot —
    // the world takes shape from them. Tap anywhere to choose where the
    // flight starts, then how it starts: parked at a stand, on the runway,
    // or on final approach.
    View buildGlobe() {
        LinearLayout page = menuPage("FLY", "Tap anywhere on the planet. Nearest airport: "
                + (nearestMapAirport(lat, lon) != null ? nearestMapAirport(lat, lon)[0] : "loading…"));

        GlobeView globe = new GlobeView(this);
        LinearLayout.LayoutParams glp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f);
        glp.setMargins(16, 0, 16, 0);
        globe.setLayoutParams(glp);
        page.addView(globe);

        // where the flight will start, and how
        final double[] pick = {lat, lon};
        final int[] startType = {1};   // 0 stand, 1 runway, 2 approach
        final String[] typeName = {"Parked at a stand", "On the runway", "Final approach"};

        LinearLayout bottom = new LinearLayout(this);
        bottom.setOrientation(LinearLayout.VERTICAL);
        bottom.setPadding(24, 12, 24, 12);

        TextView where = new TextView(this);
        where.setText(String.format(Locale.US, "%.4f, %.4f — the current position", lat, lon));
        where.setTextColor(0xFF929CAB);
        where.setTextSize(14);
        bottom.addView(where);

        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        for (int i = 0; i < 3; i++) {
            final int st = i;
            Button b = new Button(this);
            LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(0,
                    ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            blp.setMargins(4, 8, 4, 8);
            b.setLayoutParams(blp);
            b.setText(typeName[i]);
            b.setTextColor(st == startType[0] ? 0xFFF5C518 : 0xFFE8ECF2);
            b.setTextSize(12);
            b.setBackgroundColor(0xFF1C222C);
            b.setOnClickListener(v -> {
                startType[0] = st;
                for (int k = 0; k < 3; k++)
                    ((Button) row.getChildAt(k)).setTextColor(k == st ? 0xFFF5C518 : 0xFFE8ECF2);
            });
            row.addView(b);
        }
        bottom.addView(row);

        Button go = new Button(this);
        go.setText("CHOOSE AIRCRAFT");
        go.setTextColor(0xFFE8ECF2);
        go.setTextSize(16);
        go.setBackgroundColor(0xFF232B36);
        go.setPadding(24, 18, 24, 18);
        LinearLayout.LayoutParams gl2 = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        gl2.setMargins(0, 10, 0, 0);
        go.setLayoutParams(gl2);
        go.setOnClickListener(v -> {
            prefs.edit().putLong("spawnLat", Double.doubleToRawLongBits(pick[0]))
                       .putLong("spawnLon", Double.doubleToRawLongBits(pick[1]))
                       .putInt("startType", startType[0]).apply();
            setContentView(buildAircraftPicker(false));
        });
        bottom.addView(go);

        page.addView(bottom);
        globe.setPickListener((la, lo) -> {
            pick[0] = la;
            pick[1] = lo;
            String[] apt = nearestMapAirport(la, lo);
            where.setText(String.format(Locale.US, "%.4f, %.4f%s", la, lo,
                    apt != null ? "  —  near " + apt[0] : ""));
        });

        LinearLayout wrap = new LinearLayout(this);
        wrap.setOrientation(LinearLayout.VERTICAL);
        wrap.addView(page);
        return wrap;
    }

    /** The nearest airport to a point, from the map's database copy. */
    String[] nearestMapAirport(double la, double lo) {
        synchronized (mapIdents) {
            if (mapIdents.isEmpty()) return null;
            int best = 0;
            double bd = 1e18;
            for (int i = 0; i < mapIdents.size(); i++) {
                double d = Math.hypot(mapLats.get(i) - la,
                        (mapLons.get(i) - lo) * Math.cos(Math.toRadians(la)));
                if (d < bd) { bd = d; best = i; }
            }
            return new String[]{mapIdents.get(best), String.format(Locale.US, "%.0f km", bd * 111.0)};
        }
    }

    /** The planet: every airport a dot, tap to pick the start. */
    class GlobeView extends View {
        Bitmap dots;
        double pickLat = lat, pickLon = lon;
        java.util.function.BiConsumer<Double, Double> pickListener;

        GlobeView(Context c) {
            super(c);
            setBackgroundColor(0xFF090C11);
            net.execute(this::buildDots);
        }

        void setPickListener(java.util.function.BiConsumer<Double, Double> l) { pickListener = l; }

        void buildDots() {
            synchronized (mapIdents) {
                if (mapIdents.isEmpty()) {
                    // the database is still loading at boot: check again in half a second
                    ui.postDelayed(this::buildDots2, 500);
                    return;
                }
            }
            buildDots2();
        }

        void buildDots2() {
            int w = 2160, h = w / 2;
            Bitmap bm = Bitmap.createBitmap(w, h, Bitmap.Config.RGB_565);
            Canvas c = new Canvas(bm);
            c.drawColor(0xFF0A0E14);
            Paint grid = new Paint();
            grid.setColor(0x14324A5E);
            grid.setStrokeWidth(1);
            // graticule every 15 degrees
            for (double lo = -180; lo <= 180; lo += 15) {
                float x = (float) ((lo + 180) / 360 * w);
                c.drawLine(x, 0, x, h, grid);
            }
            for (double la = -75; la <= 75; la += 15) {
                float y = (float) ((90 - la) / 180 * h);
                c.drawLine(0, y, w, y, grid);
            }
            // the equator
            grid.setColor(0x28F5C518);
            c.drawLine(0, h / 2f, w, h / 2f, grid);
            // the airports: bright dots, big enough to read the world's shape.
            // The small ones as batched 2x2 point clusters (one drawPoints a
            // quarter), the large ones as gold circles
            Paint big = new Paint(Paint.ANTI_ALIAS_FLAG);
            Paint small = new Paint();
            big.setColor(0xFFF5C518);   // large: gold
            small.setColor(0xFF6E89AC);  // small: steel blue
            synchronized (mapIdents) {
                int n = mapIdents.size();
                float[] pts = new float[n * 2];
                int np = 0;
                java.util.List<float[]> bigList = new ArrayList<>();
                for (int i = 0; i < n; i++) {
                    double la = mapLats.get(i), lo = mapLons.get(i);
                    float x = (float) ((lo + 180) / 360 * w);
                    float y = (float) ((90 - la) / 180 * h);
                    if (mapKinds.get(i) >= 1) {
                        bigList.add(new float[]{ x, y });
                    } else {
                        pts[np++] = x; pts[np++] = y;
                    }
                }
                float[] p2 = Arrays.copyOf(pts, np);
                for (float dx : new float[]{ 0, 1 }) for (float dy : new float[]{ 0, 1 }) {
                    float[] shifted = new float[np];
                    for (int k = 0; k < np; k += 2) { shifted[k] = p2[k] + dx; shifted[k + 1] = p2[k + 1] + dy; }
                    c.drawPoints(shifted, small);
                }
                for (float[] xy : bigList) c.drawCircle(xy[0], xy[1], 2.4f, big);
            }
            dots = bm;
            ui.post(this::invalidate);
        }

        @SuppressLint("ClickableViewAccessibility")
        @Override public boolean onTouchEvent(MotionEvent e) {
            if (e.getAction() != MotionEvent.ACTION_DOWN && e.getAction() != MotionEvent.ACTION_MOVE)
                return true;
            if (dots == null || getWidth() == 0) return true;
            float sx = (float) getWidth() / dots.getWidth(), sy = (float) getHeight() / dots.getHeight();
            float x = e.getX() / sx, y = e.getY() / sy;
            pickLon = (x / dots.getWidth()) * 360 - 180;
            pickLat = 90 - (y / dots.getHeight()) * 180;
            pickLon = Math.max(-179.9, Math.min(179.9, pickLon));
            pickLat = Math.max(-84, Math.min(84, pickLat));
            if (pickListener != null) pickListener.accept(pickLat, pickLon);
            invalidate();
            return true;
        }

        @Override protected void onDraw(Canvas c) {
            super.onDraw(c);
            if (dots != null)
                c.drawBitmap(dots, null, new android.graphics.Rect(0, 0, getWidth(), getHeight()), null);
            else {
                Paint p = new Paint();
                p.setColor(0xFF929CAB); p.setTextSize(16);
                c.drawText("Loading the world's airports…", 30, 60, p);
            }
            if (getWidth() > 0) {
                float x = (float) ((pickLon + 180) / 360 * (dots != null ? dots.getWidth() : getWidth()));
                float y = (float) ((90 - pickLat) / 180 * (dots != null ? dots.getHeight() : getHeight()));
                float sx = dots != null ? (float) getWidth() / dots.getWidth() : 1;
                float sy = dots != null ? (float) getHeight() / dots.getHeight() : 1;
                x *= sx; y *= sy;
                Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
                p.setColor(0xFFF5C518);
                p.setStrokeWidth(2.5f);
                c.drawLine(x - 14, y, x + 14, y, p);
                c.drawLine(x, y - 14, x, y + 14, p);
                c.drawCircle(x, y, 7, p);
            }
        }
    }

    // ---------------------------------------------------------------- flight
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

        root = new FrameLayout(this);
        root.addView(gl);
        root.addView(hud);
        // the action bar rides on top of the HUD overlay, so its buttons take
        // their own touches and the rest of the screen stays stick and throttle
        root.addView(buildActionBar());
        setContentView(root);

        // the desktop game's own models, from the APK's assets
        GlBridge.setAssets(getAssets());
        // the streamed world: Esri imagery over terrarium elevation
        if (world == null) {
            world = new WorldTiles(this, net);
            world.zoom = WORLD_ZOOM[prefs.getInt("quality", 2)];
        }
        world.zoom = WORLD_ZOOM[prefs.getInt("quality", 2)];

        // engine, wind and stall sound, synthesised from the flight state
        if (audio == null) { audio = new EngineSound(); audio.start(); }
        else audio.resume();

        flightTime = 0;
        flightKm = 0;
        wasAirborne = false;
        if (missionId != null) missionStartLat = lat; missionStartLon = lon;
    }

    // the start the globe chose: 0 parked at a stand, 1 on the runway,
    // 2 on final approach
    void applyStartType(double la, double lo) {
        int type = prefs.getInt("startType", 1);
        if (type == 0) {   // parked: brakes set, engine off
            GlBridge.spawnAt(la, lo, 0, 2.0);
            GlBridge.action(4);   // parking brake
            GlBridge.setControls(0, 0, 0, 0);
            tThrottle = 0;
        } else if (type == 1) {   // runway: aligned with the strip, engine off
            GlBridge.spawnAt(la, lo, 0, 2.0);
            GlBridge.action(4);
            GlBridge.setControls(0, 0, 0, 0);
            tThrottle = 0;
        } else {   // final: 10 km out, 800 m up, pointed at the field
            String[] apt = nearestMapAirport(la, lo);
            double brg = apt != null ? bearingTo(la, lo, la, lo) : 0;
            // face the field along the approach: recompute from the airport
            double dLat = 0, dLon = 0;
            synchronized (mapIdents) {
                int best = 0; double bd = 1e18;
                for (int i = 0; i < mapIdents.size(); i++) {
                    double d = Math.hypot(mapLats.get(i) - la,
                            (mapLons.get(i) - lo) * Math.cos(Math.toRadians(la)));
                    if (d < bd) { bd = d; best = i; }
                }
                if (!mapIdents.isEmpty()) {
                    dLat = mapLats.get(best) - la;
                    dLon = (mapLons.get(best) - lo) * Math.cos(Math.toRadians(la));
                }
            }
            brg = dLat != 0 || dLon != 0 ? Math.toDegrees(Math.atan2(dLon, dLat)) : 0;
            GlBridge.spawnAt(la, lo, brg, 800);
            GlBridge.setControls(0, 0, 0, 0.35);
            tThrottle = 0.35;
            atcSay("Ten kilometres final. Speed check.");
        }
    }

    static double bearingTo(double la1, double lo1, double la2, double lo2) {
        double dLat = la2 - la1, dLon = (lo2 - lo1) * Math.cos(Math.toRadians(la1));
        return Math.toDegrees(Math.atan2(dLon, dLat));
    }

    @Override
    protected void onResume() { super.onResume(); if (gl != null) gl.onResume(); if (audio != null) audio.resume(); }
    @Override
    protected void onPause() { super.onPause(); if (gl != null) gl.onPause(); if (audio != null) audio.pause(); }
    @Override
    protected void onDestroy() { super.onDestroy(); if (tts != null) tts.shutdown(); if (audio != null) audio.stop(); }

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
        LinearLayout box = menuPage("FABLE FLIGHT", "Choose your quality on first launch.\nYou can change it any time in Settings.");

        for (int i = 0; i < 6; i++) {
            final int q = i;
            Button b = menuTile(QUALITY_NAMES[i], QUALITY_NOTES[i], 0xFFE8ECF2);
            b.setOnClickListener(v -> {
                prefs.edit().putInt("quality", q).apply();
                Toast.makeText(this, "Quality: " + QUALITY_NAMES[q], Toast.LENGTH_SHORT).show();
                showMainMenu();
            });
            box.addView(b);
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

    // the desktop game's still picture for each aircraft, in the same order
    // (the desktop has no stills yet for a few: the picture is skipped)
    static final String[] AIRCRAFT_ASSETS = {
        "c172.png", "dr400.png", "pa28.png", "bonanza.png", "747.png", "c130.png",
        "fa18.png", "f4.png", "f22.png", "b2.png", "starship.png", "concorde.png",
        "sr71.png", "x15.png", "g650.png", "a350.png", "a320.png", "a380.png", "h145.png"
    };

    /**
     * The hangar. From the main menu it just picks the aircraft; choosing a
     * place on the globe first, it picks it and flies (the desktop's flow:
     * place, then aircraft, then take off).
     */
    View buildAircraftPicker(boolean menuOnly) {
        List<String[]> list = new ArrayList<>();
        for (String[] a : AIRCRAFT) list.add(a);
        LinearLayout box = menuPage("AIRCRAFT", menuOnly
                ? "The hangar. Pick one, then FLY from the menu."
                : "Pick one and take off from " +
                  String.format(Locale.US, "%.4f, %.4f",
                        Double.longBitsToDouble(prefs.getLong("spawnLat", Double.doubleToRawLongBits(37.6188))),
                        Double.longBitsToDouble(prefs.getLong("spawnLon", Double.doubleToRawLongBits(-122.3709)))));
        if (menuOnly) {
            Button back = menuTile("BACK", "", 0xFF76808F);
            back.setOnClickListener(v -> showMainMenu());
            box.addView(back);
        }

        for (int i = 0; i < list.size() + hangar.installed.size(); i++) {
            final boolean ext = i >= list.size();
            final int idx = ext ? 1000 + (i - list.size()) : i;
            String[] a = ext ? new String[]{ hangar.installed.get(i - list.size()).name,
                    "Downloaded from FlightGear's collection (FGAddon)." } : list.get(i);
            // the desktop game's own picture of the aircraft, from its assets
            try (java.io.InputStream in = getAssets().open("aircraft/" + AIRCRAFT_ASSETS[ext ? 0 : i])) {
                Bitmap bm = BitmapFactory.decodeStream(in);
                ImageView iv = new ImageView(this);
                LinearLayout.LayoutParams ilp = new LinearLayout.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
                ilp.setMargins(24, 8, 24, 0);
                iv.setLayoutParams(ilp);
                iv.setAdjustViewBounds(true);
                iv.setImageBitmap(bm);
                iv.setBackgroundColor(0xFF131A24);
                box.addView(iv);
            } catch (Exception ignored) { }
            Button b = new Button(this);
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            lp.setMargins(24, 6, 24, 6);
            b.setLayoutParams(lp);
            b.setText(a[0] + "\n" + a[1]);
            b.setTextColor(0xFFE8ECF2);
            b.setTextSize(14);
            b.setBackgroundColor(0xFF1C222C);
            b.setPadding(24, 14, 24, 14);
            b.setOnClickListener(v -> {
                prefs.edit().putInt("aircraft", idx).apply();
                if (menuOnly) showMainMenu();
                else {
                    double la = Double.longBitsToDouble(prefs.getLong("spawnLat", Double.doubleToRawLongBits(37.6188)));
                    double lo = Double.longBitsToDouble(prefs.getLong("spawnLon", Double.doubleToRawLongBits(-122.3709)));
                    startFlight(idx);
                    // the start type is applied once the surface exists:
                    // Renderer.onSurfaceCreated looks it up
                }
            });
            box.addView(b);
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
        LinearLayout box = menuPage("THE ENGINE COULD NOT START", "");

        TextView reason = new TextView(this);
        reason.setText("The native engine failed to load on this device.\n\n"
                + GlBridge.loadError() + "\n\nPick your quality again to retry.");
        reason.setTextColor(0xFF929CAB);
        reason.setTextSize(14);
        reason.setPadding(0, 0, 0, 24);
        box.addView(reason);

        Button retry = menuTile("Back to the quality picker", "", 0xFFE8ECF2);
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
        LinearLayout box = menuPage("FABLE FLIGHT", message);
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
            // where the globe put us: the chosen point, or wherever the
            // player last was — never a mid-air drop
            double la = Double.longBitsToDouble(prefs.getLong("spawnLat",
                    prefs.getLong("lat", Double.doubleToRawLongBits(37.6188))));
            double lo = Double.longBitsToDouble(prefs.getLong("spawnLon",
                    prefs.getLong("lon", Double.doubleToRawLongBits(-122.3709))));
            applyStartType(la, lo);
            fetchMetar(la, lo);
            loadAirports();
            atcSay("Fable flight. Welcome aboard.");
        }

        @Override public void onSurfaceChanged(GL10 unused, int w, int h) {
            GlBridge.resize(w, h);
        }

        long lastTile = 0;
        @Override public void onDrawFrame(GL10 unused) {
            long now = System.nanoTime();
            // the world's tiles, a few times a second, in a 5-cell radius
            if (now - lastTile > 400_000_000L && world != null) {
                lastTile = now;
                world.update(lat, lon, 5);
            }
            double dt = last == 0 ? 0.016 : (now - last) / 1e9;
            last = now;
            dt = Math.min(dt, 0.05);   // clamp after a pause
            GlBridge.setControls(tPitch, tRoll, tYaw, tThrottle);
            GlBridge.render(dt);
            flightTime += dt;
            if (now - lastHudUpdate > 100_000_000L) {
                lastHudUpdate = now;
                double oLat = lat, oLon = lon;
                readState();
                flightKm += Math.hypot(lat - oLat, (lat - oLon) * Math.cos(Math.toRadians(lat))) * 111.0;
                tickMission();
                ui.post(() -> { if (hud != null) hud.invalidate(); if (map != null) map.invalidate(); });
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
        engineKind = (int) s[27];
        // remember where the player is
        prefs.edit().putLong("lat", Double.doubleToRawLongBits(lat))
                   .putLong("lon", Double.doubleToRawLongBits(lon)).apply();

        // landing detection: airborne -> wheels down, gently
        if (wasAirborne && onGround > 0.5 && Math.abs(vs) < 4) {
            landings++;
            boolean smooth = Math.abs(vs) < 1.5;
            addXp(smooth ? 40 : 20);
            atcSay(smooth ? "Touchdown. Very smooth." : "Touchdown.");
            if ("precision".equals(missionId)) completeMission(true,
                    String.format(Locale.US, "Sink at touchdown: %.1f m/s", Math.abs(vs)));
            wasAirborne = false;
        }
        if (onGround < 0.5 && alt > 20) wasAirborne = true;
    }

    // ---------------------------------------------------------------- action bar
    // What the desktop game binds to keys — engine, gear, flaps, brakes,
    // camera, pause — as a compact strip of buttons along the bottom edge,
    // each one a GlBridge.action to the native engine. The strip overlays
    // the HUD view, so its touches never reach the stick or throttle.
    View buildActionBar() {
        String[] labels = {"ENGINE", "GEAR", "FLAPS+", "FLAPS-", "BRAKES", "BOOST", "CAM", "MAP", "MENU", "PAUSE"};
        int[] actions = {7, 0, 1, 2, 3, 8, 9, -1, -2, 10};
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
            blp.setMargins(1, 6, 1, 6);
            b.setLayoutParams(blp);
            b.setText(labels[i]);
            b.setTextColor(0xFFE8ECF2);
            b.setTextSize(11);
            b.setPadding(2, 4, 2, 4);
            b.setBackgroundColor(0xFF1C222C);
            b.setOnClickListener(v -> {
                if (a == -1) { toggleMap(); return; }
                if (a == -2) { menuFromFlight(); return; }
                GlBridge.action(a);
                String msg = GlBridge.message();
                Toast.makeText(this, msg.isEmpty() ? label : msg,
                        Toast.LENGTH_SHORT).show();
            });
            bar.addView(b);
        }
        return bar;
    }

    // pause the flight and go to the main menu (RESUME comes back in)
    void menuFromFlight() {
        if (gl != null) gl.onPause();
        GlBridge.action(10);   // pause the simulation
        showMainMenu();
    }

    // ---------------------------------------------------------------- moving map
    // The whole airport database on a north-up moving map, the aircraft at
    // its centre, pinch to zoom — the desktop's map page at phone scale.
    // The AI traffic is on it too.
    void toggleMap() {
        if (map != null) {
            root.removeView(map);
            map = null;
            return;
        }
        map = new MapView(this);
        map.setLayoutParams(new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        root.addView(map);
    }

    class MapView extends View {
        float pxPerM = 0.015f;
        final ScaleGestureDetector pinch;

        MapView(Context c) {
            super(c);
            setBackgroundColor(0xF50D1118);
            pinch = new ScaleGestureDetector(c, new ScaleGestureDetector.SimpleOnScaleGestureListener() {
                @Override public boolean onScale(ScaleGestureDetector d) {
                    pxPerM *= d.getScaleFactor();
                    pxPerM = (float) Math.max(0.0006, Math.min(0.25, pxPerM));
                    invalidate();
                    return true;
                }
            });
        }

        @SuppressLint("ClickableViewAccessibility")
        @Override public boolean onTouchEvent(MotionEvent e) {
            pinch.onTouchEvent(e);
            return true;
        }

        @Override protected void onDraw(Canvas c) {
            super.onDraw(c);
            Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
            int w = getWidth(), h = getHeight();
            double cx = w / 2.0, cy = h / 2.0;
            double cosl = Math.cos(Math.toRadians(lat));
            synchronized (mapIdents) {
                for (int i = 0; i < mapIdents.size(); i++) {
                    double dx = (mapLons.get(i) - lon) * 111000.0 * cosl;
                    double dy = (mapLats.get(i) - lat) * 111000.0;
                    double x = cx + dx * pxPerM, y = cy - dy * pxPerM;
                    if (x < -40 || x > w + 40 || y < -40 || y > h + 40) continue;
                    int kind = mapKinds.get(i);
                    if (kind >= 2) {
                        p.setColor(0xFFF5C518); p.setStrokeWidth(2);
                        c.drawRect((float) x - 5, (float) y - 5, (float) x + 5, (float) y + 5, p);
                    } else if (kind == 1) {
                        p.setColor(0xFF84B8FF);
                        c.drawCircle((float) x, (float) y, 4, p);
                    } else {
                        p.setColor(0xFF5A6472);
                        c.drawPoint((float) x, (float) y, p);
                    }
                    if (pxPerM > 0.02 && kind >= 1) {
                        p.setColor(0xFF929CAB); p.setTextSize(11);
                        c.drawText(mapIdents.get(i), (float) x + 8, (float) y + 4, p);
                    }
                }
            }
            // the AI traffic: orange diamonds
            double[] tr = GlBridge.traffic();
            p.setColor(0xFFFF9A3C);
            for (int i = 0; i + 4 < tr.length; i += 5) {
                double dx = (tr[i + 1] - lon) * 111000.0 * cosl;
                double dy = (tr[i] - lat) * 111000.0;
                double x = cx + dx * pxPerM, y = cy - dy * pxPerM;
                if (x < -20 || x > w + 20 || y < -20 || y > h + 20) continue;
                android.graphics.Path d = new android.graphics.Path();
                d.moveTo((float) x, (float) y - 7);
                d.lineTo((float) x + 6, (float) y);
                d.lineTo((float) x, (float) y + 7);
                d.lineTo((float) x - 6, (float) y);
                d.close();
                c.drawPath(d, p);
            }
            // the aircraft at the centre, heading up
            c.save();
            c.rotate((float) hdg, w / 2f, h / 2f);
            p.setColor(0xFFFFFFFF); p.setStyle(Paint.Style.FILL);
            android.graphics.Path tri = new android.graphics.Path();
            tri.moveTo(w / 2f, h / 2f - 18);
            tri.lineTo(w / 2f - 10, h / 2f + 14);
            tri.lineTo(w / 2f, h / 2f + 7);
            tri.lineTo(w / 2f + 10, h / 2f + 14);
            tri.close();
            c.drawPath(tri, p);
            c.restore();
            // scale bar, position, nearest airport
            p.setColor(0xFF929CAB); p.setTextSize(13);
            c.drawText(String.format(Locale.US, "%.4f, %.4f   HDG %03d°", lat, lon, (int) hdg), 16, h - 120, p);
            if (!aptInfo.isEmpty()) { p.setColor(0xFF84B8FF); c.drawText(aptInfo, 16, h - 96, p); }
            double km = 1000.0;               // a 1 km bar, or 10 km zoomed out
            if (pxPerM < 0.003) km = 10000.0;
            float barPx = (float) (km * pxPerM);
            p.setColor(0xFF929CAB); p.setStrokeWidth(2);
            c.drawLine(16, h - 60, 16 + barPx, h - 60, p);
            c.drawText(String.format(Locale.US, "%.0f km", km / 1000.0), 16 + barPx + 8, h - 55, p);
            p.setTextSize(15); p.setColor(0xFFF5C518);
            c.drawText("MAP — pinch to zoom, MAP to close", 16, 40, p);
        }
    }

    // ---------------------------------------------------------------- HUD overlay
    class HudView extends View {
        final Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
        final Paint bg = new Paint();
        // the joystick's knob position while it is held (-1..1 in x and y)
        float knobX, knobY;
        // the camera drag's last touch
        float camLX, camLY;
        HudView(Context c) {
            super(c);
            bg.setColor(0xE6111318);
            setClickable(true);
        }

        @SuppressLint("ClickableViewAccessibility")
        @Override public boolean onTouchEvent(MotionEvent e) {
            // three regions: the top of the screen drags the camera, the
            // lower left is the virtual stick, the lower right the throttle
            int w = getWidth(), h = getHeight();
            float x = e.getX(), y = e.getY();
            float bar = getActionBarHeight();
            if (y < h * 0.32f) {
                // camera: drag anywhere in the top of the screen
                switch (e.getActionMasked()) {
                    case MotionEvent.ACTION_DOWN:
                        camLX = x; camLY = y;
                        break;
                    case MotionEvent.ACTION_MOVE:
                        camYaw += (x - camLX) * 0.010;
                        camPitch = clamp(camPitch - (y - camLY) * 0.008, -1.35, 0.9);
                        camLX = x; camLY = y;
                        GlBridge.setCam(camYaw, camPitch);
                        break;
                }
            } else if (x < w * 0.55f) {
                // the stick: the knob's offset from its base centre
                float cx = w * 0.28f, cy = h - bar - h * 0.28f;
                float r = Math.min(w, h) * 0.14f;
                float dx = (float) clamp((x - cx) / r, -1, 1), dy = (float) clamp((y - cy) / r, -1, 1);
                knobX = dx; knobY = dy;
                tPitch = clamp(dy, -1, 1);   // down = pull
                tRoll = clamp(dx, -1, 1);
            } else {
                // throttle: the right edge strip, top full
                tThrottle = clamp(1.0 - (y - h * 0.32f) / (h * 0.68f), 0, 1);
            }
            if (e.getActionMasked() == MotionEvent.ACTION_UP
                    || e.getActionMasked() == MotionEvent.ACTION_CANCEL) {
                tPitch = 0; tRoll = 0; knobX = 0; knobY = 0;
            }
            invalidate();
            return true;
        }

        float getActionBarHeight() {
            return 48 * getResources().getDisplayMetrics().density;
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

            // the active mission's line, under the instruments
            if (missionId != null && !missionDone) {
                p.setColor(0xFFF5C518); p.setTextSize(30);
                c.drawText(missionLine(), 24, 260, p);
            }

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

            // the virtual stick, lower left: base ring and the knob
            float bar = getActionBarHeight();
            float cx = w * 0.28f, cy = h - bar - h * 0.28f;
            float r = Math.min(w, h) * 0.14f;
            p.setStyle(Paint.Style.STROKE); p.setStrokeWidth(3);
            p.setColor(0x5FFFFFFF);
            c.drawCircle(cx, cy, r, p);
            p.setStyle(Paint.Style.FILL);
            p.setColor(0xB8E8ECF2);
            c.drawCircle(cx + knobX * r * 0.8f, cy + knobY * r * 0.8f, r * 0.30f, p);
            p.setColor(0x7F76808F); p.setTextSize(22);
            c.drawText("STICK", cx - 27, cy + r + 30, p);

            // the throttle strip, lower right edge
            float tx = w - 26;
            p.setStyle(Paint.Style.STROKE); p.setStrokeWidth(2);
            p.setColor(0x5FFFFFFF);
            c.drawRect(tx - 30, h * 0.32f, tx, h - bar - 6, p);
            p.setStyle(Paint.Style.FILL);
            p.setColor(0xE6F5C518);
            float th0 = h - bar - 6, th1 = h * 0.32f;
            float fillY = (float) (th0 - (th0 - th1) * tThrottle);
            c.drawRect(tx - 28, fillY, tx - 2, th0 - 2, p);
            p.setColor(0xFFE8ECF2); p.setTextSize(20);
            c.save();
            c.rotate(-90, tx - 46, (th0 + th1) / 2);
            c.drawText(String.format(Locale.US, "THR %d%%", (int) (tThrottle * 100)),
                    tx - 46, (th0 + th1) / 2, p);
            c.restore();

            // touch hint
            p.setColor(0x7F76808F);
            p.setTextSize(24);
            c.drawText("left: stick   right: throttle   top: drag camera", 16, h * 0.10f, p);
        }

        void drawBox(Canvas c, float x, float y, float w, float h) {
            bg.setAlpha(0x88);
            c.drawRect(x, y, x + w, y + h, bg);
            bg.setAlpha(255);
        }
    }

    // ---------------------------------------------------------------- missions
    // What the HUD's mission line says, and what the frame's tick checks.
    // Each mission is a predicate over the live state; the trainer coaches.
    String missionLine() {
        if ("trainer".equals(missionId)) {
            return String.format(Locale.US, "APPROACH  %s   %3.0f kt   %s",
                    aptInfo.isEmpty() ? "" : aptInfo.split("\\|")[0],
                    ias / KT2, trainerPhaseName());
        }
        switch (missionId == null ? "" : missionId) {
            case "firstflight": return String.format(Locale.US,
                    "FIRST FLIGHT  %s   alt %.0f m   damage %d%%",
                    onGround > 0.5 ? "on the ground" : "airborne " + (int) (flightTime / 60) + " min",
                    alt, (int) (damage * 100));
            case "climb": return String.format(Locale.US, "HIGH CLIMB  %.0f / 3000 m", alt);
            case "speed": return String.format(Locale.US, "FULL SEND  %.0f / 480 kt", ias / KT2);
            case "crosscountry": return String.format(Locale.US, "CROSS-COUNTRY  %.1f / 50 km",
                    Math.hypot(lat - missionStartLat, (lon - missionStartLon) * Math.cos(Math.toRadians(lat))) * 111.0);
            case "precision": return "PRECISION  get airborne, then land with the sink under 1.5 m/s";
            case "night": return String.format(Locale.US, "NIGHT FLIGHT  it is dark up there");
            case "heli": return String.format(Locale.US, "ROTORWING  %.0f / 1000 m", alt);
        }
        return missionTitle;
    }

    String trainerPhaseName() {
        switch (trainerPhase) {
            case 0: return "approach briefing";
            case 1: return "speed check";
            case 2: return "flaps and gear";
            case 3: return "short final";
            case 4: return "flare";
            default: return "done";
        }
    }

    void startMission(int i) {
        missionId = MISSIONS[i][0];
        missionTitle = MISSIONS[i][1];
        missionBestAlt = 0; missionBestIas = 0;
        missionAirborne = false; missionDone = false;
        missionStartLat = lat; missionStartLon = lon;
        toast(missionTitle + ": " + MISSIONS[i][2]);
        atcSay(missionTitle + ". " + MISSIONS[i][2]);
        prefs.edit().putInt("aircraft", 0).apply();
        // the trainer replaces the mission machinery with its own flow
        showMainMenu();
    }

    /** Begin the approach trainer from the globe's chosen airport. */
    void startTrainer(double la, double lo) {
        missionId = "trainer";
        missionTitle = "Approach trainer";
        trainerPhase = 0;
        trainerDone = false;
        prefs.edit().putInt("startType", 2)
                   .putLong("spawnLat", Double.doubleToRawLongBits(la))
                   .putLong("spawnLon", Double.doubleToRawLongBits(lo))
                   .putInt("aircraft", 0).apply();
        atcSay("Approach training. I will talk you down.");
        setContentView(buildAircraftPicker(false));
    }

    void tickMission() {
        if (missionId == null || paused > 0.5) return;
        double kt = ias / KT2;
        boolean done = false;
        String result = null;
        switch (missionId) {
            case "firstflight":
                if (onGround < 0.5 && alt > 50) missionAirborne = true;
                if (missionAirborne && onGround > 0.5) {
                    if (damage < 0.25) { done = true; result = "A whole solo, wheels intact."; }
                    else { done = true; result = "Back on the ground, bent a little. Try again."; }
                }
                break;
            case "climb":
                if (alt > 3000) { done = true; result = String.format(Locale.US, "%.0f m up.", alt); }
                break;
            case "speed":
                if (kt > 480) { done = true; result = String.format(Locale.US, "%.0f kt.", kt); }
                break;
            case "crosscountry": {
                double km = Math.hypot(lat - missionStartLat,
                        (lon - missionStartLon) * Math.cos(Math.toRadians(lat))) * 111.0;
                if (km > 50) { done = true; result = String.format(Locale.US, "%.0f km out.", km); }
                break;
            }
            case "precision":
                // the landing detection in readState completes it
                break;
            case "night": {
                java.util.Calendar cal = java.util.Calendar.getInstance();
                int hour = cal.get(java.util.Calendar.HOUR_OF_DAY);
                if (flightTime > 120 && (hour >= 21 || hour <= 5)) {
                    done = true; result = "Flown in the dark.";
                }
                break;
            }
            case "heli":
                if (alt > 1000 && engineKind == 4) { done = true; result = "A thousand metres on the rotor."; }
                break;
            case "trainer":
                tickTrainer();
                break;
        }
        if (done) completeMission(missionId.equals("firstflight") && damage >= 0.25 ? false : true, result);
    }

    void completeMission(boolean win, String result) {
        if (missionId == null) return;
        final String id = missionId;
        int idx = -1;
        for (int i = 0; i < MISSIONS.length; i++) if (MISSIONS[i][0].equals(id)) idx = i;
        if ("trainer".equals(id)) idx = -1;
        if (win && idx >= 0) {
            if (flownMissions.add(id)) { }
            addXp(idx >= 0 && idx < MISSION_XP.length ? MISSION_XP[idx] : 100);
        }
        logFlight(win ? " ✔ " + missionTitle : " ✘ " + missionTitle);
        saveCareer();
        atcSay(win ? "Mission complete. " + (result == null ? "" : result) : "Mission failed. Try it again.");
        missionId = null;
        final String text = (win ? "COMPLETE  " : "FAILED   ") + missionTitle
                + (result == null ? "" : "\n" + result)
                + (win ? String.format(Locale.US, "\n\n+%d XP  (level %d, %d XP total)",
                        idx >= 0 ? MISSION_XP[idx] : 100, levelFor(xp), xp) : "\n\nNo XP this time.");
        ui.post(() -> new AlertDialog.Builder(this)
                .setTitle(missionTitle)
                .setMessage(text)
                .setPositiveButton("Back to the menu", (d, w) -> menuFromFlight())
                .setNegativeButton("Keep flying", null)
                .show());
    }

    // the approach trainer's coaching, from the approach geometry
    void tickTrainer() {
        if (trainerDone) return;
        double nm = aptDist / 1852.0;
        double ftAgl = agl * 3.28084;
        double kt = ias / KT2;
        switch (trainerPhase) {
            case 0:
                atcSay(String.format(Locale.US,
                        "Approach briefing: runway ahead, %.0f miles, %d feet. Fly the glideslope down.", nm, (int) ftAgl));
                trainerPhase = 1;
                break;
            case 1:
                if (nm < 5.5) {
                    atcSay("Five miles. Speed below 160 knots, flaps to the first notch.");
                    trainerPhase = 2;
                }
                break;
            case 2:
                if (nm < 3.5) {
                    atcSay("Three and a half miles. Gear down, speed below 130.");
                    trainerPhase = 3;
                }
                break;
            case 3:
                if (nm < 1.2) {
                    atcSay("Short final. Flaps full, aim at the threshold, sink 700 feet a minute.");
                    trainerPhase = 4;
                }
                break;
            case 4:
                if (ftAgl < 60 && onGround < 0.5) {
                    atcSay("Over the fence. Ease back and let it settle.");
                    trainerPhase = 5;
                }
                break;
            case 5:
                if (onGround > 0.5) {
                    trainerDone = true;
                    int score = (int) Math.max(0, 100 - Math.abs(vs) * 40);
                    String debrief = String.format(Locale.US,
                            "Debrief: touchdown at %.1f m/s sink, %d%% of the runway's start, %d out of 100.%s",
                            Math.abs(vs), (int) (aptDist > 0 ? Math.min(aptDist, 2000) : 0), score,
                            Math.abs(vs) < 1.0 ? " A greased one." : "");
                    completeMission(score >= 60, debrief);
                }
                break;
        }
    }

    // ---------------------------------------------------------------- screens
    // Career: the pilot's level, hours and landings.
    View buildCareer() {
        int nextLevelXp = (level + 1) * (level + 1) * 100;
        int prevLevelXp = level * level * 100;
        int into = xp - prevLevelXp;
        int span = nextLevelXp - prevLevelXp;
        LinearLayout box = menuPage("CAREER", String.format(Locale.US,
                "Level %d  ·  %d XP  ·  %d to the next level", level, xp, Math.max(0, nextLevelXp - xp)));

        TextView bar = new TextView(this);
        bar.setText(String.format(Locale.US, "[%s%s]  %d%%",
                "#".repeat(Math.max(0, (int) Math.round(20.0 * into / Math.max(span, 1)))),
                "·".repeat(Math.max(0, 20 - (int) Math.round(20.0 * into / Math.max(span, 1)))),
                100 * into / Math.max(span, 1)));
        bar.setTextColor(0xFFF5C518);
        bar.setTypeface(Typeface.MONOSPACE);
        bar.setTextSize(16);
        bar.setPadding(30, 0, 0, 18);
        box.addView(bar);

        box.addView(menuTile("FLIGHT HOURS",
                String.format(Locale.US, "%.1f h  (%d flights)", hoursMin / 60.0, flights), 0xFFE8ECF2));
        box.addView(menuTile("LANDINGS",
                String.format(Locale.US, "%d landings, %d of them greased", landings, landings), 0xFFE8ECF2));
        box.addView(menuTile("DISTANCE FLOWN",
                String.format(Locale.US, "%.0f km around the planet", distanceKm), 0xFFE8ECF2));
        box.addView(menuTile("MISSIONS FLOWN",
                flownMissions.size() + " of " + MISSIONS.length, 0xFFE8ECF2));

        Button back = menuTile("BACK", "", 0xFF76808F);
        back.setOnClickListener(v -> showMainMenu());
        box.addView(back);

        ScrollView sc = new ScrollView(this);
        sc.addView(box);
        return sc;
    }

    // Logbook: the last flights, newest last.
    View buildLogbook() {
        LinearLayout box = menuPage("LOGBOOK", "The pilot's own flights.");
        if (logbook.isEmpty()) {
            TextView e = new TextView(this);
            e.setText("No flights yet. The first one is the best one.");
            e.setTextColor(0xFF76808F);
            e.setTextSize(15);
            e.setPadding(30, 10, 30, 20);
            box.addView(e);
        }
        List<String> rev = new ArrayList<>(logbook);
        java.util.Collections.reverse(rev);
        for (String line : rev) {
            TextView t = new TextView(this);
            t.setText(line);
            t.setTextColor(line.contains("✔") ? 0xFF9BE27E : line.contains("✘") ? 0xFFFF7A5C : 0xFF929CAB);
            t.setTextSize(14);
            t.setPadding(30, 8, 30, 8);
            box.addView(t);
        }
        Button back = menuTile("BACK", "", 0xFF76808F);
        back.setOnClickListener(v -> showMainMenu());
        box.addView(back);

        ScrollView sc = new ScrollView(this);
        sc.addView(box);
        return sc;
    }

    // Activities: the missions and the trainer, with flown marks.
    View buildActivities() {
        LinearLayout box = menuPage("ACTIVITIES",
                "Missions and the approach trainer. All offline.");

        Button trainer = menuTile("APPROACH TRAINER",
                "A guided approach with a coach and a debrief: fly the final, get scored on the touchdown.",
                flownMissions.contains("trainer") ? 0xFF9BE27E : 0xFFF5C518);
        trainer.setOnClickListener(v -> {
            // train from wherever the player last was, on the nearest field
            setContentView(buildGlobeForTrainer());
        });
        box.addView(trainer);

        for (int i = 0; i < MISSIONS.length; i++) {
            final int idx = i;
            boolean flown = flownMissions.contains(MISSIONS[i][0]);
            Button b = menuTile(MISSIONS[i][1],
                    MISSIONS[i][2] + (flown ? "\n✔ flown" : ""),
                    flown ? 0xFF9BE27E : 0xFFE8ECF2);
            b.setOnClickListener(v -> startMission(idx));
            box.addView(b);
        }

        Button back = menuTile("BACK", "", 0xFF76808F);
        back.setOnClickListener(v -> showMainMenu());
        box.addView(back);

        ScrollView sc = new ScrollView(this);
        sc.addView(box);
        return sc;
    }

    /** The globe, but choosing a place starts the trainer there, not a flight. */
    View buildGlobeForTrainer() {
        LinearLayout box = menuPage("APPROACH TRAINER", "Pick the airport to fly the approach into.");
        GlobeView globe = new GlobeView(this);
        LinearLayout.LayoutParams glp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f);
        glp.setMargins(16, 0, 16, 0);
        globe.setLayoutParams(glp);
        box.addView(globe);

        final double[] pick = {lat, lon};
        TextView where = new TextView(this);
        where.setText(String.format(Locale.US, "%.4f, %.4f — the current position", lat, lon));
        where.setTextColor(0xFF929CAB);
        where.setTextSize(14);
        where.setPadding(24, 12, 24, 8);
        box.addView(where);

        Button go = new Button(this);
        go.setText("FLY THE APPROACH");
        go.setTextColor(0xFFE8ECF2);
        go.setTextSize(16);
        go.setBackgroundColor(0xFF232B36);
        go.setPadding(24, 18, 24, 18);
        go.setOnClickListener(v -> startTrainer(pick[0], pick[1]));
        box.addView(go);

        globe.setPickListener((la, lo) -> {
            pick[0] = la; pick[1] = lo;
            String[] apt = nearestMapAirport(la, lo);
            where.setText(String.format(Locale.US, "%.4f, %.4f%s", la, lo,
                    apt != null ? "  —  near " + apt[0] : ""));
        });
        return box;
    }

    // Settings: quality, speech, sound — the desktop's own sections.

    // ---------------------------------------------------------------- FGAddon hangar
    // FlightGear's aircraft collection, from the same feed the desktop's
    // hangar uses: the catalog is fetched and listed; a tap downloads the
    // package (over the phone's network), unpacks it, and it becomes
    // flyable — the same flight model, drawn with its own .ac mesh. The
    // downloads stay in the app's files dir: the game's space grows with
    // every aircraft taken.
    View buildHangar() {
        LinearLayout box = menuPage("HANGAR", "FlightGear's aircraft collection, downloaded over the network.");
        hangar.root().mkdirs();

        Button back = menuTile("BACK", "", 0xFF76808F);
        back.setOnClickListener(v -> showMainMenu());
        box.addView(back);

        TextView status = new TextView(this);
        status.setText("Reading the catalog…");
        status.setTextColor(0xFF929CAB);
        status.setTextSize(13);
        status.setPadding(30, 6, 30, 14);
        box.addView(status);

        LinearLayout list = new LinearLayout(this);
        list.setOrientation(LinearLayout.VERTICAL);

        ScrollView sc = new ScrollView(this);
        sc.addView(box);
        setContentView(sc);

        net.execute(() -> {
            // installed first, then the catalog
            java.util.List<Hangar.Entry> ins = new ArrayList<>();
            for (Hangar.Entry e : hangar.installed) ins.add(e);
            android.util.Log.d("FableFlight", "installed: " + ins.size());
            try {
                java.net.HttpURLConnection c = (java.net.HttpURLConnection)
                        new java.net.URL(Hangar.CATALOG).openConnection();
                c.setConnectTimeout(10000);
                c.setReadTimeout(20000);
                c.setRequestProperty("User-Agent", "FableFlightMobile/1.5 (maxi000q)");
                if (c.getResponseCode() == 200) {
                    hangar.loadCatalog(new String(WorldTiles.readAll(c.getInputStream())));
                }
            } catch (Exception e) {
                ui.post(() -> status.setText("The catalog is unreachable: " + e.getMessage()
                        + ". The installed aircraft still fly."));
            }
            ui.post(() -> {
                status.setText(hangar.catalog.isEmpty()
                        ? "No catalog — offline. Only the installed aircraft are listed."
                        : hangar.catalog.size() + " aircraft in the collection. Tap one to download it.");
                for (Hangar.Entry e : hangar.catalog) {
                    Button b = menuTile(e.name,
                            e.authors + "  ·  " + e.size, 0xFFE8ECF2);
                    b.setOnClickListener(v -> net.execute(() -> {
                        try {
                            hangar.install(e, what -> ui.post(() -> status.setText(what)));
                        } catch (Exception ex) {
                            ui.post(() -> status.setText("Download failed: " + ex.getMessage()));
                            return;
                        }
                        ui.post(() -> {
                            status.setText(e.name + " installed — it now flies from the aircraft picker.");
                            toast(e.name + " installed");
                        });
                    }));
                    list.addView(b);
                }
                box.addView(list, Math.min(box.getChildCount() - 2, box.getChildCount()));
                ((ScrollView) findViewById(android.R.id.content)).fullScroll(View.FOCUS_UP);
            });
        });
        box.addView(list);
        return sc;
    }

    View buildSettings() {
        LinearLayout box = menuPage("SETTINGS", "Graphics, sound, speech.");

        Button quality = menuTile("QUALITY", "Now " + QUALITY_NAMES[prefs.getInt("quality", 2)]
                + ". " + QUALITY_NOTES[prefs.getInt("quality", 2)], 0xFFE8ECF2);
        quality.setOnClickListener(v -> setContentView(buildQualityChange()));
        box.addView(quality);

        Button speech = menuTile("ATC SPEECH", ttsOn ? "On — the calls are spoken" : "Off — quiet skies", 0xFFE8ECF2);
        speech.setOnClickListener(v -> {
            ttsOn = !ttsOn;
            prefs.edit().putBoolean("ttsOn", ttsOn).apply();
            setContentView(buildSettings());
        });
        box.addView(speech);

        Button sound = menuTile("ENGINE SOUND", soundOn ? "On — engine, wind, warnings" : "Off — silence", 0xFFE8ECF2);
        sound.setOnClickListener(v -> {
            soundOn = !soundOn;
            prefs.edit().putBoolean("soundOn", soundOn).apply();
            if (audio != null) audio.quiet = !soundOn;
            setContentView(buildSettings());
        });
        box.addView(sound);

        Button reset = menuTile("RESET THE PILOT", "Erase the career, logbook and progress", 0xFFFF7A5C);
        reset.setOnClickListener(v -> new AlertDialog.Builder(this)
                .setTitle("Reset the pilot?")
                .setMessage("The career, the logbook and the mission marks are erased. The settings stay.")
                .setPositiveButton("Erase", (d, w) -> {
                    prefs.edit().remove("xp").remove("flights").remove("landings")
                            .remove("hoursMin").remove("distanceKm").remove("flownMissions")
                            .remove("logbook").apply();
                    loadCareer();
                    showMainMenu();
                })
                .setNegativeButton("Keep", null).show());
        box.addView(reset);

        Button back = menuTile("BACK", "", 0xFF76808F);
        back.setOnClickListener(v -> showMainMenu());
        box.addView(back);

        ScrollView sc = new ScrollView(this);
        sc.addView(box);
        return sc;
    }

    View buildQualityChange() {
        LinearLayout box = menuPage("QUALITY", "Takes effect on the next flight.");
        for (int i = 0; i < 6; i++) {
            final int q = i;
            Button b = menuTile(QUALITY_NAMES[i], QUALITY_NOTES[i], 0xFFE8ECF2);
            b.setOnClickListener(v -> {
                prefs.edit().putInt("quality", q).apply();
                toast("Quality: " + QUALITY_NAMES[q] + " (next flight)");
                setContentView(buildSettings());
            });
            box.addView(b);
        }
        Button back = menuTile("BACK", "", 0xFF76808F);
        back.setOnClickListener(v -> setContentView(buildSettings()));
        box.addView(back);
        ScrollView sc = new ScrollView(this);
        sc.addView(box);
        return sc;
    }

    void toast(String s) { Toast.makeText(this, s, Toast.LENGTH_LONG).show(); }

    static final double KT2 = 0.5144444;
    // the imagery zoom by quality preset (the desktop's fine/coarse feeds)
    static final int[] WORLD_ZOOM = { 11, 11, 12, 13 };

    // ---------------------------------------------------------------- engine sound
    // The flight's sound, synthesised from the state the engine reports: the
    // engine itself by kind (piston buzz, fan whine, rocket roar, rotor
    // chop), the wind by airspeed, the stall warning's beeper. No samples to
    // ship — the desktop's recordings could not fit, so the phone carries the
    // synthesis instead.
    class EngineSound implements Runnable {
        static final int SR = 44100, BUF = 2048;
        Thread th;
        volatile boolean on, quiet;
        AudioTrack track;
        final java.util.Random rnd = new java.util.Random(1);
        double phase = 0;   // the oscillators' phase, carried across buffers

        void start() {
            track = new AudioTrack.Builder()
                    .setAudioAttributes(new android.media.AudioAttributes.Builder()
                            .setUsage(android.media.AudioAttributes.USAGE_GAME)
                            .setContentType(android.media.AudioAttributes.CONTENT_TYPE_SONIFICATION)
                            .build())
                    .setAudioFormat(new android.media.AudioFormat.Builder()
                            .setEncoding(android.media.AudioFormat.ENCODING_PCM_FLOAT)
                            .setSampleRate(SR)
                            .setChannelMask(android.media.AudioFormat.CHANNEL_OUT_MONO)
                            .build())
                    .setTransferMode(AudioTrack.MODE_STREAM)
                    .setBufferSizeInBytes(BUF * 4)
                    .build();
            track.play();
            on = true;
            quiet = !soundOn;
            th = new Thread(this, "fable-audio");
            th.start();
        }

        public void run() {
            while (on) {
                track.write(synth(BUF), 0, BUF, AudioTrack.WRITE_BLOCKING);
            }
        }

        void pause() { if (track != null) track.pause(); }
        void resume() { if (track != null && soundOn) track.play(); }
        void stop() {
            on = false;
            if (th != null) { try { th.join(100); } catch (InterruptedException ignored) { } }
            if (track != null) track.release();
        }

        float[] synth(int n) {
            float[] out = new float[n];
            // read the state mirror the GL thread keeps, not the engine
            // directly: one native call from this audio thread raced the
            // render thread's writes — mirrors are plain doubles, safe to
            // read while they are written
            double iasA = 0, n1A = 0, stallA = 0, thrA = 0;
            int kind = 0, engOn = 0, pausedA = 0;
            iasA = ias; n1A = n1; stallA = stall; thrA = throttle;
            engOn = engineOn; kind = engineKind; pausedA = paused;
            double wind = 0;
            for (int i = 0; i < n; i++) {
                double t = phase + (double) i / SR;   // phase carries across buffers
                double a = 0;
                if (engOn == 1) {
                    switch (kind) {
                        case 0: {   // piston: a buzz that rises with the throttle
                            double f = 38 + 62 * thrA;
                            double ph = (t * f) % 1.0;
                            a += (Math.abs(2 * ph - 1) - 0.5) * (0.10 + 0.16 * thrA);
                            a += Math.sin(2 * Math.PI * 2 * f * t) * 0.05;
                            break;
                        }
                        case 1: {   // turbofan: a whine that follows N1
                            double f = 170 + 900 * n1A;
                            a += Math.sin(2 * Math.PI * f * t) * (0.05 + 0.13 * n1A);
                            a += Math.sin(4 * Math.PI * f * t) * 0.05 * n1A;
                            double nz = rnd.nextDouble() * 2 - 1;
                            a += nz * 0.05 * Math.max(0, n1A - 0.25);
                            break;
                        }
                        case 2: case 3: {   // rockets: roar
                            double nz = rnd.nextDouble() * 2 - 1;
                            a += nz * (0.20 + 0.35 * thrA);
                            a += Math.sin(2 * Math.PI * 27 * t) * 0.10 * thrA;
                            break;
                        }
                        case 4: {   // rotor: blade chop over a turbine whine
                            double f = 500 + 700 * n1A;
                            double chop = 0.5 + 0.5 * Math.sin(2 * Math.PI * 16 * t);
                            double nz = rnd.nextDouble() * 2 - 1;
                            a += nz * chop * 0.16;
                            a += Math.sin(2 * Math.PI * f * t) * 0.05;
                            break;
                        }
                    }
                }
                // wind: filtered noise by airspeed
                double nz = rnd.nextDouble() * 2 - 1;
                wind = wind * 0.92 + nz * 0.08;
                double wv = Math.min(1, iasA / 140.0);
                a += wind * wv * wv * 0.30;
                // the stall warning's beeper
                if (stallA > 0.3) {
                    double b = Math.sin(2 * Math.PI * 420 * t) > 0 ? 0.16 : -0.16;
                    a += b;
                }
                if (pausedA > 0.5 || quiet) a *= 0.05;
                out[i] = (float) Math.max(-0.6, Math.min(0.6, a));
            }
            phase += (double) n / SR;
            phase = phase % 1.0;   // keep the phase bounded
            return out;
        }
    }

    // ---------------------------------------------------------------- ATC speech
    // The desktop game's ATC speaks with Kokoro ONNX voices and hears a real
    // microphone through whisper; a phone cannot carry either, so ATC speaks
    // through Android's TTS — every call the desktop makes, same words.
    void atcSay(String line) {
        if (ttsReady && tts != null && ttsOn) {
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
    // Loaded once at boot: the globe, the map and every flight read it.
    boolean airportsLoadedOnce = false;
    void loadAirports() {
        if (airportsLoadedOnce) return;
        airportsLoadedOnce = true;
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
                // keep the map's copy of the database
                synchronized (mapIdents) {
                    mapIdents.clear(); mapLats.clear(); mapLons.clear(); mapKinds.clear();
                    mapIdents.addAll(idents); mapLats.addAll(lats); mapLons.addAll(lons); mapKinds.addAll(kinds);
                }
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
