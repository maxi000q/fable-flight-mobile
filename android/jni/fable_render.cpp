// fable_render.cpp — GLES3 renderer and the JNI bridge for FableFlight mobile.
// Draw path: sky gradient dome -> sun -> terrain grid rings -> water -> runway
// pads -> aircraft (chase/cockpit) -> HUD drawn in Java (system overlay).
#include "fable_engine.hpp"
#include <jni.h>
#include <android/log.h>
#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <GLES3/gl3.h>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>
#include <mutex>

#undef TAG
#define TAG "FableRender"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace fable {

// ---------------------------------------------------------------- shaders
static const char* VS_SKY = R"(#version 300 es
precision highp float;
layout(location = 0) in vec3 aPos;
out vec3 vDir;
void main(){ vDir = aPos; gl_Position = vec4(aPos.xy, 0.9999, 1.0); })";
static const char* FS_SKY = R"(#version 300 es
precision highp float;
in vec3 vDir; out vec4 o;
uniform vec3 uSun; uniform float uTod; uniform float uHaze;
void main(){
  vec3 d = normalize(vDir);
  float up = clamp(d.y, -1.0, 1.0);
  float sun = max(dot(d, normalize(uSun)), 0.0);
  // day/night mix
  float day = clamp(sin(uTod * 3.14159 / 12.0) + 0.2, 0.0, 1.0);
  vec3 dayzen = vec3(0.25, 0.45, 0.85), dayhor = vec3(0.75, 0.82, 0.90);
  vec3 nightzen = vec3(0.02, 0.03, 0.07), nighthor = vec3(0.06, 0.07, 0.12);
  vec3 zen = mix(nightzen, dayzen, day), hor = mix(nighthor, dayhor, day);
  vec3 col = mix(hor, zen, pow(clamp(up, 0.0, 1.0), 0.55));
  col += vec3(1.0, 0.8, 0.5) * pow(sun, 220.0) * 2.0;          // disc
  col += vec3(1.0, 0.55, 0.25) * pow(sun, 10.0) * 0.35 * day;  // glow
  o = vec4(col, 1.0);
})";

static const char* VS_TERRAIN = R"(#version 300 es
precision highp float;
layout(location = 0) in vec3 aPos;
layout(location = 1) in float aH;
uniform mat4 uVP; uniform vec3 uEye;
out float vH; out vec3 vWorld; out float vDist;
void main(){
  vWorld = aPos; vH = aH; vDist = distance(aPos, uEye);
  gl_Position = uVP * vec4(aPos, 1.0);
})";
static const char* FS_TERRAIN = R"(#version 300 es
precision highp float;
in float vH; in vec3 vWorld; in float vDist;
uniform vec3 uSun; uniform float uTod; uniform float uLOD;
out vec4 o;
void main(){
  float day = clamp(sin(uTod * 3.14159 / 12.0) + 0.2, 0.0, 1.0);
  float h = vH;
  // the sea: depth-shaded water, brightened toward the sun
  if (h < 0.0) {
    float d = clamp(-h / 900.0, 0.0, 1.0);
    vec3 col = mix(vec3(0.10, 0.28, 0.46), vec3(0.01, 0.06, 0.18), d);
    col += vec3(0.25, 0.28, 0.30) * clamp(dot(normalize(vWorld), normalize(uSun)), 0.0, 1.0) * 0.6;
    col *= mix(0.3, 1.0, day);
    o = vec4(col, 1.0); return;
  }
  vec3 low = vec3(0.28, 0.42, 0.20), mid = vec3(0.45, 0.45, 0.30), high = vec3(0.55, 0.50, 0.44), snow = vec3(0.92, 0.94, 0.97);
  vec3 col = h < 3.0 ? low : h < 800.0 ? mix(low, mid, h / 800.0) : h < 2200.0 ? mix(mid, high, (h - 800.0) / 1400.0) : mix(high, snow, clamp((h - 2200.0) / 800.0, 0.0, 1.0));
  if (h < 0.8) col = vec3(0.90, 0.85, 0.72);  // sand/shore
  // facet normal from the mesh is flat-shaded by GPU interpolators; add sun
  float sun = clamp(dot(normalize(vWorld), normalize(uSun)), 0.0, 1.0);
  col *= 0.55 + 0.6 * sun;
  col *= mix(0.25, 1.0, day);
  // distance fade to the horizon colour
  float fog = clamp(vDist / (90000.0 * uLOD), 0.0, 1.0);
  col = mix(col, vec3(0.7, 0.78, 0.86) * mix(0.3, 1.0, day), fog * 0.9);
  o = vec4(col, 1.0);
})";

static const char* VS_OBJ = R"(#version 300 es
precision highp float;
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aNrm;
layout(location = 2) in vec3 aCol;
uniform mat4 uVP; uniform mat4 uModel; uniform vec3 uEye;
out vec3 vN; out vec3 vC; out float vDist;
void main(){
  vec4 w = uModel * vec4(aPos, 1.0);
  vN = mat3(uModel) * aNrm;
  vC = aCol;
  vDist = length(w.xyz - uEye);
  gl_Position = uVP * w;
})";

static const char* FS_OBJ = R"(#version 300 es
precision mediump float;
in vec3 vN; in vec3 vC; in float vDist;
uniform vec3 uSun; uniform float uTod; uniform vec4 uCol;
out vec4 o;
void main(){
  float day = clamp(sin(uTod * 3.14159 / 12.0) + 0.2, 0.0, 1.0);
  float l = 0.5 + 0.5 * clamp(dot(normalize(vN), normalize(uSun)), 0.0, 1.0);
  o = vec4(uCol.rgb * vC * l * mix(0.3, 1.0, day), uCol.a);
})";

// ---------------------------------------------------------------- GL helpers
static GLuint prog(const char* vs, const char* fs) {
  auto compile = [](GLenum t, const char* src) {
    GLuint s = glCreateShader(t);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) { char log[512]; glGetShaderInfoLog(s, 512, nullptr, log); LOGE("shader: %s", log); }
    return s;
  };
  GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs);
  GLuint p = glCreateProgram();
  glAttachShader(p, v); glAttachShader(p, f);
  glLinkProgram(p);
  GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
  if (!ok) { char log[512]; glGetProgramInfoLog(p, 512, nullptr, log); LOGE("prog: %s", log); }
  glDeleteShader(v); glDeleteShader(f);
  return p;
}
static GLint loc(GLuint p, const char* n) { return glGetUniformLocation(p, n); }

// ---------------------------------------------------------------- matrices
static void midentity(float* m) { memset(m, 0, 64); m[0] = m[5] = m[10] = m[15] = 1; }
static void mmul(float* o, const float* a, const float* b) {
  float t[16];
  for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) {
    float s = 0;
    for (int k = 0; k < 4; k++) s += a[k * 4 + j] * b[i * 4 + k];
    t[i * 4 + j] = s;
  }
  memcpy(o, t, 64);
}
static void mpersp(float* m, float fov, float asp, float n, float f) {
  float t = 1.0f / tanf(fov * 0.5f);
  memset(m, 0, 64);
  m[0] = t / asp; m[5] = t; m[10] = (n + f) / (n - f); m[11] = -1; m[14] = 2 * n * f / (n - f);
}
static void mlook(float* m, const Vec3& eye, const Vec3& at, const Vec3& up) {
  // column-major for OpenGL: column i = basis vector i, last column = -R*eye
  Vec3 z = (eye - at).norm();
  Vec3 x = up.cross(z).norm();
  Vec3 y = z.cross(x);
  midentity(m);
  m[0] = (float)x.x; m[1] = (float)y.x; m[2] = (float)z.x; m[3] = 0.0f;
  m[4] = (float)x.y; m[5] = (float)y.y; m[6] = (float)z.y; m[7] = 0.0f;
  m[8] = (float)x.z; m[9] = (float)y.z; m[10] = (float)z.z; m[11] = 0.0f;
  m[12] = (float)-eye.dot(x); m[13] = (float)-eye.dot(y); m[14] = (float)-eye.dot(z); m[15] = 1.0f;
}

// ---------------------------------------------------------------- render state
struct Renderer {
  GLuint sky_p, ter_p, obj_p;
  GLuint sky_vao, ter_vao;
  GLuint ter_vbo;
  GLsizei ter_n;
  GLuint ac_vao, ac_vbo; GLsizei ac_n;
  GLuint rw_vao, rw_vbo; GLsizei rw_n; int rw_apt = -1;   // the runway pad
  GLuint cl_vao, cl_vbo; GLsizei cl_n;                     // the clouds
  double cl_lat = 0, cl_lon = 0;                          // where the clouds were laid out
  bool init = false;
  int frame = 0;
  std::vector<float> terrain_pos;   // reused CPU buffer
  bool terrain_valid = false;       // set once the VBO has data
} R;

// upload a pos/normal/colour mesh (36-byte stride) into a fresh VAO/VBO pair
static void upload_obj_mesh(std::vector<float>& v, GLuint& vao, GLuint& vbo, GLsizei& n) {
  if (vao) glDeleteVertexArrays(1, &vao);
  if (vbo) glDeleteBuffers(1, &vbo);
  glGenVertexArrays(1, &vao);
  glBindVertexArray(vao);
  glGenBuffers(1, &vbo);
  glBindBuffer(GL_ARRAY_BUFFER, vbo);
  glBufferData(GL_ARRAY_BUFFER, v.size() * 4, v.data(), GL_DYNAMIC_DRAW);
  glEnableVertexAttribArray(0); glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 36, (void*)0);
  glEnableVertexAttribArray(1); glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 36, (void*)12);
  glEnableVertexAttribArray(2); glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, 36, (void*)24);
  glBindVertexArray(0);
  n = (GLsizei)(v.size() / 9);
}

static void build_terrain_ring(int lod) {
  // rings of quads around the aircraft: (2R+1)^2 grid of (300..3000)m cells
  int N = 64 >> (lod > 1 ? 1 : 0);
  double cell = 2600.0 / (1 << lod);
  R.terrain_pos.clear();
  Plane& p = g.plane;
  Vec3 up = p.pos.norm();
  Vec3 east = east_at(p.lat, p.lon), north = north_at(p.lat, p.lon);
  for (int i = -N / 2; i < N / 2; i++) {
    for (int j = -N / 2; j < N / 2; j++) {
      double a = i * cell, b = j * cell, c = (i + 1) * cell, d = (j + 1) * cell;
      // four corners in ECEF, at terrain height
      auto corner = [&](double a, double b) -> Vec3 {
        double la = p.lat + b / 111000.0, lo = p.lon + a / (111000.0 * cos(p.lat * PI / 180.0));
        double h = terrain_height(la, lo);
        return lla_to_ecef(la, lo, h);
      };
      Vec3 v0 = corner(a, b), v1 = corner(c, b), v2 = corner(c, d), v3 = corner(a, d);
      float x0 = (float)v0.x, y0 = (float)v0.y, z0 = (float)v0.z;
      (void)x0; (void)y0; (void)z0;
      float h0 = (float)terrain_height(p.lat + b / 111000.0, p.lon + a / (111000.0 * cos(p.lat * PI / 180.0)));
      float h1 = (float)terrain_height(p.lat + b / 111000.0, p.lon + c / (111000.0 * cos(p.lat * PI / 180.0)));
      float h2 = (float)terrain_height(p.lat + d / 111000.0, p.lon + c / (111000.0 * cos(p.lat * PI / 180.0)));
      float h3 = (float)terrain_height(p.lat + d / 111000.0, p.lon + a / (111000.0 * cos(p.lat * PI / 180.0)));
      R.terrain_pos.insert(R.terrain_pos.end(), { (float)v0.x,(float)v0.y,(float)v0.z, h0,
        (float)v1.x,(float)v1.y,(float)v1.z, h1,
        (float)v2.x,(float)v2.y,(float)v2.z, h2,
        (float)v0.x,(float)v0.y,(float)v0.z, h0,
        (float)v2.x,(float)v2.y,(float)v2.z, h2,
        (float)v3.x,(float)v3.y,(float)v3.z, h3 });
    }
  }
}

// ---------------------------------------------------------------- runway pad
// The nearest airport's runway(s): grey strips with centrelines, drawn on
// the terrain. OurAirports' rows carried the length; the heading is not in
// the mobile database, so the strips run the compass directions — geometry
// on the field, which the quality presets never drop.
static void build_runway() {
  R.rw_n = 0;
  // the database is loaded by a worker thread: hold its lock while the
  // nearest airport and its row are read, or the read can race the loader's
  // push_back (a reallocated vector under the renderer's feet — the crash
  // seconds after launch, just when the airport load finished)
  std::lock_guard<std::mutex> lk(g.db_mutex);
  if (g.nearest_apt < 0 || g.nearest_apt >= (int)g.airports.size()) { R.rw_apt = -1; return; }
  if (R.rw_apt == g.nearest_apt) return;          // unchanged since the last build
  R.rw_apt = g.nearest_apt;
  const Airport& a = g.airports[g.nearest_apt];
  double gh = ground_height(a.lat, a.lon) + 0.3;
  double lenM = a.longest > 300.0 ? a.longest : 1800.0;
  Vec3 asph{0.22, 0.22, 0.24}, line{0.88, 0.88, 0.82};
  std::vector<float> v;
  Vec3 up = up_at(a.lat, a.lon);
  auto quad = [&](Vec3 p1, Vec3 p2, Vec3 p3, Vec3 p4, Vec3 col) {
    for (Vec3 w : { p1, p2, p3, p1, p3, p4 }) {
      v.insert(v.end(), { (float)w.x, (float)w.y, (float)w.z,
                          (float)up.x, (float)up.y, (float)up.z,
                          (float)col.x, (float)col.y, (float)col.z });
    }
  };
  // a strip between two lat/lon corners, with centreline dashes
  auto strip = [&](double la1, double lo1, double la2, double lo2, bool ns) {
    Vec3 p1 = lla_to_ecef(la1, lo1, gh), p2 = lla_to_ecef(la2, lo1, gh);
    Vec3 p3 = lla_to_ecef(la2, lo2, gh), p4 = lla_to_ecef(la1, lo2, gh);
    quad(p1, p2, p3, p4, asph);
    // centreline: dashes every 60 m, 30 m long, 1.5 m wide
    double cx = (la1 + la2) / 2, cz = (lo1 + lo2) / 2;
    for (double t = -lenM * 0.45; t < lenM * 0.45; t += 60.0) {
      double s = t / 111000.0, e = (t + 30.0) / 111000.0, w = 0.75 / 111000.0;
      if (ns) quad(lla_to_ecef(cx + s, cz - w, gh), lla_to_ecef(cx + e, cz - w, gh),
                  lla_to_ecef(cx + e, cz + w, gh), lla_to_ecef(cx + s, cz + w, gh), line);
      else    quad(lla_to_ecef(cx - w, cz + s, gh), lla_to_ecef(cx + w, cz + s, gh),
                  lla_to_ecef(cx + w, cz + e, gh), lla_to_ecef(cx - w, cz + e, gh), line);
    }
  };
  double halfLen = lenM / 2 / 111000.0, w45 = 22.5 / 111000.0;
  strip(a.lat - halfLen, a.lon - w45, a.lat + halfLen, a.lon + w45, true);   // N-S
  if (a.rwys >= 2) {   // the crosswind strip
    double hw = 22.5 / (111000.0 * cos(a.lat * PI / 180.0));
    strip(a.lat - hw, a.lon - halfLen * cos(a.lat * PI / 180.0),
          a.lat + hw, a.lon + halfLen * cos(a.lat * PI / 180.0), false);
  }
  upload_obj_mesh(v, R.rw_vao, R.rw_vbo, R.rw_n);
}

// ---------------------------------------------------------------- clouds
// Stationary billboard clouds on a 3.5 km hash grid around the aircraft,
// translucent, count and cover by the quality preset. Re-laid when the
// aircraft leaves the cell they were laid out around.
static void build_clouds() {
  int dens = g.qs.clouds;
  if (dens <= 0) {
    if (R.cl_vao) { glDeleteVertexArrays(1, &R.cl_vao); R.cl_vao = 0; R.cl_vbo = 0; }
    R.cl_n = 0; R.cl_lat = g.plane.lat; R.cl_lon = g.plane.lon;
    return;
  }
  double dLat = g.plane.lat - R.cl_lat, dLon = (g.plane.lon - R.cl_lon) * cos(g.plane.lat * PI / 180.0);
  if (R.cl_n > 0 && hypot(dLat, dLon) * 111000.0 < 2500.0) return;
  R.cl_lat = g.plane.lat; R.cl_lon = g.plane.lon;
  const double CELL = 3500.0;
  double mx = g.plane.lon * 111000.0 * cos(g.plane.lat * PI / 180.0);
  double my = g.plane.lat * 111000.0;
  int cells = dens == 1 ? 3 : 5;
  std::vector<float> v;
  for (int gy = -cells; gy <= cells; gy++) for (int gx = -cells; gx <= cells; gx++) {
    uint64_t cx = (uint64_t)floor(mx / CELL) + gx, cy = (uint64_t)floor(my / CELL) + gy;
    uint64_t h = cx * 1000003ull + cy * 47007ull;
    h ^= h >> 33; h *= 0xff51afd7ed558ccdull; h ^= h >> 33;
    if ((h % 1000) >= (dens == 1 ? 55u : 30u)) continue;   // cell holds no cloud
    double ox = mx + gx * CELL + (double)(h % 1000) / 1000.0 * CELL - CELL / 2;
    double oy = my + gy * CELL + (double)((h >> 10) % 1000) / 1000.0 * CELL - CELL / 2;
    double alt = 1700.0 + (double)((h >> 20) % 1500);
    double sx = 380.0 + (double)((h >> 30) % 550);
    double sy = 300.0 + (double)((h >> 40) % 350);
    double la = oy / 111000.0, lo = ox / (111000.0 * cos(g.plane.lat * PI / 180.0));
    Vec3 c = lla_to_ecef(la, lo, alt);
    Vec3 up = c.norm(), east = east_at(la, lo), north = north_at(la, lo);
    double br = 0.90 + (double)((h >> 50) % 100) / 1000.0;
    Vec3 col{br, br, br + 0.02};
    Vec3 e2 = east * (sx * 0.5), n2 = north * (sy * 0.5);
    for (Vec3 w : { c - e2 - n2, c + e2 - n2, c + e2 + n2, c - e2 + n2,
                    c - e2 - n2, c + e2 + n2, c + e2 + n2, c - e2 + n2 }) {
      v.insert(v.end(), { (float)w.x, (float)w.y, (float)w.z,
                          (float)up.x, (float)up.y, (float)up.z,
                          (float)col.x, (float)col.y, (float)col.z });
    }
  }
  upload_obj_mesh(v, R.cl_vao, R.cl_vbo, R.cl_n);
}

static void init_renderer() {
  R.sky_p = prog(VS_SKY, FS_SKY);
  R.ter_p = prog(VS_TERRAIN, FS_TERRAIN);
  R.obj_p = prog(VS_OBJ, FS_OBJ);
  // sky dome (fullscreen triangle)
  float sky[] = { -1, -1, 0,  3, -1, 0,  -1, 3, 0 };
  glGenVertexArrays(1, &R.sky_vao);
  glBindVertexArray(R.sky_vao);
  GLuint b; glGenBuffers(1, &b);
  glBindBuffer(GL_ARRAY_BUFFER, b);
  glBufferData(GL_ARRAY_BUFFER, sizeof(sky), sky, GL_STATIC_DRAW);
  glEnableVertexAttribArray(0);
  glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, 0);
  glBindVertexArray(0);
  // terrain VAO: aPos (vec3, stride 16, offset 0) + aH (float, offset 12)
  glGenVertexArrays(1, &R.ter_vao);
  glBindVertexArray(R.ter_vao);
  glGenBuffers(1, &R.ter_vbo);
  glBindBuffer(GL_ARRAY_BUFFER, R.ter_vbo);
  glEnableVertexAttribArray(0);
  glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 16, (void*)0);
  glEnableVertexAttribArray(1);
  glVertexAttribPointer(1, 1, GL_FLOAT, GL_FALSE, 16, (void*)12);
  glBindVertexArray(0);
  R.init = true;
  LOGI("renderer init ok");
}

// aircraft mesh: a real silhouette per type, built once — fuselage tube,
// swept tapered wings with dihedral, tailplane, fin(s), engine pods, prop
// discs, the H145's rotor, the B-2's flying wing, deltas for Concorde and
// the Blackbird — each part carrying its own colour, so every aircraft
// looks like itself instead of a shared box.
static void build_aircraft_mesh(int idx) {
  if (R.ac_vao) glDeleteVertexArrays(1, &R.ac_vao);   // a new type drops the old mesh
  R.ac_vao = 0; R.ac_n = 0;
  const AcSpec* s = &AIRCRAFT[idx];
  const char* id = s->id;

  std::vector<float> pos;
  Vec3 fus, wingC, engC, accC, propC{0.72, 0.75, 0.80};
  double L = 10, fr = 1, sweep = 0.4, dihedral = 0.06, finH = 0.10;
  int pods = 0, fins = 1;
  bool highWing = false, delta = false, rotor = false, fwing = false, prop = false;
  engC = {0.25, 0.26, 0.28};

  // shape and colours per type: the real length, fuselage radius and wing
  // geometry of the real aircraft (spans come from the spec itself)
  if      (!strcmp(id, "c172"))     { L=8.3;  fr=0.62; sweep=0.05; dihedral=0.03; prop=true;
    fus={0.92,0.94,0.96}; wingC={0.76,0.79,0.83}; accC={0.78,0.16,0.14}; }
  else if (!strcmp(id, "dr400"))   { L=8.7;  fr=0.62; sweep=0.04; dihedral=0.03; highWing=true; prop=true;
    fus={0.93,0.95,0.96}; wingC={0.80,0.82,0.85}; accC={0.80,0.18,0.15}; }
  else if (!strcmp(id, "pa28"))    { L=8.4;  fr=0.62; sweep=0.03; dihedral=0.05; prop=true;
    fus={0.92,0.94,0.96}; wingC={0.72,0.75,0.79}; accC={0.75,0.18,0.16}; }
  else if (!strcmp(id, "bonanza")) { L=10.6; fr=0.72; sweep=0.06; dihedral=0.06; prop=true;
    fus={0.93,0.95,0.97}; wingC={0.70,0.73,0.77}; accC={0.45,0.10,0.12}; }
  else if (!strcmp(id, "b747"))    { L=70.6; fr=3.20; sweep=0.66; dihedral=0.09; pods=4;
    fus={0.94,0.96,0.98}; wingC={0.72,0.75,0.78}; accC={0.20,0.35,0.75}; }
  else if (!strcmp(id, "c130"))    { L=29.8; fr=1.85; sweep=0.05; dihedral=0.05; highWing=true; pods=4; prop=true;
    fus={0.45,0.47,0.38}; wingC={0.38,0.40,0.33}; accC={0.28,0.30,0.24}; engC={0.30,0.32,0.26}; }
  else if (!strcmp(id, "fa18"))    { L=17.1; fr=1.05; sweep=0.55; dihedral=0.0; pods=2; fins=2; finH=0.12;
    fus={0.62,0.65,0.70}; wingC={0.55,0.58,0.62}; accC={0.30,0.32,0.36}; }
  else if (!strcmp(id, "f4"))      { L=19.8; fr=0.95; sweep=0.60; dihedral=0.0; pods=2; fins=1; finH=0.14;
    fus={0.58,0.61,0.66}; wingC={0.52,0.55,0.60}; accC={0.30,0.32,0.36}; }
  else if (!strcmp(id, "f22"))    { L=19.0; fr=1.15; sweep=0.50; dihedral=0.0; pods=2; fins=2; finH=0.14;
    fus={0.55,0.58,0.63}; wingC={0.50,0.53,0.58}; accC={0.28,0.30,0.34}; }
  else if (!strcmp(id, "b2"))      { L=21.0; fr=1.2; sweep=0.58; dihedral=-0.02; fins=0; fwing=true;
    fus={0.30,0.31,0.33}; wingC={0.28,0.29,0.31}; accC={0.18,0.19,0.20}; }
  else if (!strcmp(id, "starship")){ L=50.0; fr=2.25; sweep=0.10; dihedral=0.0; fins=2; finH=0.16;
    fus={0.72,0.74,0.78}; wingC={0.72,0.74,0.78}; accC={0.20,0.21,0.23}; }
  else if (!strcmp(id, "concorde")){ L=61.7; fr=1.40; sweep=1.05; dihedral=0.0; delta=true; fins=1; finH=0.10;
    fus={0.93,0.95,0.97}; wingC={0.88,0.90,0.93}; accC={0.20,0.30,0.75}; }
  else if (!strcmp(id, "sr71"))    { L=32.7; fr=0.80; sweep=0.90; dihedral=0.0; delta=true; pods=2; fins=2; finH=0.10;
    fus={0.06,0.06,0.07}; wingC={0.05,0.05,0.06}; accC={0.04,0.04,0.05}; engC={0.04,0.04,0.05}; propC={0.10,0.10,0.11}; }
  else if (!strcmp(id, "x15"))     { L=15.4; fr=1.05; sweep=0.35; dihedral=0.0; fins=1; finH=0.22;
    fus={0.20,0.17,0.24}; wingC={0.18,0.16,0.22}; accC={0.10,0.09,0.13}; }
  else if (!strcmp(id, "g650"))    { L=30.4; fr=1.20; sweep=0.55; dihedral=0.07; pods=2;
    fus={0.93,0.95,0.97}; wingC={0.72,0.75,0.78}; accC={0.10,0.20,0.55}; }
  else if (!strcmp(id, "a350"))    { L=66.8; fr=3.00; sweep=0.62; dihedral=0.09; pods=2;
    fus={0.94,0.96,0.98}; wingC={0.72,0.75,0.78}; accC={0.13,0.30,0.70}; engC={0.15,0.16,0.18}; }
  else if (!strcmp(id, "a320"))    { L=37.6; fr=2.00; sweep=0.55; dihedral=0.08; pods=2;
    fus={0.94,0.96,0.98}; wingC={0.72,0.75,0.78}; accC={0.16,0.33,0.70}; }
  else if (!strcmp(id, "a380"))    { L=72.7; fr=3.55; sweep=0.60; dihedral=0.09; pods=4;
    fus={0.94,0.96,0.98}; wingC={0.72,0.75,0.78}; accC={0.20,0.45,0.85}; }
  else /* h145 */                  { L=13.5; fr=1.05; rotor=true;
    fus={0.95,0.78,0.15}; wingC={0.95,0.78,0.15}; accC={0.15,0.15,0.17}; engC={0.20,0.20,0.22}; }

  double half = s->span * 0.5;
  double zN = -L * 0.5, zT = L * 0.42;

  // a quad into the mesh, colours included
  auto quad = [&](Vec3 a, Vec3 b, Vec3 c, Vec3 d, Vec3 col) {
    Vec3 n = (b - a).cross(c - a).norm();
    for (Vec3 v : { a, b, c, a, c, d }) {
      pos.push_back((float)v.x); pos.push_back((float)v.y); pos.push_back((float)v.z);
      pos.push_back((float)n.x); pos.push_back((float)n.y); pos.push_back((float)n.z);
      pos.push_back((float)col.x); pos.push_back((float)col.y); pos.push_back((float)col.z);
    }
  };
  // a tapered tube along z (fuselages, booms, pods): rings of 10 points,
  // scaled in x/y, with end caps
  auto tube = [&](double z0, double z1, double r0, double r1, Vec3 col,
                  int rings, double yC = 0.0, double sx = 1.15, double sy = 0.95) {
    auto ring = [&](double z, double r) {
      std::vector<Vec3> pts;
      for (int k = 0; k < 10; k++) {
        double a = k * 6.2831853 / 10;
        pts.push_back(Vec3{cos(a) * r * sx, yC + sin(a) * r * sy, z});
      }
      return pts;
    };
    std::vector<Vec3> first = ring(z0, r0), prev = first;
    for (int i = 1; i <= rings; i++) {
      double t = (double)i / rings;
      std::vector<Vec3> cur = ring(lerp(z0, z1, t), lerp(r0, r1, t));
      for (int k = 0; k < 10; k++) {
        int k2 = (k + 1) % 10;
        quad(prev[k], cur[k], cur[k2], prev[k2], col);
      }
      prev = cur;
    }
    Vec3 cA{0, yC, z0}, cB{0, yC, z1};
    for (int k = 0; k < 10; k++) {
      int k2 = (k + 1) % 10;
      quad(cA, first[k], first[k2], cA, col);
      quad(cB, prev[k2], prev[k], cB, col);
    }
  };
  // a wing slab between two stations: leading edge (x, y, z) with chord c
  // at each, thickness th — swept, tapered and with dihedral baked into the
  // station positions the caller passes
  auto slab = [&](double x0, double y0, double z0, double c0,
                  double x1, double y1, double z1, double c1, double th, Vec3 col) {
    Vec3 a0{x0, y0 + th, z0}, a1{x1, y1 + th, z1};              // LE top
    Vec3 b0{x0, y0 + th, z0 + c0}, b1{x1, y1 + th, z1 + c1};    // TE top
    Vec3 e0{x0, y0 - th, z0}, e1{x1, y1 - th, z1};              // LE bottom
    Vec3 f0{x0, y0 - th, z0 + c0}, f1{x1, y1 - th, z1 + c1};    // TE bottom
    quad(a0, a1, b1, b0, col);    // top skin
    quad(f0, f1, e1, e0, col);    // bottom skin
    quad(a0, e0, e1, a1, col);    // leading edge
    quad(a1, b1, f1, e1, col);    // tip cap
    quad(b0, b1, f1, f0, col);    // trailing edge
  };
  // a vertical fin rising h from (x, y0, z0), swept and canted outward
  auto fin = [&](double x, double y0, double z0, double c0, double h, double cant, Vec3 col) {
    double z1 = z0 + tan(0.35) * h;
    double xt = x + sin(cant) * h;
    double th = max(0.05, h * 0.04);
    for (double dx : { -th, th })
      quad(Vec3{x + dx, y0, z0}, Vec3{x + dx, y0, z0 + c0},
           Vec3{xt + dx, y0 + h, z1 + c0 * 0.6}, Vec3{xt + dx, y0 + h, z1}, col);
    quad(Vec3{x - th, y0, z0}, Vec3{xt - th, y0 + h, z1},
         Vec3{xt + th, y0 + h, z1}, Vec3{x + th, y0, z0}, col);
  };
  // an octagon disc perpendicular to n (props, the rotor)
  auto disc = [&](Vec3 c, Vec3 n, double r, Vec3 col) {
    Vec3 t = fabs(n.y) < 0.9 ? Vec3{0, 1, 0} : Vec3{1, 0, 0};
    Vec3 a = n.cross(t).norm(), b = n.cross(a);
    for (int k = 0; k < 8; k++) {
      double a0 = k * 6.2831853 / 8, a1 = (k + 1) * 6.2831853 / 8;
      Vec3 p0 = c + a * (cos(a0) * r) + b * (sin(a0) * r);
      Vec3 p1 = c + a * (cos(a1) * r) + b * (sin(a1) * r);
      quad(c, p0, p1, c, col);
    }
  };

  // ---- assembly
  double rootX = max(fr * 0.85, 0.3);
  if (fwing) rootX = 0.2;
  if (rotor) {
    // H145: cabin, tail boom, stabiliser, fin, mast and the rotor disc
    tube(-L * 0.5, L * 0.16, 0.82, 1.0, fus, 4, 0.1, 1.25, 0.9);
    tube(L * 0.16, L * 0.48, 0.17, 0.13, accC, 3, 0.32, 1.0, 1.0);
    slab(-1.3, 0.32, L * 0.34, 0.9, 1.3, 0.32, L * 0.42, 0.6, 0.05, accC);
    fin(0.0, 0.4, L * 0.40, 0.7, 1.1, 0.0, accC);
    tube(0.0, 0.55, 0.12, 0.10, engC, 1, 1.15, 1.0, 1.0);
    disc(Vec3{0, 1.8, 0.1}, Vec3{0, 1, 0}, 5.3, propC);
  } else {
    bool deltaW = delta || fwing;
    double zLEbase = fwing ? -L * 0.38 : delta ? -L * 0.12 : -L * 0.10;
    // fuselage: nose taper, constant mid, tail taper
    if (!fwing) {
      tube(zN, zN + L * 0.16, fr * 0.28, fr, fus, 3, 0.0, 1.18, 0.95);
      tube(zN + L * 0.16, zT - L * 0.25, fr, fr, fus, 2, 0.0, 1.18, 0.95);
      tube(zT - L * 0.25, zT, fr, fr * 0.42, fus, 3, 0.0, 1.18, 0.95);
    }
    // wings: two stations a side, tapered, swept, with dihedral
    bool wings = strcmp(id, "starship") != 0;
    if (wings) {
      double rootC = fwing ? L * 0.62 : delta ? L * 0.50 : L * 0.22;
      double tipC = fwing ? 2.4 : delta ? rootC * 0.06 : rootC * 0.3;
      double wy = highWing ? fr * 0.8 : fr * 0.05;
      double mid = half * 0.55;
      for (int sgn : { -1, 1 }) {
        double x0 = sgn * rootX, x1 = sgn * mid, x2 = sgn * half;
        double zLE1 = zLEbase + tan(sweep) * (mid - rootX);
        double zLE2 = zLEbase + tan(sweep) * (half - rootX);
        double y1 = wy + tan(dihedral) * (mid - rootX);
        double y2 = wy + tan(dihedral) * (half - rootX);
        slab(x0, wy, zLEbase, rootC, x1, y1, zLE1, rootC * 0.55, 0.09 * rootC + 0.06, wingC);
        slab(x1, y1, zLE1, rootC * 0.55, x2, y2, zLE2, tipC, 0.05 * rootC + 0.04, wingC);
      }
    }
    // tailplane (the deltas and the rocket are their own tails)
    if (!deltaW && wings) {
      double tpC = L * 0.07, tpZ = zT - L * 0.07, ty = fr * 0.9;
      for (int sgn : { -1, 1 })
        slab(sgn * rootX, ty, tpZ, tpC, sgn * half * 0.35, ty, tpZ + L * 0.04, tpC * 0.6, 0.15, wingC);
    }
    // fin(s)
    for (int k = 0; k < fins; k++) {
      double fx = fins == 2 ? (strcmp(id, "sr71") == 0 ? half * 0.85 : half * 0.38) * (k ? 1 : -1) : 0.0;
      fin(fx, fr * 0.75, zT - L * 0.15, L * 0.10, L * finH, fins == 2 ? 0.42 : 0.0, accC);
    }
    // engine pods under the wings
    if (pods > 0) {
      double pr = max(0.30, fr * 0.33), pl = pr * 4.2;
      for (int k = 0; k < pods; k++) {
        double f = (pods == 4) ? ((k % 2 == 0) ? 0.42 : 0.68)
                               : (strcmp(id, "sr71") == 0 ? 0.72 : 0.45);
        double sgn = (pods == 2) ? (k == 0 ? -1.0 : 1.0) : (k < 2 ? -1.0 : 1.0);
        double x = sgn * half * f;
        double wyS = (highWing ? fr * 0.8 : fr * 0.05) + tan(dihedral) * (half * f - rootX);
        double zS = zLEbase + tan(sweep) * (half * f - rootX) + pr * 1.6;
        tube(zS - pl * 0.45, zS + pl * 0.55, pr, pr * 0.55, engC, 3, wyS - pr * 1.2, 1.0, 1.0);
        if (!strcmp(id, "c130"))   // the turboprops turn on the pods
          disc(Vec3{x, wyS - pr * 1.2, zS - pl * 0.5 - 0.1}, Vec3{0, 0, -1}, pr * 1.35, propC);
      }
    }
    // prop disc at the nose (the piston types)
    if (prop) disc(Vec3{0, 0, zN - 0.15}, Vec3{0, 0, -1}, max(0.80, s->engine.prop_d * 0.42), propC);
    // the B-2's centre hump and the Starship's nose collar
    if (fwing) tube(-L * 0.18, L * 0.26, 0.8, 0.9, fus, 3, 0.55, 1.2, 0.9);
    if (!strcmp(id, "starship"))
      tube(zN + L * 0.38, zN + L * 0.5, fr * 1.03, fr * 1.03, accC, 2, 0.0, 1.0, 1.0);
  }
  upload_obj_mesh(pos, R.ac_vao, R.ac_vbo, R.ac_n);
}


// ---------------------------------------------------------------- frame
static double last_t = 0;
static void render_frame(double dt) {
  if (!R.init) init_renderer();
  const QualitySet& qs = g.qs;
  // physics substeps — every call. When the quality preset caps the frame
  // rate, a skipped draw must not skip simulated time as well: the flight
  // advances with each call's own dt, and only the drawing below is gated.
  if (!g.paused) {
    int n = g.plane.spec->mass > 100000 ? 4 : 2;
    for (int i = 0; i < n; i++) physics(g.plane, dt / n);
  }
  // fps cap by quality (Potato/VeryLow: 30, Low/Medium: 60, High/Ultra: none)
  if (qs.fps_cap > 0) {
    static double carry = 0;
    carry += dt;
    double want = 1.0 / qs.fps_cap;
    if (carry < want) return;   // too early to draw: skip only the draw
    carry = max(carry - want, 0.0);
  }
  {
    std::lock_guard<std::mutex> lk(g.db_mutex);
    find_nearest();
  }
  update_traffic(dt);
  if ((g.frames & 15) == 0) {
    build_terrain_ring(qs.terrain_lod);
    if (!R.terrain_pos.empty()) {
      glBindBuffer(GL_ARRAY_BUFFER, R.ter_vbo);
      glBufferData(GL_ARRAY_BUFFER, R.terrain_pos.size() * 4, R.terrain_pos.data(), GL_DYNAMIC_DRAW);
      R.ter_n = R.terrain_pos.size() / 4;
      R.terrain_valid = true;
    }
  }

  glViewport(0, 0, g.vw, g.vh);
  glClearColor(0.5f, 0.7f, 0.9f, 1);
  glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
  glEnable(GL_DEPTH_TEST);

  Plane& p = g.plane;
  // sun direction by time of day
  double sunA = (g.tod / 24.0) * 6.28318530717959 - PI * 0.5;
  Vec3 up = p.pos.norm();
  Vec3 east = east_at(p.lat, p.lon), north = north_at(p.lat, p.lon);
  Vec3 sun = (north * cos(sunA) + up * sin(sunA) + east * 0.18).norm();

  // camera
  Vec3 eye;
  if (g.cam_mode == 1) {          // cockpit
    eye = p.pos + p.up * 1.2 + p.front * (p.spec->span * 0.06);
  } else {                        // chase / orbit / tower
    Vec3 back = p.front * -1;
    Vec3 camdir = back + p.up * (-0.25 + g.cam_pitch);
    // the drag control orbits the camera about the aircraft's up axis
    if (g.cam_yaw != 0.0) {
      double cy = cos(g.cam_yaw), sy = sin(g.cam_yaw);
      Vec3 side = up.cross(camdir);
      camdir = (camdir * cy + side * sy);
      camdir = camdir.norm();
    } else {
      camdir = camdir.norm();
    }
    eye = p.pos + camdir * (p.spec->cam_dist * (g.cam_mode == 0 ? 1.0 : 2.0)) + p.up * 2;
  }
  Vec3 at = p.pos + p.front * 4;
  float vp[16], proj[16], view[16];
  mpersp(proj, 60 * PI / 180, (double)g.vw / max(g.vh, 1), 1.0f, 200000.0f);
  mlook(view, eye, at, p.up);
  mmul(vp, proj, view);

  // sky
  glUseProgram(R.sky_p);
  glDisable(GL_DEPTH_TEST);
  glBindVertexArray(R.sky_vao);
  glUniform3f(loc(R.sky_p, "uSun"), (float)sun.x, (float)sun.y, (float)sun.z);
  glUniform1f(loc(R.sky_p, "uTod"), (float)g.tod);
  glUniform1f(loc(R.sky_p, "uHaze"), 0.2f);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  glEnable(GL_DEPTH_TEST);

  // terrain
  glUseProgram(R.ter_p);
  glUniformMatrix4fv(loc(R.ter_p, "uVP"), 1, GL_FALSE, vp);
  glUniform3f(loc(R.ter_p, "uEye"), (float)eye.x, (float)eye.y, (float)eye.z);
  glUniform3f(loc(R.ter_p, "uSun"), (float)sun.x, (float)sun.y, (float)sun.z);
  glUniform1f(loc(R.ter_p, "uTod"), (float)g.tod);
  glUniform1f(loc(R.ter_p, "uLOD"), (float)qs.terrain_lod);
  if (R.terrain_valid) {
    glBindVertexArray(R.ter_vao);
    glDrawArrays(GL_TRIANGLES, 0, R.ter_n);
    glBindVertexArray(0);
  }

  // the runway pad at the nearest airport
  build_runway();
  if (R.rw_n > 0) {
    float idm[16]; midentity(idm);
    glUseProgram(R.obj_p);
    glUniformMatrix4fv(loc(R.obj_p, "uVP"), 1, GL_FALSE, vp);
    glUniformMatrix4fv(loc(R.obj_p, "uModel"), 1, GL_FALSE, idm);
    glUniform3f(loc(R.obj_p, "uEye"), (float)eye.x, (float)eye.y, (float)eye.z);
    glUniform3f(loc(R.obj_p, "uSun"), (float)sun.x, (float)sun.y, (float)sun.z);
    glUniform1f(loc(R.obj_p, "uTod"), (float)g.tod);
    glUniform4f(loc(R.obj_p, "uCol"), 1, 1, 1, 1);
    glBindVertexArray(R.rw_vao);
    glDrawArrays(GL_TRIANGLES, 0, R.rw_n);
    glBindVertexArray(0);
  }

  // aircraft
  float model[16];
  {
    Vec3 x = p.front.cross(p.up).norm(), y = p.up, z = p.front * -1;
    float mm[16] = { (float)x.x, (float)y.x, (float)z.x, 0,
                     (float)x.y, (float)y.y, (float)z.y, 0,
                     (float)x.z, (float)y.z, (float)z.z, 0,
                     (float)p.pos.x, (float)p.pos.y, (float)p.pos.z, 1 };
    // (columns: x/y/z basis + translation, matches mlook's column-major)
    memcpy(model, mm, 64);
  }
  glUseProgram(R.obj_p);
  glUniform3f(loc(R.obj_p, "uEye"), (float)eye.x, (float)eye.y, (float)eye.z);
  glUniformMatrix4fv(loc(R.obj_p, "uVP"), 1, GL_FALSE, vp);
  glUniformMatrix4fv(loc(R.obj_p, "uModel"), 1, GL_FALSE, model);
  glUniform3f(loc(R.obj_p, "uSun"), (float)sun.x, (float)sun.y, (float)sun.z);
  glUniform1f(loc(R.obj_p, "uTod"), (float)g.tod);
  float white[4] = { 0.92f, 0.94f, 0.96f, 1.0f };
  glUniform4fv(loc(R.obj_p, "uCol"), 1, white);
  if (g.cam_mode != 1) {
    glBindVertexArray(R.ac_vao);
    glDrawArrays(GL_TRIANGLES, 0, R.ac_n);
    glBindVertexArray(0);
  }

  // clouds: translucent billboards, depth-tested but never written
  build_clouds();
  if (R.cl_n > 0) {
    float idm[16]; midentity(idm);
    glUseProgram(R.obj_p);
    glUniformMatrix4fv(loc(R.obj_p, "uVP"), 1, GL_FALSE, vp);
    glUniformMatrix4fv(loc(R.obj_p, "uModel"), 1, GL_FALSE, idm);
    glUniform3f(loc(R.obj_p, "uEye"), (float)eye.x, (float)eye.y, (float)eye.z);
    glUniform3f(loc(R.obj_p, "uSun"), (float)sun.x, (float)sun.y, (float)sun.z);
    glUniform1f(loc(R.obj_p, "uTod"), (float)g.tod);
    glUniform4f(loc(R.obj_p, "uCol"), 1, 1, 1, g.qs.clouds == 1 ? 0.42f : 0.58f);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glDepthMask(GL_FALSE);
    glBindVertexArray(R.cl_vao);
    glDrawArrays(GL_TRIANGLES, 0, R.cl_n);
    glBindVertexArray(0);
    glDepthMask(GL_TRUE);
    glDisable(GL_BLEND);
  }

  // the AI traffic: the same airliner mesh at each traffic position, scaled
  // small with distance — the multiplayer stand-in the quality preset asks
  for (const Traffic& t : g.traffic) {
    Vec3 tp = lla_to_ecef(t.lat, t.lon, t.alt);
    double d = (tp - eye).len();
    if (d > 90000.0) continue;
    double hdg = t.hdg * PI / 180.0;
    Vec3 tup = tp.norm();
    Vec3 te = east_at(t.lat, t.lon), tn = north_at(t.lat, t.lon);
    Vec3 tf = (tn * cos(hdg) + te * sin(hdg)).norm();
    Vec3 tr = tup.cross(tf);
    double sc = 30.0;   // a 747-sized silhouette, however far away it is
    float m[16] = { (float)(tr.x * sc), (float)(tup.x * sc), (float)(-tf.x * sc), 0,
                    (float)(tr.y * sc), (float)(tup.y * sc), (float)(-tf.y * sc), 0,
                    (float)(tr.z * sc), (float)(tup.z * sc), (float)(-tf.z * sc), 0,
                    (float)tp.x, (float)tp.y, (float)tp.z, 1 };
    glUseProgram(R.obj_p);
    glUniformMatrix4fv(loc(R.obj_p, "uVP"), 1, GL_FALSE, vp);
    glUniformMatrix4fv(loc(R.obj_p, "uModel"), 1, GL_FALSE, m);
    glUniform3f(loc(R.obj_p, "uEye"), (float)eye.x, (float)eye.y, (float)eye.z);
    glUniform3f(loc(R.obj_p, "uSun"), (float)sun.x, (float)sun.y, (float)sun.z);
    glUniform1f(loc(R.obj_p, "uTod"), (float)g.tod);
    glUniform4f(loc(R.obj_p, "uCol"), 1, 1, 1, 1);
    glBindVertexArray(R.ac_vao);
    glDrawArrays(GL_TRIANGLES, 0, R.ac_n);
    glBindVertexArray(0);
  }
  g.frames++;
}

// ---------------------------------------------------------------- JNI bridge
extern "C" {

JNIEXPORT jboolean JNICALL Java_com_fableflight_mobile_GlBridge_nativeInit(JNIEnv*, jobject, jint acIndex) {
  if (acIndex < 0 || acIndex >= N_AIRCRAFT) acIndex = 0;   // a stale pref can never crash the engine
  // reset the flight state in place (Game holds a mutex: not copyable)
  g.plane = Plane();
  g.nearest_apt = -1; g.apt_dist = 0; g.apt_bearing = 0;
  g.tod = 12.5; g.cam_mode = 0; g.cam_yaw = 0; g.cam_pitch = 0.25;
  g.paused = 0; g.hud_on = 1; g.t = 0; g.frames = 0;
  g.msg[0] = 0; g.msg_t = 0; g.vw = 0; g.vh = 0; g.wx = Metar{};
  g.airports.clear(); g.navaids.clear(); g.traffic.clear();
  g.plane.spec_index = acIndex;
  g.plane.spec = &AIRCRAFT[acIndex];
  g.plane.fuel = g.plane.spec->fuel_kg;
  g.plane.gear_down = 1; g.plane.gear_pos = 1;
  build_aircraft_mesh(acIndex);
  LOGI("init aircraft %s (%d)", AIRCRAFT[acIndex].name, acIndex);
  return JNI_TRUE;
}

JNIEXPORT void JNICALL Java_com_fableflight_mobile_GlBridge_nativeResize(JNIEnv*, jobject, jint w, jint h) {
  g.vw = w; g.vh = h;
}

JNIEXPORT void JNICALL Java_com_fableflight_mobile_GlBridge_nativeRender(JNIEnv* env, jobject, jdouble dt) {
  render_frame(dt);
}

JNIEXPORT void JNICALL Java_com_fableflight_mobile_GlBridge_nativeSetControls(JNIEnv*, jobject,
    jdouble pitch, jdouble roll, jdouble yaw, jdouble throttle) {
  g.plane.pitch_in = pitch; g.plane.roll_in = roll;
  g.plane.yaw_in = yaw; g.plane.throttle = throttle;
}

JNIEXPORT void JNICALL Java_com_fableflight_mobile_GlBridge_nativeAction(JNIEnv*, jobject, jint action) {
  Plane& p = g.plane;
  switch (action) {
    case 0:  // toggle gear
      p.gear_down = !p.gear_down; snprintf(g.msg, sizeof g.msg, p.gear_down ? "Gear down" : "Gear up"); g.msg_t = 2; break;
    case 1:  // flaps notch down
      p.flap_notch = min(p.flap_notch + 1, p.spec->n_flaps - 1);
      snprintf(g.msg, sizeof g.msg, "Flaps %s", p.spec->n_flaps > 0 ? std::to_string((int)p.spec->flaps[p.flap_notch]).c_str() : "?"); g.msg_t = 2; break;
    case 2:  // flaps up
      p.flap_notch = max(p.flap_notch - 1, 0);
      snprintf(g.msg, sizeof g.msg, "Flaps %s", std::to_string((int)p.spec->flaps[p.flap_notch]).c_str()); g.msg_t = 2; break;
    case 3: p.brakes = !p.brakes; snprintf(g.msg, sizeof g.msg, p.brakes ? "Brakes on" : "Brakes off"); g.msg_t = 2; break;
    case 4: p.parking = !p.parking; snprintf(g.msg, sizeof g.msg, p.parking ? "Parking brake set" : "Parking brake off"); g.msg_t = 2; break;
    case 5: p.spoilers = !p.spoilers; snprintf(g.msg, sizeof g.msg, p.spoilers ? "Speedbrake out" : "Speedbrake in"); g.msg_t = 2; break;
    case 6: p.reverser = !p.reverser; snprintf(g.msg, sizeof g.msg, p.reverser ? "Reversers deployed" : "Reversers stowed"); g.msg_t = 2; break;
    case 7:  // engine start/stop
      if (!p.engine_on) { p.engine_on = 1; p.n1 = 0.0; snprintf(g.msg, sizeof g.msg, "Engine start"); }
      else { p.engine_on = 0; snprintf(g.msg, sizeof g.msg, "Engine shutdown"); }
      g.msg_t = 2; break;
    case 8: p.boost = !p.boost; snprintf(g.msg, sizeof g.msg, p.boost ? "Afterburner" : "Afterburner off"); g.msg_t = 2; break;
    case 9: g.cam_mode = (g.cam_mode + 1) % 4; snprintf(g.msg, sizeof g.msg, "Camera %d", g.cam_mode); g.msg_t = 2; break;
    case 10: g.paused = !g.paused; snprintf(g.msg, sizeof g.msg, g.paused ? "Paused" : "Resumed"); g.msg_t = 2; break;
  }
}

JNIEXPORT void JNICALL Java_com_fableflight_mobile_GlBridge_nativeSetQuality(JNIEnv*, jobject, jint q) {
  g.quality = (Quality)q; g.qs = QSET[q];
}

JNIEXPORT void JNICALL Java_com_fableflight_mobile_GlBridge_nativeSpawnAt(JNIEnv*, jobject,
    jdouble lat, jdouble lon, jdouble hdgDeg, jdouble altM) {
  Plane& p = g.plane;
  p.lat = lat; p.lon = lon;
  double th = ground_height(lat, lon);
  p.pos = lla_to_ecef(lat, lon, th + altM + 1.8);
  double hdg = hdgDeg * PI / 180;
  Vec3 up = p.pos.norm();
  Vec3 east = east_at(lat, lon), north = north_at(lat, lon);
  p.front = (north * cos(hdg) + east * sin(hdg)).norm();
  p.up = up;
  p.vel = p.front * 0;
  p.p = p.q = p.r = 0;
  p.flap_notch = 0; p.flaps = 0;
  p.fuel = p.spec->fuel_kg;
  p.damage = 0;
  snprintf(g.msg, sizeof g.msg, "Spawned at %.2f, %.2f", lat, lon);
  g.msg_t = 2;
}

JNIEXPORT jdoubleArray JNICALL Java_com_fableflight_mobile_GlBridge_nativeState(JNIEnv* env, jobject) {
  Plane& p = g.plane;
  double out[28] = { p.ias, p.tas, p.alt, p.alt_agl, p.vs, p.heading, p.alpha, p.beta,
    p.g_load, p.mach, p.fuel, p.fuel / max(p.spec->fuel_kg, 1.0), p.stall_warn,
    (double)p.gear_pos, (double)p.flaps, (double)p.on_ground, (double)p.damage, (double)p.n1, (double)p.engine_on, (double)p.throttle,
    p.lat, p.lon, g.nearest_apt >= 0 ? g.apt_dist : 0.0, g.apt_bearing, (double)g.paused, (double)g.hud_on, (double)(g.frames % 1000),
    (double)p.spec->engine.kind };
  jdoubleArray a = env->NewDoubleArray(28);
  env->SetDoubleArrayRegion(a, 0, 28, out);
  return a;
}

JNIEXPORT jstring JNICALL Java_com_fableflight_mobile_GlBridge_nativeAptInfo(JNIEnv* env, jobject) {
  if (g.nearest_apt < 0 || g.nearest_apt >= (int)g.airports.size()) return env->NewStringUTF("");
  const Airport& a = g.airports[g.nearest_apt];
  char buf[256];
  snprintf(buf, sizeof buf, "%s %s|%.1f km|%d rwys|%dm",
           a.ident.c_str(), a.name.c_str(), g.apt_dist / 1000, a.rwys, (int)a.longest);
  return env->NewStringUTF(buf);
}

JNIEXPORT jstring JNICALL Java_com_fableflight_mobile_GlBridge_nativeMessage(JNIEnv* env, jobject) {
  return env->NewStringUTF(g.msg);
}

JNIEXPORT void JNICALL Java_com_fableflight_mobile_GlBridge_nativeSetWeather(JNIEnv*, jobject,
    jdouble windDir, jdouble windKt, jdouble gustKt, jdouble visM, jdouble tempC, jdouble dewC, jdouble qnh) {
  g.wx.ok = 1; g.wx.wind_dir = windDir; g.wx.wind_kt = windKt; g.wx.gust_kt = gustKt;
  g.wx.vis_m = visM; g.wx.temp_c = tempC; g.wx.dew_c = dewC; g.wx.qnh = qnh;
}

JNIEXPORT void JNICALL Java_com_fableflight_mobile_GlBridge_nativeSetTod(JNIEnv*, jobject, jdouble tod) {
  g.tod = tod;
}

JNIEXPORT void JNICALL Java_com_fableflight_mobile_GlBridge_nativeSetCam(JNIEnv*, jobject, jdouble yaw, jdouble pitch) {
  g.cam_yaw = yaw; g.cam_pitch = clampd(pitch, -1.4, 0.9);
}

JNIEXPORT void JNICALL Java_com_fableflight_mobile_GlBridge_nativeAddAirports(JNIEnv* env, jobject,
    jobjectArray idents, jobjectArray names, jdoubleArray lats, jdoubleArray lons, jintArray kinds, jintArray nrwys, jdoubleArray longest) {
  jsize n = env->GetArrayLength(idents);
  jdouble* la = env->GetDoubleArrayElements(lats, nullptr);
  jdouble* lo = env->GetDoubleArrayElements(lons, nullptr);
  jint* kd = env->GetIntArrayElements(kinds, nullptr);
  jint* nr = env->GetIntArrayElements(nrwys, nullptr);
  jdouble* lg = env->GetDoubleArrayElements(longest, nullptr);
  std::lock_guard<std::mutex> lk(g.db_mutex);
  g.airports.reserve(n);
  for (int i = 0; i < n; i++) {
    Airport a;
    // The database is 63k rows: take the strings, free the local refs as we
    // go (126k live refs would overflow ART's 51200-entry local reference
    // table — "local reference table overflow" — and kill the call).
    jstring jid = (jstring)env->GetObjectArrayElement(idents, i);
    jstring jnm = (jstring)env->GetObjectArrayElement(names, i);
    if (jid) {
      const char* c = env->GetStringUTFChars(jid, nullptr);
      if (c) { a.ident = c; env->ReleaseStringUTFChars(jid, c); }
    }
    if (jnm) {
      const char* c = env->GetStringUTFChars(jnm, nullptr);
      if (c) { a.name = c; env->ReleaseStringUTFChars(jnm, c); }
    }
    a.lat = la[i]; a.lon = lo[i]; a.kind = kd[i]; a.rwys = nr[i]; a.longest = lg[i];
    g.airports.push_back(std::move(a));
    env->DeleteLocalRef(jid);
    env->DeleteLocalRef(jnm);
  }
  env->ReleaseDoubleArrayElements(lats, la, JNI_ABORT);
  env->ReleaseDoubleArrayElements(lons, lo, JNI_ABORT);
  env->ReleaseIntArrayElements(kinds, kd, JNI_ABORT);
  env->ReleaseIntArrayElements(nrwys, nr, JNI_ABORT);
  env->ReleaseDoubleArrayElements(longest, lg, JNI_ABORT);
  LOGI("airports loaded: %zu", g.airports.size());
  g.grid_built = 0;   // rebuild the nearest-grid with the new airports
}

JNIEXPORT jint JNICALL Java_com_fableflight_mobile_GlBridge_nativeAircraftCount(JNIEnv*, jobject) { return N_AIRCRAFT; }
JNIEXPORT jstring JNICALL Java_com_fableflight_mobile_GlBridge_nativeAircraftInfo(JNIEnv* env, jobject, jint i) {
  if (i < 0 || i >= N_AIRCRAFT) return env->NewStringUTF("");
  const AcSpec& a = AIRCRAFT[i];
  char buf[600];
  snprintf(buf, sizeof buf, "%s|%s|%s", a.name, a.blurb, a.id);
  return env->NewStringUTF(buf);
}

// the AI traffic, flattened for the HUD and the map: lat, lon, alt, hdg, kt
// per aircraft, as many as the quality preset flies
JNIEXPORT jdoubleArray JNICALL Java_com_fableflight_mobile_GlBridge_nativeTraffic(JNIEnv* env, jobject) {
  std::lock_guard<std::mutex> lk(g.db_mutex);
  int n = (int)g.traffic.size();
  jdoubleArray a = env->NewDoubleArray(n * 5);
  if (!a) return nullptr;
  if (n == 0) return a;
  std::vector<double> flat(n * 5);
  for (int i = 0; i < n; i++) {
    flat[i * 5 + 0] = g.traffic[i].lat;
    flat[i * 5 + 1] = g.traffic[i].lon;
    flat[i * 5 + 2] = g.traffic[i].alt;
    flat[i * 5 + 3] = g.traffic[i].hdg;
    flat[i * 5 + 4] = g.traffic[i].kt;
  }
  env->SetDoubleArrayRegion(a, 0, n * 5, flat.data());
  return a;
}

}  // extern "C"
}  // namespace fable
