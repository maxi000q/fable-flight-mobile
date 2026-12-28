package com.fableflight.mobile;

import android.content.Context;

import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.util.ArrayList;
import java.util.List;

/**
 * The FGAddon hangar: FlightGear's aircraft collection (the same feed the
 * desktop game's hangar uses, hangar.rs — catalog.xml on the mirrors),
 * browsed, downloaded over the phone's network, unpacked, and flown with
 * our flight model at the numbers its -set.xml carries, drawn with its own
 * .ac model. Downloads live in the app's files dir and survive restarts:
 * the space the game uses grows with every aircraft taken.
 */
class Hangar {
    static final String CATALOG = "https://mirrors.ibiblio.org/flightgear/ftp/Aircraft-2020/catalog.xml";

    static class Entry {
        String id, name, authors, size;
        String url;
        File dir;
    }

    final Context ctx;
    final java.util.concurrent.ExecutorService ex;
    final List<Entry> catalog = new ArrayList<>();
    final List<Entry> installed = new ArrayList<>();

    Hangar(Context c, java.util.concurrent.ExecutorService e) { ctx = c; ex = e; }

    File root() { return new File(ctx.getFilesDir(), "fgaddon"); }

    /** The catalog, parsed from its XML (aircraft entries with urls). */
    void loadCatalog(String xml) {
        catalog.clear();
        int at = 0;
        while (true) {
            int st = xml.indexOf("<aircraft", at);
            if (st < 0) break;
            int en = xml.indexOf("</aircraft>", st);
            if (en < 0) break;
            String tag = xml.substring(st, en);
            Entry e = new Entry();
            e.id = attr(tag, "id");
            e.name = attr(tag, "name");
            e.authors = attr(tag, "authors");
            e.size = attr(tag, "size");
            e.url = attr(tag, "url");
            if (e.url != null && !e.url.isEmpty()) catalog.add(e);
            at = en + 11;
        }
    }

    static String attr(String tag, String name) {
        int p = tag.indexOf(name + "=\"");
        if (p < 0) return null;
        p += name.length() + 3;
        int e = tag.indexOf('"', p);
        if (e < 0) return null;
        String v = tag.substring(p, e);
        return v.replace("&amp;", "&").replace("&lt;", "<").replace("&gt;", ">").replace("&quot;", "\"");
    }

    interface Progress { void step(String what); }

    /** Download a package and unpack it. Runs on the worker; reports steps. */
    void install(Entry e, Progress p) throws Exception {
        File dir = new File(root(), e.id);
        if (dir.exists() || downloadZip(e, dir, p)) { }
        e.dir = dir;
        if (!installed.contains(e)) installed.add(e);
    }

    boolean downloadZip(Entry e, File dir, Progress p) throws Exception {
        p.step("Downloading " + e.name + "…");
        java.net.HttpURLConnection c = (java.net.HttpURLConnection) new java.net.URL(e.url).openConnection();
        c.setConnectTimeout(10000);
        c.setReadTimeout(60000);
        c.setRequestProperty("User-Agent", "FableFlightMobile/1.5 (maxi000q)");
        if (c.getResponseCode() != 200) throw new RuntimeException("http " + c.getResponseCode());
        File zf = new File(root(), e.id + ".zip");
        try (InputStream in = c.getInputStream(); FileOutputStream o = new FileOutputStream(zf)) {
            byte[] b = new byte[16384];
            int n;
            while ((n = in.read(b)) > 0) o.write(b, 0, n);
        }
        p.step("Unpacking…");
        unzip(zf, dir);
        zf.delete();
        return true;
    }

    static void unzip(File zip, File into) throws Exception {
        into.mkdirs();
        try (java.util.zip.ZipInputStream z = new java.util.zip.ZipInputStream(
                new java.io.FileInputStream(zip))) {
            java.util.zip.ZipEntry en;
            byte[] b = new byte[16384];
            while ((en = z.getNextEntry()) != null) {
                File out = new File(into, en.getName());
                if (en.isDirectory()) { out.mkdirs(); continue; }
                File parent = out.getParentFile();
                if (parent != null) parent.mkdirs();
                try (FileOutputStream o = new FileOutputStream(out)) {
                    int n;
                    while ((n = z.read(b)) > 0) o.write(b, 0, n);
                }
            }
        }
    }

    /** Find the package's -set.xml (the aircraft's definition). */
    File[] findSets(File dir) {
        List<File> out = new ArrayList<>();
        collectSets(dir, out, 0);
        return out.toArray(new File[0]);
    }

    void collectSets(File d, List<File> out, int depth) {
        if (depth > 4) return;
        File[] fs = d.listFiles();
        if (fs == null) return;
        for (File f : fs) {
            if (f.isDirectory()) collectSets(f, out, depth + 1);
            else if (f.getName().endsWith("-set.xml")) out.add(f);
        }
    }

    /** The numbers to fly it with: read from the -set.xml's jsbsim/model blocks. */
    static double[] specFromSet(File setXml) {
        String xml = readFile(setXml);
        double mass = num(xml, "<mass", 2000);
        double span = num(xml, "<wing-span", 12);
        double area = num(xml, "<wing-area", 18);
        double thrust = num(xml, "<max-thrust", 3000);
        return new double[]{ mass, span, area, thrust };
    }

    static String readFile(File f) {
        try (InputStream in = new java.io.FileInputStream(f)) {
            java.io.ByteArrayOutputStream o = new java.io.ByteArrayOutputStream();
            byte[] b = new byte[8192];
            int n;
            while ((n = in.read(b)) > 0) o.write(b, 0, n);
            return new String(o.toByteArray());
        } catch (Exception e) { return ""; }
    }

    static double num(String xml, String tag, double def) {
        int p = xml.indexOf(tag);
        while (p >= 0) {
            int e = xml.indexOf('>', p);
            if (e < 0) break;
            int cl = xml.indexOf('<', e + 1);
            if (cl < 0) break;
            try {
                String v = xml.substring(e + 1, cl).trim().replace("lb", "").replace("ft", "")
                        .replace("kg", "").replace("m2", "").replace("lbf", "").replace("N", "").trim();
                return Double.parseDouble(v.split("\\s+")[0]);
            } catch (Exception ignored) { }
            p = xml.indexOf(tag, cl);
        }
        return def;
    }

    /** The package's .ac model, parsed: vertices, normals, faces, colours. */
    static float[] meshFromAc(File acFile) {
        List<Float> out = new ArrayList<>(60000);
        try (java.io.BufferedReader r = new java.io.BufferedReader(
                new java.io.InputStreamReader(new java.io.FileInputStream(acFile)))) {
            List<double[]> verts = new ArrayList<>();
            List<double[]> norms = new ArrayList<>();
            List<int[]> faces = new ArrayList<>();       // 3 v idx + 3 n idx + rgb
            List<float[]> mats = new ArrayList<>();
            String line;
            while ((line = r.readLine()) != null) {
                line = line.trim();
                if (line.startsWith("numvert")) {
                    int n = Integer.parseInt(line.split("\\s+")[1]);
                    for (int i = 0; i < n; i++) {
                        String[] p = r.readLine().trim().split("\\s+");
                        verts.add(new double[]{ Double.parseDouble(p[0]), Double.parseDouble(p[1]), Double.parseDouble(p[2]) });
                    }
                } else if (line.startsWith("numsurf")) {
                    int n = Integer.parseInt(line.split("\\s+")[1]);
                    for (int i = 0; i < n; i++) {
                        String s = r.readLine().trim();      // SURF ...
                        while (!s.startsWith("refs") && s.length() > 0) {
                            if (s.startsWith("mat ")) {
                                int mi = Integer.parseInt(s.split("\\s+")[1]);
                                while (mats.size() <= mi) mats.add(new float[]{ 0.8f, 0.8f, 0.82f });
                                if (mats.get(mi)[0] >= 0.79f && mats.get(mi)[2] >= 0.79f) { }
                            }
                            s = r.readLine();
                            if (s == null) break;
                            s = s.trim();
                        }
                        if (s == null) break;
                        int refs = Integer.parseInt(s.split("\\s+")[1]);
                        int[] idx = new int[refs * 2];
                        for (int k = 0; k < refs; k++) {
                            String[] p = r.readLine().trim().split("\\s+");
                            idx[k * 2] = Integer.parseInt(p[0]);
                            idx[k * 2 + 1] = Integer.parseInt(p[1]);
                        }
                        if (refs >= 3) faces.add(idx);
                    }
                } else if (line.startsWith("OBJECT poly")) {
                    verts.clear(); norms.clear(); faces.clear();
                } else if (line.startsWith("MATERIAL")) {
                    // MATERIAL "name" rgb <r g b> ... — take the diffuse rgb
                    String[] p = line.split("\\s+");
                    try {
                        int q = 0;
                        for (int k = 0; k < p.length; k++) if (p[k].startsWith("rgb")) q = k + 1;
                        if (q + 2 < p.length)
                            mats.add(new float[]{ Float.parseFloat(p[q]), Float.parseFloat(p[q + 1]), Float.parseFloat(p[q + 2]) });
                        else mats.add(new float[]{ 0.8f, 0.8f, 0.82f });
                    } catch (Exception e) { mats.add(new float[]{ 0.8f, 0.8f, 0.82f }); }
                }
            }
            // triangles from every face (a fan), flat normals from the plane
            for (int[] f : faces) {
                double[] a = verts.get(f[0]), b = verts.get(f[1]);
                double[] ux = new double[]{ b[0] - a[0], b[1] - a[1], b[2] - a[2] };
                for (int k = 2; k < f.length / 2; k++) {
                    double[] c = verts.get(f[k * 2]);
                    double[] vx = new double[]{ c[0] - a[0], c[1] - a[1], c[2] - a[2] };
                    double nx = ux[1] * vx[2] - ux[2] * vx[1];
                    double ny = ux[2] * vx[0] - ux[0] * vx[2];
                    double nz = ux[0] * vx[1] - ux[1] * vx[0];
                    double nl = Math.sqrt(nx * nx + ny * ny + nz * nz);
                    if (nl < 1e-12) continue;
                    nx /= nl; ny /= nl; nz /= nl;
                    float colr = 0.82f, colg = 0.83f, colb = 0.85f;
                    for (double[] v : new double[][]{ a, b, c }) {
                        out.add((float) v[0]); out.add((float) v[1]); out.add((float) v[2]);
                        out.add((float) nx); out.add((float) ny); out.add((float) nz);
                        out.add(colr); out.add(colg); out.add(colb);
                    }
                }
            }
        } catch (Exception e) { return new float[0]; }
        float[] arr = new float[out.size()];
        for (int i = 0; i < arr.length; i++) arr[i] = out.get(i);
        return arr;
    }

    /** Find the package's .ac model file (the biggest, or any). */
    File findAc(File dir) {
        List<File> out = new ArrayList<>();
        collectAc(dir, out, 0);
        File best = null;
        for (File f : out) if (best == null || f.length() > best.length()) best = f;
        return best;
    }

    void collectAc(File d, List<File> out, int depth) {
        if (depth > 5) return;
        File[] fs = d.listFiles();
        if (fs == null) return;
        for (File f : fs) {
            if (f.isDirectory()) collectAc(f, out, depth + 1);
            else if (f.getName().endsWith(".ac") || (f.getName().endsWith(".gz") && f.getName().contains("ac"))) out.add(f);
        }
    }
}
