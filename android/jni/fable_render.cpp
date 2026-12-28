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
  vec3 low = vec3(0.28, 0.42, 0.20), mid = vec3(0.45, 0.45, 0.30), high = vec3(0.55, 0.50, 0.44), snow = vec3(0.92, 0.94, 0.97);
  vec3 col = h < 3.0 ? low : h < 800.0 ? mix(low, mid, h / 800.0) : h < 2200.0 ? mix(mid, high, (h - 800.0) / 1400.0) : mix(high, snow, clamp((h - 2200.0) / 800.0, 0.0, 1.0));
  if (h < 0.5) col = vec3(0.90, 0.85, 0.72);  // sand/shore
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
uniform mat4 uVP; uniform mat4 uModel; uniform vec3 uEye;
out vec3 vN; out float vDist;
void main(){
  vec4 w = uModel * vec4(aPos, 1.0);
  vN = mat3(uModel) * aNrm;
  vDist = length(w.xyz - uEye);
  gl_Position = uVP * w;
})";

static const char* FS_OBJ = R"(#version 300 es
precision mediump float;
in vec3 vN; in float vDist;
uniform vec3 uSun; uniform float uTod; uniform vec4 uCol;
out vec4 o;
void main(){
  float day = clamp(sin(uTod * 3.14159 / 12.0) + 0.2, 0.0, 1.0);
  float l = 0.5 + 0.5 * clamp(dot(normalize(vN), normalize(uSun)), 0.0, 1.0);
  o = vec4(uCol.rgb * l * mix(0.3, 1.0, day), uCol.a);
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
  GLuint ac_vao; GLsizei ac_n;
  bool init = false;
  int frame = 0;
  std::vector<float> terrain_pos;   // reused CPU buffer
  bool terrain_valid = false;       // set once the VBO has data
} R;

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

// aircraft mesh: built once per type — box fuselage + wing planes + fin
static void build_aircraft_mesh(int idx) {
  if (R.ac_vao) glDeleteVertexArrays(1, &R.ac_vao);   // a new type drops the old mesh
  R.ac_vao = 0; R.ac_n = 0;
  const AcSpec* s = &AIRCRAFT[idx];
  std::vector<float> pos;  // x,y,z, nx,ny,nz
  double L = s->cam_dist * 1.1, W = s->span, H = W * 0.16;
  if (s->engine.kind == 4) { L = 14.0; W = 11.0; H = 3.5; }   // H145
  if (s->engine.kind == 3) { L = 70.0; W = 9.0; H = 9.0; }    // starship stack
  double fusL = L * 0.55, fusR = W * 0.07 + 0.4;
  // fuselage box (along -z nose)
  // simple: 6 faces of fuselage + 2 wing quads + fin quad + tailplane
  auto addQuad = [&](Vec3 a, Vec3 b, Vec3 c, Vec3 d) {
    Vec3 n = (b - a).cross(c - a).norm();
    for (Vec3 v : { a, b, c, a, c, d }) {
      pos.push_back((float)v.x); pos.push_back((float)v.y); pos.push_back((float)v.z);
      pos.push_back((float)n.x); pos.push_back((float)n.y); pos.push_back((float)n.z);
    }
  };
  double zN = -fusL, zT = fusL * 0.8, r = fusR;
  // fuselage: front(-z), back, sides in body frame (+x right, +y up, -z forward)
  Vec3 f0{-r, -r, zN}, f1{r, -r, zN}, f2{r, r, zN}, f3{-r, r, zN};
  Vec3 b0{-r * 0.5, -r * 0.5, zT}, b1{r * 0.5, -r * 0.5, zT}, b2{r * 0.5, r * 0.5, zT}, b3{-r * 0.5, r * 0.5, zT};
  addQuad(f0, f1, f2, f3);      // nose cap
  addQuad(b1, b0, b3, b2);      // tail cap
  addQuad(f0, f1, b1, b0);      // belly
  addQuad(f2, f3, b3, b2);      // top
  addQuad(f1, f2, b2, b1);      // right
  addQuad(f3, f0, b0, b3);      // left
  // wings: box slabs
  double wy = 0, wch = W * 0.14 + 0.8, wz = -fusL * 0.1, th = 0.25;
  addQuad(Vec3{-W, wy, wz - wch}, Vec3{W, wy, wz - wch}, Vec3{W, wy, wz + wch}, Vec3{-W, wy, wz + wch});  // top
  addQuad(Vec3{-W, wy - th, wz - wch}, Vec3{W, wy - th, wz - wch}, Vec3{W, wy - th, wz + wch}, Vec3{-W, wy - th, wz + wch});  // bottom
  // fin
  addQuad(Vec3{0, r, zT}, Vec3{0, W * 0.42 + r, zT - wch * 2}, Vec3{0, W * 0.42 + r, zT - wch}, Vec3{0, r, zT + wch * 0.3});
  // tailplane
  addQuad(Vec3{-W * 0.36, 0, zT - wch * 1.4}, Vec3{W * 0.36, 0, zT - wch * 1.4}, Vec3{W * 0.36, 0, zT - wch * 0.6}, Vec3{-W * 0.36, 0, zT - wch * 0.6});

  glGenVertexArrays(1, &R.ac_vao);
  glBindVertexArray(R.ac_vao);
  GLuint b; glGenBuffers(1, &b);
  glBindBuffer(GL_ARRAY_BUFFER, b);
  glBufferData(GL_ARRAY_BUFFER, pos.size() * 4, pos.data(), GL_STATIC_DRAW);
  int stride = 24;
  glEnableVertexAttribArray(0);
  glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 24, (void*)0);
  glEnableVertexAttribArray(1);
  glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 24, (void*)12);
  glBindVertexArray(0);
  R.ac_n = pos.size() / 6;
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
    camdir = camdir.norm();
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
  double th = terrain_height(lat, lon);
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
    p.lat, p.lon, g.nearest_apt >= 0 ? g.apt_dist : 0.0, g.apt_bearing, (double)g.paused, (double)g.hud_on, (double)(g.frames % 1000) };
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

}  // extern "C"
}  // namespace fable
