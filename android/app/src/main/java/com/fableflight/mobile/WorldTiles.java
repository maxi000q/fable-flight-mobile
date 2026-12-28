package com.fableflight.mobile;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;

import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.util.HashSet;
import java.util.Set;
import java.util.concurrent.ExecutorService;

/**
 * The world, streamed from the same two feeds the desktop game streams
 * (world.rs): Esri World Imagery for the satellite view and AWS terrain
 * tiles (terrarium PNGs) for the real elevation. Tiles are cached on disk
 * so a place flown once shows instantly (and offline) the next time.
 *
 * Everything decodes on the worker threads; what the native engine gets
 * is pixels it can queue to the GL thread.
 */
class WorldTiles {
    static final String IMG_URL = "https://server.arcgisonline.com/ArcGIS/rest/services/World_Imagery/MapServer/tile/";
    static final String ELEV_URL = "https://s3.amazonaws.com/elevation-tiles-prod/terrarium/";

    final Context ctx;
    final ExecutorService ex;
    final Set<String> queued = new HashSet<>();     // in flight or done
    int zoom = 12;                                   // follows the quality preset

    WorldTiles(Context c, ExecutorService e) { ctx = c; ex = e; }

    /** The tiles covering radius cells around a position, at the zoom. */
    static int[] wanted(int z, double lat, double lon, int radius) {
        double cx = (lon + 180.0) / 360.0 * (1 << z);
        double la = Math.toRadians(lat);
        double cy = (1.0 - Math.log(Math.tan(la) + 1.0 / Math.cos(la)) / Math.PI) / 2.0 * (1 << z);
        return new int[]{ (int) Math.floor(cx) - radius, (int) Math.floor(cx) + radius,
                          (int) Math.floor(cy) - radius, (int) Math.floor(cy) + radius };
    }

    /**
     * Fetch the imagery tiles around the aircraft (and the elevation under
     * them at half the zoom, one elevation tile covers four imagery tiles).
     * Call it every few hundred milliseconds from the flight.
     */
    void update(double lat, double lon, int radius) {
        int z = zoom;
        int[] r = wanted(z, lat, lon, radius);
        // imagery
        for (int yy = r[2]; yy <= r[3]; yy++) for (int xx = r[0]; xx <= r[1]; xx++) {
            final int x = xx, y = yy;
            if (x < 0 || x >= (1 << z) || y < 0 || y >= (1 << z)) continue;
            String key = "i" + z + "/" + x + "/" + y;
            if (queued.contains(key)) continue;
            queued.add(key);
            ex.execute(() -> fetchImg(z, x, y));
        }
        // elevation at z-1 (coarser: heights are smooth)
        int ze = Math.max(z - 1, 9);
        int[] re = wanted(ze, lat, lon, (radius + 1) / 2 + 1);
        for (int yy = re[2]; yy <= re[3]; yy++) for (int xx = re[0]; xx <= re[1]; xx++) {
            final int x = xx, y = yy;
            if (x < 0 || x >= (1 << ze) || y < 0 || y >= (1 << ze)) continue;
            String key = "e" + ze + "/" + x + "/" + y;
            if (queued.contains(key)) continue;
            queued.add(key);
            ex.execute(() -> fetchElev(ze, x, y));
        }
    }

    File cacheDir(String kind) { return new File(ctx.getFilesDir(), "tiles/" + kind); }

    byte[] get(String kind, String name) {
        File f = new File(cacheDir(kind), name);
        if (!f.exists()) return null;
        try (java.io.FileInputStream in = new java.io.FileInputStream(f)) {
            return WorldTiles.readAll(in);
        } catch (Exception e) { return null; }
    }

    static byte[] readAll(InputStream in) throws Exception {
        java.io.ByteArrayOutputStream o = new java.io.ByteArrayOutputStream();
        byte[] b = new byte[8192];
        int n;
        while ((n = in.read(b)) > 0) o.write(b, 0, n);
        return o.toByteArray();
    }

    byte[] http(String url) throws Exception {
        HttpURLConnection c = (HttpURLConnection) new URL(url).openConnection();
        c.setConnectTimeout(8000);
        c.setReadTimeout(12000);
        c.setRequestProperty("User-Agent", "FableFlightMobile/1.5 (maxi000q)");
        if (c.getResponseCode() != 200) throw new RuntimeException("http " + c.getResponseCode());
        return readAll(c.getInputStream());
    }

    void fetchImg(int z, int x, int y) {
        String name = z + "_" + x + "_" + y + ".jpg";
        try {
            byte[] data = get("img", name);
            if (data == null) {
                data = http(IMG_URL + z + "/" + y + "/" + x);
                try (FileOutputStream o = new FileOutputStream(new File(cacheDir("img"), name))) {
                    o.write(data);
                }
            }
            Bitmap bm = BitmapFactory.decodeByteArray(data, 0, data.length);
            if (bm == null) return;
            int w = bm.getWidth(), h = bm.getHeight();
            int[] px = new int[w * h];
            bm.getPixels(px, 0, w, 0, 0, w, h);
            bm.recycle();
            GlBridge.queueImgTile(z, x, y, px, w, h);
        } catch (Exception e) {
            // offline or refused: the procedural world stands in
        }
    }

    void fetchElev(int z, int x, int y) {
        String name = z + "_" + x + "_" + y + ".png";
        try {
            byte[] data = get("elev", name);
            if (data == null) {
                data = http(ELEV_URL + z + "/" + x + "/" + y + ".png");
                try (FileOutputStream o = new FileOutputStream(new File(cacheDir("elev"), name))) {
                    o.write(data);
                }
            }
            Bitmap bm = BitmapFactory.decodeByteArray(data, 0, data.length);
            if (bm == null) return;
            int w = bm.getWidth(), h = bm.getHeight();
            // terrarium: elevation_m = R * 256 + G + B / 256 - 32768
            float[] hf = new float[w * h];
            for (int j = 0; j < h; j++) {
                int[] row = new int[w];
                bm.getPixels(row, 0, w, 0, j, w, 1);
                for (int i = 0; i < w; i++) {
                    int c = row[i];
                    float r = (c >> 16) & 0xFF, g = (c >> 8) & 0xFF, b = c & 0xFF;
                    hf[j * w + i] = r * 256 + g + b / 256 - 32768;
                }
            }
            bm.recycle();
            GlBridge.queueElevTile(z, x, y, hf, hf.length);
        } catch (Exception e) {
            // offline: the procedural terrain stands in
        }
    }
}
