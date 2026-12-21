package com.fableflight.mobile;

/** The JNI bridge to the native engine (fable_render.cpp). */
public final class GlBridge {
    // Load the native engine
    static { System.loadLibrary("fableflight"); }

    public static native boolean nativeInit(int acIndex);
    public static native void nativeResize(int w, int h);
    public static native void nativeRender(double dt);
    public static native void nativeSetControls(double pitch, double roll, double yaw, double throttle);
    public static native void nativeAction(int action);        // 0 gear, 1 flaps dn, 2 flaps up, 3 brakes,
                                                              // 4 parking, 5 spoilers, 6 reversers, 7 engine,
                                                              // 8 afterburner, 9 camera, 10 pause
    public static native void nativeSetQuality(int quality);   // 0..5
    public static native void nativeSpawnAt(double lat, double lon, double hdgDeg, double altM);
    public static native double[] nativeState();               // instrument snapshot
    public static native String nativeAptInfo();
    public static native String nativeMessage();
    public static native void nativeSetWeather(double windDir, double windKt, double gustKt,
                                               double visM, double tempC, double dewC, double qnh);
    public static native void nativeSetTod(double tod);
    public static native void nativeSetCam(double yaw, double pitch);
    public static native void nativeAddAirports(String[] idents, String[] names, double[] lats,
                                                 double[] lons, int[] kinds, int[] nrwys, double[] longest);
    public static native int nativeAircraftCount();
    public static native String nativeAircraftInfo(int i);     // name|blurb|id

    private GlBridge() {}
}
