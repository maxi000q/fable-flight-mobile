package com.fableflight.mobile;

/** The JNI bridge to the native engine (fable_render.cpp).
 *  The library loads safely: if the native side is missing or incompatible,
 *  the game still shows its menus and picker instead of crashing at the
 *  first button press (the old instant-crash path). */
public final class GlBridge {
    private static boolean loaded = false;
    private static String loadError = "";

    static {
        try {
            System.loadLibrary("fableflight");
            loaded = true;
        } catch (Throwable t) {
            android.util.Log.e("FableFlight", "native lib unavailable: " + t);
            loadError = String.valueOf(t);
            loaded = false;
        }
    }

    public static boolean isNativeReady() { return loaded; }

    /** Why the native library failed to load, for the failure screen. */
    public static String loadError() { return loadError.isEmpty() ? "unknown error" : loadError; }

    public static boolean init(int acIndex) { return loaded && nativeInit(acIndex); }
    public static void resize(int w, int h) { if (loaded) nativeResize(w, h); }
    public static void render(double dt) { if (loaded) nativeRender(dt); }
    public static void setControls(double p, double r, double y, double t) {
        if (loaded) nativeSetControls(p, r, y, t);
    }
    public static void action(int a) { if (loaded) nativeAction(a); }
    public static void setQuality(int q) { if (loaded) nativeSetQuality(q); }
    public static void spawnAt(double la, double lo, double hdg, double alt) {
        if (loaded) nativeSpawnAt(la, lo, hdg, alt);
    }
    public static double[] state() { return loaded ? nativeState() : null; }
    public static double[] traffic() { return loaded ? nativeTraffic() : new double[0]; }
    public static String aptInfo() { return loaded ? nativeAptInfo() : ""; }
    public static String message() { return loaded ? nativeMessage() : ""; }
    public static void setWeather(double wd, double wk, double g, double v, double t, double d, double q) {
        if (loaded) nativeSetWeather(wd, wk, g, v, t, d, q);
    }
    public static void setTod(double tod) { if (loaded) nativeSetTod(tod); }
    public static void setCam(double yaw, double pitch) { if (loaded) nativeSetCam(yaw, pitch); }
    public static void addAirports(String[] id, String[] nm, double[] la, double[] lo,
                                   int[] kd, int[] rw, double[] lg) {
        if (loaded) nativeAddAirports(id, nm, la, lo, kd, rw, lg);
    }

    // ---- raw natives (never called directly; every public wrapper guards on `loaded`) ----
    private static native boolean nativeInit(int acIndex);
    private static native void nativeResize(int w, int h);
    private static native void nativeRender(double dt);
    private static native void nativeSetControls(double pitch, double roll, double yaw, double throttle);
    private static native void nativeAction(int action);        // 0 gear, 1 flaps dn, 2 flaps up, 3 brakes,
                                                              // 4 parking, 5 spoilers, 6 reversers, 7 engine,
                                                              // 8 afterburner, 9 camera, 10 pause
    private static native void nativeSetQuality(int quality);  // 0..5
    private static native void nativeSpawnAt(double lat, double lon, double hdgDeg, double altM);
    private static native double[] nativeState();              // instrument snapshot
    private static native String nativeAptInfo();
    private static native String nativeMessage();
    private static native void nativeSetWeather(double windDir, double windKt, double gustKt,
                                               double visM, double tempC, double dewC, double qnh);
    private static native void nativeSetTod(double tod);
    private static native void nativeSetCam(double yaw, double pitch);
    private static native void nativeAddAirports(String[] idents, String[] names, double[] lats,
                                                double[] lons, int[] kinds, int[] nrwys, double[] longest);
    public static void setAssets(Object mgr) { if (loaded) nativeSetAssets(mgr); }
    public static void queueImgTile(int z, int x, int y, int[] pixels, int w, int h) {
        if (loaded) nativeQueueImgTile(z, x, y, pixels, w, h);
    }
    public static void queueElevTile(int z, int x, int y, float[] heights, int n) {
        if (loaded) nativeQueueElevTile(z, x, y, heights, n);
    }

    private static native int nativeAircraftCount();
    private static native String nativeAircraftInfo(int i);   // name|blurb|id
    private static native double[] nativeTraffic();           // lat,lon,alt,hdg,kt per aircraft
    public static void addExternal(String name, String blurb, double[] spec, float[] mesh) {
        if (loaded) nativeAddExternal(name, blurb, spec, mesh);
    }
    public static void clearExternals() { if (loaded) nativeClearExternals(); }

    private static native void nativeSetAssets(Object mgr);
    private static native void nativeAddExternal(String name, String blurb, double[] spec, float[] mesh);
    private static native void nativeClearExternals();
    private static native void nativeQueueImgTile(int z, int x, int y, int[] pixels, int w, int h);
    private static native void nativeQueueElevTile(int z, int x, int y, float[] heights, int n);

    private GlBridge() {}
}
