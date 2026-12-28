// fable_render.cpp — GLES3 renderer and the JNI bridge for FableFlight mobile.
//
// Everything is drawn in a local tangent frame centred on the aircraft
// (camera-relative): the world's ECEF coordinates are six-million-metre
// doubles, and as float vertex attributes their last bits are half-metre
// steps — vertices that wobble and terrain that jitters. In the local
// frame every coordinate the GPU sees is within tens of kilometres, exact
// as float, and the terrain grid can be dense near the aircraft (250 m
// cells) and coarse far out (4 km cells to the horizon), rebuilt around
// the aircraft every frame.
//
// Draw path: sky dome -> sun -> terrain (slope-shaded, water with sun
// glint) -> runway pad -> the aircraft -> clouds -> the AI traffic.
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
#include <array>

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
  float day = clamp(sin(uTod * 3.14159 / 12.0) + 0.2, 0.0, 1.0);
  vec3 dayzen = vec3(0.25, 0.45, 0.85), dayhor = vec3(0.75, 0.82, 0.90);
  vec3 nightzen = vec3(0.02, 0.03, 0.07), nighthor = vec3(0.06, 0.07, 0.12);
  vec3 zen = mix(nightzen, dayzen, day), hor = mix(nighthor, dayhor, day);
  vec3 col = mix(hor, zen, pow(clamp(up, 0.0, 1.0), 0.55));
  col += vec3(1.0, 0.8, 0.5) * pow(sun, 220.0) * 2.0;
  col += vec3(1.0, 0.55, 0.25) * pow(sun, 10.0) * 0.35 * day;
  o = vec4(col, 1.0);
})";

// The terrain, in the local frame: slope-shaded land from the mesh's own
// derivatives (dFdx/dFdy — every mountain folds with the sun), depth-shaded
// water with the sun's glint on it, and a smooth fog to the horizon.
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
float hash(vec2 p){ return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453); }
void main(){
  float day = clamp(sin(uTod * 3.14159 / 12.0) + 0.2, 0.0, 1.0);
  float h = vH;
  vec3 nrm = normalize(cross(dFdx(vWorld), dFdy(vWorld)));
  if (h < 0.0) nrm = vec3(0.0, 1.0, 0.0);
  vec3 col;
  if (h < 0.0) {
    float d = clamp(-h / 900.0, 0.0, 1.0);
    col = mix(vec3(0.10, 0.34, 0.52), vec3(0.01, 0.08, 0.22), d);
    vec3 vdir = normalize(vWorld - uEye);
    vec3 r = reflect(vdir, vec3(0.0, 1.0, 0.0));
    col += vec3(1.0, 0.9, 0.75) * pow(clamp(dot(r, normalize(uSun)), 0.0, 1.0), 90.0) * 0.9;
    col *= mix(0.25, 1.0, day);
  } else {
    col = mix(vec3(0.82, 0.78, 0.62), vec3(0.28, 0.44, 0.22), smoothstep(0.5, 5.0, h));
    col = mix(col, vec3(0.22, 0.34, 0.17), smoothstep(60.0, 500.0, h) * 0.45);
    col = mix(col, vec3(0.44, 0.42, 0.38), smoothstep(700.0, 1600.0, h));
    col = mix(col, vec3(0.92, 0.94, 0.97), smoothstep(2000.0, 2700.0, h));
    col *= 0.90 + 0.20 * hash(floor(vWorld.xz / 41.0));
  }
  float l = clamp(dot(nrm, normalize(uSun)), 0.0, 1.0);
  col *= 0.42 + 0.68 * l;
  col *= mix(0.24, 1.0, day);
  float fog = clamp(vDist / (34000.0 + uLOD * 6000.0), 0.0, 1.0);
  vec3 hor = vec3(0.72, 0.79, 0.87) * mix(0.25, 1.0, day);
  col = mix(col, hor, fog * 0.96);
  o = vec4(col, 1.0);
})";

// Objects (the aircraft, the runway, the clouds, the traffic): local frame,
// per-vertex colour, sun-shaded.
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
  vec3 n = normalize(vN);
  float l = 0.5 + 0.5 * clamp(dot(n, normalize(uSun)), 0.0, 1.0);
  l += 0.12 * pow(clamp(dot(n, normalize(uSun)), 0.0, 1.0), 8.0);
  o = vec4(uCol.rgb * vC * l * mix(0.28, 1.0, day), uCol.a);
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
  Vec3 z = (eye - at).norm();
  Vec3 x = up.cross(z).norm();
  Vec3 y = z.cross(x);
  midentity(m);
  m[0] = (float)x.x; m[1] = (float)y.x; m[2] = (float)z.x; m[3] = 0.0f;
  m[4] = (float)x.y; m[5] = (float)y.y; m[6] = (float)z.y; m[7] = 0.0f;
  m[8] = (float)x.z; m[9] = (float)y.z; m[10] = (float)z.z; m[11] = 0.0f;
  m[12] = (float)-eye.dot(x); m[13] = (float)-eye.dot(y); m[14] = (float)-eye.dot(z); m[15] = 1.0f;
}

// ---------------------------------------------------------------- local frame
// The tangent frame the whole scene is drawn in, centred on the aircraft:
// x east, y up, z north. to_local carries a world point into it as a small
// float-safe vector; dir_local carries a direction.
struct Frame { Vec3 o, e, u, n; };
static Frame frame_here() {
  const Plane& p = g.plane;
  Frame f;
  f.o = p.pos;
  f.e = east_at(p.lat, p.lon);
  f.u = p.pos.norm();
  f.n = north_at(p.lat, p.lon);
  return f;
}
static Vec3 to_local(const Frame& f, const Vec3& p) {
  Vec3 d = p - f.o;
  return Vec3{ d.dot(f.e), d.dot(f.u), d.dot(f.n) };
}
static Vec3 dir_local(const Frame& f, const Vec3& d) {
  return Vec3{ d.dot(f.e), d.dot(f.u), d.dot(f.n) };
}

// ---------------------------------------------------------------- render state
struct Renderer {
  GLuint sky_p, ter_p, obj_p;
  GLuint sky_vao;
  GLuint ter_vao, ter_vbo; GLsizei ter_n;
  GLuint ac_vao, ac_vbo; GLsizei ac_n;
  GLuint rw_vao, rw_vbo; GLsizei rw_n;
  GLuint cl_vao, cl_vbo; GLsizei cl_n;
  std::vector<double> cloud_lat, cloud_lon, cloud_alt, cloud_sx, cloud_sy;  // laid-out cells
  double cl_lat = 0, cl_lon = 0;   // where the clouds were laid out
  bool init = false;
  int frame = 0;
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

// ---------------------------------------------------------------- mesh primitives
// The building blocks every aircraft is assembled from. All in the body
// frame (+x right, +y up, -z forward).
struct MeshBuf {
  std::vector<float> v;
  void quad(Vec3 a, Vec3 b, Vec3 c, Vec3 d, Vec3 col) {
    Vec3 n = (b - a).cross(c - a).norm();
    for (Vec3 p : { a, b, c, a, c, d }) {
      v.push_back((float)p.x); v.push_back((float)p.y); v.push_back((float)p.z);
      v.push_back((float)n.x); v.push_back((float)n.y); v.push_back((float)n.z);
      v.push_back((float)col.x); v.push_back((float)col.y); v.push_back((float)col.z);
    }
  }
  // a fuselage from stations along z: (z, radius, yCentre) triples, joined
  // ring to ring, with caps
  void tube(std::vector<std::array<double, 3>> st, Vec3 col,
            double sx = 1.15, double sy = 0.95, int seg = 10) {
    auto ring = [&](int i) {
      std::vector<Vec3> pts;
      double z = st[i][0], r = st[i][1], yc = st[i][2];
      for (int k = 0; k < seg; k++) {
        double a = k * 6.2831853 / seg;
        pts.push_back(Vec3{ cos(a) * r * sx, yc + sin(a) * r * sy, z });
      }
      return pts;
    };
    std::vector<Vec3> first = ring(0), prev = first;
    for (size_t i = 1; i < st.size(); i++) {
      std::vector<Vec3> cur = ring(i);
      for (int k = 0; k < seg; k++) {
        int k2 = (k + 1) % seg;
        quad(prev[k], cur[k], cur[k2], prev[k2], col);
      }
      prev = cur;
    }
    Vec3 cA{ 0, st[0][2], st[0][0] }, cB{ 0, st.back()[2], st.back()[0] };
    for (int k = 0; k < seg; k++) {
      int k2 = (k + 1) % seg;
      quad(cA, first[k], first[k2], cA, col);
      quad(cB, prev[k2], prev[k], cB, col);
    }
  }
  // a wing slab between two stations: (x, y, z of the leading edge) with the
  // chord at each, and a thickness — swept, tapered, with dihedral baked in
  void slab(double x0, double y0, double z0, double c0,
            double x1, double y1, double z1, double c1, double th, Vec3 col) {
    Vec3 a0{x0, y0 + th, z0}, a1{x1, y1 + th, z1};
    Vec3 b0{x0, y0 + th, z0 + c0}, b1{x1, y1 + th, z1 + c1};
    Vec3 e0{x0, y0 - th, z0}, e1{x1, y1 - th, z1};
    Vec3 f0{x0, y0 - th, z0 + c0}, f1{x1, y1 - th, z1 + c1};
    quad(a0, a1, b1, b0, col);
    quad(f0, f1, e1, e0, col);
    quad(a0, e0, e1, a1, col);
    quad(a1, b1, f1, e1, col);
    quad(b0, b1, f1, f0, col);
  }
  // a vertical fin rising h from (x, y0, z0), swept back and canted outward
  void fin(double x, double y0, double z0, double c0, double h, double cant, Vec3 col) {
    double z1 = z0 + tan(0.35) * h;
    double xt = x + sin(cant) * h;
    double th = max(0.05, h * 0.035);
    for (double dx : { -th, th })
      quad(Vec3{x + dx, y0, z0}, Vec3{x + dx, y0, z0 + c0},
           Vec3{xt + dx, y0 + h, z1 + c0 * 0.6}, Vec3{xt + dx, y0 + h, z1}, col);
    quad(Vec3{x - th, y0, z0}, Vec3{xt - th, y0 + h, z1},
         Vec3{xt + th, y0 + h, z1}, Vec3{x + th, y0, z0}, col);
  }
  // a disc perpendicular to n (props, rotors, wheels, engine intakes)
  void disc(Vec3 c, Vec3 n, double r, Vec3 col, int seg = 8) {
    Vec3 t = fabs(n.y) < 0.9 ? Vec3{0, 1, 0} : Vec3{1, 0, 0};
    Vec3 a = n.cross(t).norm(), b = n.cross(a);
    for (int k = 0; k < seg; k++) {
      double a0 = k * 6.2831853 / seg, a1 = (k + 1) * 6.2831853 / seg;
      Vec3 p0 = c + a * (cos(a0) * r) + b * (sin(a0) * r);
      Vec3 p1 = c + a * (cos(a1) * r) + b * (sin(a1) * r);
      quad(c, p0, p1, c, col);
    }
  }
  // a thin blade from c along dir: props and rotors
  void blade(Vec3 c, Vec3 dir, double len, double w, Vec3 col) {
    Vec3 xw = Vec3{0, 1, 0}.cross(dir).norm();
    if (xw.len() < 0.1) xw = Vec3{1, 0, 0};
    quad(c + xw * w, c - xw * w, c - xw * w + dir * len, c + xw * w + dir * len, col);
  }
};

// ---------------------------------------------------------------- aircraft
// One silhouette per type, in the body frame, from the real dimensions in
// the spec: fuselage stations (a nose cone, a tail cone), swept tapered
// wings with dihedral and winglets, the tailplane, the fin(s) in the
// airline's accent, engine pods with pylons and intakes, the cockpit's
// windows, the prop discs, the landing gear — each part in its own colour.
static void build_aircraft_mesh(int idx, bool gearDown) {
  if (R.ac_vao) { glDeleteVertexArrays(1, &R.ac_vao); R.ac_vao = 0; }
  R.ac_n = 0;
  const AcSpec* s = &AIRCRAFT[idx];
  const char* id = s->id;
  MeshBuf m;
  Vec3 winC{0.03, 0.05, 0.09}, dark{0.05, 0.05, 0.06}, propC{0.55, 0.56, 0.58};

  double L = 10, fr = 1, sweep = 0.4, dihedral = 0.06, finH = 0.10;
  int pods = 0, fins = 1;
  bool highWing = false, delta = false, rotor = false, fwing = false, prop = false,
       winglet = false, canopy = false, fixedGear = false;
  Vec3 fusC{0.93, 0.94, 0.96}, wingC{0.62, 0.65, 0.70}, tailC{0.10, 0.25, 0.55},
       engC{0.28, 0.29, 0.31}, accC{0.28, 0.29, 0.31};

  if      (!strcmp(id, "c172"))     { L=8.3;  fr=0.62; sweep=0.05; dihedral=0.03; prop=true; canopy=true; fixedGear=true;
    fusC={0.92,0.94,0.96}; wingC={0.76,0.79,0.83}; tailC={0.78,0.16,0.14}; }
  else if (!strcmp(id, "dr400"))   { L=8.7;  fr=0.62; sweep=0.04; dihedral=0.03; highWing=true; prop=true; fixedGear=true;
    fusC={0.93,0.95,0.96}; wingC={0.80,0.82,0.85}; tailC={0.80,0.18,0.15}; }
  else if (!strcmp(id, "pa28"))    { L=8.4;  fr=0.62; sweep=0.03; dihedral=0.05; prop=true; canopy=true; fixedGear=true;
    fusC={0.92,0.94,0.96}; wingC={0.72,0.75,0.79}; tailC={0.75,0.18,0.16}; }
  else if (!strcmp(id, "bonanza")) { L=10.6; fr=0.72; sweep=0.06; dihedral=0.06; prop=true; canopy=true;
    fusC={0.93,0.95,0.97}; wingC={0.70,0.73,0.77}; tailC={0.45,0.10,0.12}; }
  else if (!strcmp(id, "b747"))    { L=70.6; fr=3.20; sweep=0.66; dihedral=0.09; pods=4; winglet=true; canopy=true;
    fusC={0.94,0.95,0.97}; wingC={0.60,0.63,0.68}; tailC={0.10,0.28,0.58}; engC={0.32,0.33,0.35}; }
  else if (!strcmp(id, "c130"))    { L=29.8; fr=1.85; sweep=0.05; dihedral=0.05; highWing=true; pods=4; prop=true; fixedGear=true; canopy=true;
    fusC={0.45,0.47,0.38}; wingC={0.38,0.40,0.33}; tailC={0.28,0.30,0.24}; engC={0.30,0.32,0.26}; }
  else if (!strcmp(id, "fa18"))    { L=17.1; fr=1.05; sweep=0.55; dihedral=0.0; pods=2; fins=2; finH=0.12; canopy=true;
    fusC={0.62,0.64,0.68}; wingC={0.55,0.57,0.62}; tailC={0.30,0.32,0.36}; }
  else if (!strcmp(id, "f4"))     { L=19.8; fr=0.95; sweep=0.60; dihedral=0.0; pods=2; fins=1; finH=0.14; canopy=true;
    fusC={0.58,0.60,0.64}; wingC={0.52,0.54,0.58}; tailC={0.30,0.32,0.36}; }
  else if (!strcmp(id, "f22"))    { L=19.0; fr=1.15; sweep=0.50; dihedral=0.0; pods=2; fins=2; finH=0.14; canopy=true;
    fusC={0.55,0.57,0.62}; wingC={0.50,0.52,0.57}; tailC={0.28,0.30,0.34}; }
  else if (!strcmp(id, "b2"))     { L=21.0; fr=1.2; sweep=0.58; dihedral=-0.02; fins=0; fwing=true; canopy=true;
    fusC={0.30,0.31,0.33}; wingC={0.28,0.29,0.31}; tailC={0.18,0.19,0.20}; }
  else if (!strcmp(id, "starship")){ L=50.0; fr=2.25; sweep=0.10; dihedral=0.0; fins=2; finH=0.16; canopy=true;
    fusC={0.72,0.74,0.78}; wingC={0.72,0.74,0.78}; tailC={0.20,0.21,0.23}; }
  else if (!strcmp(id, "concorde")){ L=61.7; fr=1.40; sweep=1.05; dihedral=0.0; delta=true; fins=1; finH=0.10; canopy=true;
    fusC={0.93,0.95,0.97}; wingC={0.88,0.90,0.93}; tailC={0.20,0.30,0.75}; }
  else if (!strcmp(id, "sr71"))   { L=32.7; fr=0.80; sweep=0.90; dihedral=0.0; delta=true; pods=2; fins=2; finH=0.10; canopy=true;
    fusC={0.06,0.06,0.07}; wingC={0.05,0.05,0.06}; tailC={0.04,0.04,0.05}; engC={0.04,0.04,0.05}; }
  else if (!strcmp(id, "x15"))    { L=15.4; fr=1.05; sweep=0.35; dihedral=0.0; fins=1; finH=0.22; canopy=true;
    fusC={0.20,0.17,0.24}; wingC={0.18,0.16,0.22}; tailC={0.10,0.09,0.13}; }
  else if (!strcmp(id, "g650"))   { L=30.4; fr=1.20; sweep=0.55; dihedral=0.07; pods=2; winglet=true; canopy=true;
    fusC={0.93,0.95,0.97}; wingC={0.62,0.65,0.70}; tailC={0.10,0.20,0.55}; }
  else if (!strcmp(id, "a350"))   { L=66.8; fr=3.00; sweep=0.62; dihedral=0.09; pods=2; winglet=true; canopy=true;
    fusC={0.94,0.96,0.98}; wingC={0.60,0.63,0.68}; tailC={0.13,0.30,0.70}; engC={0.15,0.16,0.18}; }
  else if (!strcmp(id, "a320"))   { L=37.6; fr=2.00; sweep=0.55; dihedral=0.08; pods=2; winglet=true; canopy=true;
    fusC={0.94,0.96,0.98}; wingC={0.60,0.63,0.68}; tailC={0.16,0.33,0.70}; }
  else if (!strcmp(id, "a380"))   { L=72.7; fr=3.55; sweep=0.60; dihedral=0.09; pods=4; winglet=true; canopy=true;
    fusC={0.94,0.96,0.98}; wingC={0.60,0.63,0.68}; tailC={0.20,0.45,0.85}; }
  else /* h145 */                  { L=13.5; fr=1.05; rotor=true; fixedGear=true;
    fusC={0.95,0.78,0.15}; wingC={0.95,0.78,0.15}; tailC={0.15,0.15,0.17}; engC={0.20,0.20,0.22}; }

  double half = s->span * 0.5;
  double zN = -L * 0.5, zT = L * 0.42;

  if (rotor) {
    // H145: cabin, tail boom, stabiliser, fin with the Fenestron shroud,
    // the mast and the five-blade rotor
    m.tube({ { -L * 0.5, 0.82, 0.10 }, { -L * 0.38, 1.05, 0.08 }, { -L * 0.16, 1.02, 0.08 },
             { L * 0.16, 0.60, 0.28 }, { L * 0.48, 0.14, 0.32 } }, fusC, 1.25, 0.9, 4);
    m.tube({ { -L * 0.5, 0.55, 0.22 }, { -L * 0.34, 0.95, 0.10 } }, winC, 1.1, 0.85, 4);
    m.fin(0.0, 0.4, L * 0.40, 0.7, 1.15, 0.0, tailC);
    m.disc(Vec3{0, 1.0, L * 0.46}, Vec3{0, 0, -1}, 0.55, dark, 10);
    m.tube({ { 0.0, 0.12, 1.65 }, { 0.55, 0.10, 1.78 } }, engC, 1.0, 1.0, 1);
    for (int k = 0; k < 4; k++) {
      double a = k * 6.2831853 / 4;
      m.blade(Vec3{0, 1.85, 0.1}, Vec3{cos(a), 0, sin(a)}, 5.3, 0.16, propC);
    }
    m.disc(Vec3{0, 1.85, 0.1}, Vec3{0, 1, 0}, 5.5, Vec3{0.18, 0.19, 0.20}, 10);
    // skids
    m.tube({ { -0.35, -1.05, -0.5 }, { -0.35, -1.05, 1.6 } }, engC, 1, 1, 1);
    m.tube({ { 0.35, -1.05, -0.5 }, { 0.35, -1.05, 1.6 } }, engC, 1, 1, 1);
    upload_obj_mesh(m.v, R.ac_vao, R.ac_vbo, R.ac_n);
    return;
  }

  // ---- fuselage: nose cone, constant mid, tail cone
  std::vector<std::array<double, 3>> st = {
    { zN,               0.06, 0.0 },
    { zN + L * 0.06,   fr * 0.55, 0.0 },
    { zN + L * 0.14,   fr * 0.88, 0.0 },
    { zN + L * 0.24,   fr, 0.0 },
    { zT - L * 0.28,   fr, 0.0 },
    { zT - L * 0.12,   fr * 0.72, 0.0 },
    { zT,              fr * 0.30, 0.0 },
    { zT + L * 0.04,   fr * 0.10, 0.0 },
  };
  m.tube(st, fusC, 1.18, 0.95, 10);

  // ---- the cockpit: a dark windows band on the nose (airliners, fighters)
  if (canopy && !highWing) {
    m.tube({ { zN + L * 0.045, fr * 1.002, 0.0 }, { zN + L * 0.11, fr * 1.002, 0.0 } },
           winC, 1.18, 0.95, 10);
  }
  // a bubble canopy for the high-wing singles
  if (canopy && highWing) {
    m.tube({ { zN + L * 0.06, fr * 0.55, fr * 0.28 }, { zN + L * 0.18, fr * 0.62, fr * 0.28 },
             { zN + L * 0.30, fr * 0.42, fr * 0.26 } }, winC, 1.1, 0.9, 8);
  }

  // ---- wings (the deltas and the flying wing carry their own tails)
  bool wings = strcmp(id, "starship") != 0;
  double rootX = max(fr * 0.85, 0.3);
  if (fwing) rootX = 0.2;
  if (wings) {
    double zLEbase = fwing ? -L * 0.38 : delta ? -L * 0.12 : -L * 0.10;
    double rootC = fwing ? L * 0.62 : delta ? L * 0.50 : L * 0.22;
    double tipC = fwing ? 2.4 : delta ? rootC * 0.06 : rootC * 0.30;
    double wy = highWing ? fr * 0.8 : fr * 0.05;
    double mid = half * 0.55;
    for (int sgn : { -1, 1 }) {
      double x0 = sgn * rootX, x1 = sgn * mid, x2 = sgn * half;
      double zLE1 = zLEbase + tan(sweep) * (mid - rootX);
      double zLE2 = zLEbase + tan(sweep) * (half - rootX);
      double y1 = wy + tan(dihedral) * (mid - rootX);
      double y2 = wy + tan(dihedral) * (half - rootX);
      m.slab(x0, wy, zLEbase, rootC, x1, y1, zLE1, rootC * 0.55, 0.09 * rootC + 0.06, wingC);
      m.slab(x1, y1, zLE1, rootC * 0.55, x2, y2, zLE2, tipC, 0.05 * rootC + 0.04, wingC);
      // winglet at the tip, in the airline's accent
      if (winglet)
        m.fin(sgn * (half - 0.4), y2 - 0.2, zLE2 + tipC * 0.2, tipC * 0.8, L * 0.016 + half * 0.008, sgn * 0.35, tailC);
    }
    // tailplane
    if (!delta && !fwing) {
      double tpC = L * 0.07, tpZ = zT - L * 0.07, ty = fr * 0.9;
      for (int sgn : { -1, 1 })
        m.slab(sgn * rootX, ty, tpZ, tpC, sgn * half * 0.35, ty, tpZ + L * 0.04, tpC * 0.6, 0.15, wingC);
    }
  }

  // ---- the fin(s), in the airline's accent colour
  for (int k = 0; k < fins; k++) {
    double fx = fins == 2 ? (strcmp(id, "sr71") == 0 ? half * 0.85 : half * 0.38) * (k ? 1 : -1) : 0.0;
    m.fin(fx, fr * 0.75, zT - L * 0.15, L * 0.10, L * finH, fins == 2 ? 0.42 : 0.0, tailC);
  }

  // ---- engine pods under the wings, with pylons and intakes
  if (pods > 0) {
    double pr = max(0.30, fr * 0.33), pl = pr * 4.2;
    for (int k = 0; k < pods; k++) {
      double f = (pods == 4) ? ((k % 2 == 0) ? 0.42 : 0.68)
                             : (strcmp(id, "sr71") == 0 ? 0.72 : 0.45);
      double sgn = (pods == 2) ? (k == 0 ? -1.0 : 1.0) : (k < 2 ? -1.0 : 1.0);
      double x = sgn * half * f;
      double wyS = (highWing ? fr * 0.8 : fr * 0.05) + tan(dihedral) * (half * f - rootX);
      double zS = (delta ? -L * 0.12 : -L * 0.10) + tan(sweep) * (half * f - rootX) + pr * 1.6;
      m.slab(x, wyS - pr * 0.6, zS - pl * 0.5, pr * 1.8, x, wyS - pr * 1.1, zS - pl * 0.5, pr * 1.2, pr * 0.28, wingC);
      m.tube({ { zS - pl * 0.45, pr, wyS - pr * 1.2 }, { zS, pr, wyS - pr * 1.2 },
               { zS + pl * 0.55, pr * 0.55, wyS - pr * 1.2 } }, engC, 1.0, 1.0, 8);
      m.disc(Vec3{x, wyS - pr * 1.2, zS - pl * 0.45}, Vec3{0, 0, -1}, pr * 0.85, dark, 10);
      // the C-130's props turn on the pods
      if (!strcmp(id, "c130")) {
        for (int b = 0; b < 4; b++) {
          double a = b * 6.2831853 / 4;
          m.blade(Vec3{x, wyS - pr * 1.2, zS - pl * 0.5 - 0.1},
                  Vec3{cos(a), sin(a) * 0.2, 0}, pr * 1.45, pr * 0.16, propC);
        }
      }
    }
  }

  // ---- the prop at the nose, with its spinner
  if (prop) {
    double pr = max(0.80, s->engine.prop_d * 0.42);
    for (int b = 0; b < 2; b++) {
      double a = b * 3.14159265;
      m.blade(Vec3{0, 0, zN - 0.1}, Vec3{cos(a), sin(a), 0}, pr, 0.14, propC);
    }
    m.tube({ { zN - 0.16, 0.10, 0.0 }, { zN, 0.02, 0.0 } }, engC, 1.0, 1.0, 1);
  }

  // ---- the B-2's centre hump and the Starship's nose collar
  if (fwing) m.tube({ { -L * 0.18, 0.8, 0.55 }, { 0, 0.92, 0.55 }, { L * 0.26, 0.88, 0.55 } }, fusC, 1.2, 0.9, 8);
  if (!strcmp(id, "starship"))
    m.tube({ { zN + L * 0.38, fr * 1.03, 0.0 }, { zN + L * 0.5, fr * 1.03, 0.0 } }, accC, 1.0, 1.0, 2);

  // ---- landing gear: a nose strut and two mains, wheels as discs
  if (gearDown || fixedGear) {
    double wr = max(0.16, fr * 0.32), sr = max(0.05, fr * 0.07);
    double gearY = -fr * 0.95;
    // nose
    m.tube({ { 0, sr, zN + L * 0.08, }, { 0, sr, gearY } }, engC, 1, 1, 1);
    m.tube({ { zN + L * 0.08, sr, 0 }, { zN + L * 0.08, sr, gearY - wr * 0.2 } }, engC, 1, 1, 1);
    m.disc(Vec3{0, gearY - wr * 0.2, zN + L * 0.08}, Vec3{1, 0, 0}, wr, dark, 10);
    // mains
    for (int sgn : { -1, 1 }) {
      double mx = sgn * max(0.9, fr * 1.3);
      m.tube({ { mx, sr, zT - L * 0.20, }, { mx, sr, gearY } }, engC, 1, 1, 1);
      m.tube({ { zT - L * 0.20, sr, mx }, { zT - L * 0.20, sr, gearY - wr * 0.2 } }, engC, 1, 1, 1);
      m.disc(Vec3{mx, gearY - wr * 0.2, zT - L * 0.20}, Vec3{1, 0, 0}, wr, dark, 10);
    }
  }

  upload_obj_mesh(m.v, R.ac_vao, R.ac_vbo, R.ac_n);
}

// ---------------------------------------------------------------- terrain
// A grid of cells around the aircraft in the local frame: dense near
// (250-600 m cells within ~4 km) and coarse far (up to 4 km cells out to
// ~40 km), so the ground under the aircraft has detail and the horizon
// still reaches. One grid, shared boundary vertices, no cracks; the LOD
// ladder per quality preset's terrain_lod. Rebuilt every frame in the
// frame the renderer is about to draw, so nothing is ever stale.
static const double LOD_LADDER[4][6] = {
  { 8,   600.0, 6, 2700.0, 5, 4600.0 },   // lod 0 (potato)
  { 10,  400.0, 8, 1500.0, 6, 3400.0 },   // lod 1
  { 12,  300.0, 9, 1400.0, 7, 2800.0 },   // lod 2
  { 14,  250.0, 10, 1200.0, 7, 2900.0 },  // lod 3
};

static void build_terrain(const Frame& f) {
  int lod = clampd(g.qs.terrain_lod, 0, 3);
  const double* lad = LOD_LADDER[lod];
  // station coordinates along each axis, negative to positive
  std::vector<double> axis;
  for (int sgn = 0; sgn < 2; sgn++) {
    double x = 0;
    if (sgn) axis.push_back(0);
    for (int seg = 0; seg < 3; seg++) {
      int n = (int)lad[seg * 2];
      double st = lad[seg * 2 + 1];
      for (int i = 0; i < n; i++) {
        x += st;
        axis.push_back(sgn ? x : -x);
      }
    }
  }
  int N = (int)axis.size();
  // grid points: local position + terrain height, computed in doubles
  std::vector<float> grid(N * N * 4);
  for (int j = 0; j < N; j++) {
    for (int i = 0; i < N; i++) {
      double a = axis[i], b = axis[j];
      Vec3 ce = f.o + f.e * a + f.n * b;
      double la, lo;
      ecef_to_lla(ce, la, lo);
      double h = terrain_height(la, lo);
      Vec3 w = lla_to_ecef(la, lo, h);
      Vec3 l = to_local(f, w);
      int p = (j * N + i) * 4;
      grid[p] = (float)l.x; grid[p + 1] = (float)l.y; grid[p + 2] = (float)l.z; grid[p + 3] = (float)h;
    }
  }
  // triangles, two per cell
  std::vector<float> v;
  v.reserve((N - 1) * (N - 1) * 24);
  for (int j = 0; j < N - 1; j++) {
    for (int i = 0; i < N - 1; i++) {
      int p00 = (j * N + i) * 4, p10 = (j * N + i + 1) * 4,
          p01 = ((j + 1) * N + i) * 4, p11 = ((j + 1) * N + i + 1) * 4;
      for (int p : { p00, p10, p11, p00, p11, p01 }) {
        v.push_back(grid[p]); v.push_back(grid[p + 1]); v.push_back(grid[p + 2]); v.push_back(grid[p + 3]);
      }
    }
  }
  glBindVertexArray(R.ter_vao);
  glBindBuffer(GL_ARRAY_BUFFER, R.ter_vbo);
  glBufferData(GL_ARRAY_BUFFER, v.size() * 4, v.data(), GL_DYNAMIC_DRAW);
  glBindVertexArray(0);
  R.ter_n = (GLsizei)(v.size() / 4);
}

// ---------------------------------------------------------------- runway
// The nearest airport's strips, grey with centreline dashes, threshold
// bars and edge stripes, laid on the terrain in the local frame.
static void build_runway(const Frame& f) {
  R.rw_n = 0;
  std::lock_guard<std::mutex> lk(g.db_mutex);
  if (g.nearest_apt < 0 || g.nearest_apt >= (int)g.airports.size()) return;
  const Airport& a = g.airports[g.nearest_apt];
  double gh = ground_height(a.lat, a.lon) + 0.4;
  double lenM = a.longest > 300.0 ? a.longest : 1800.0;
  Vec3 asph{0.20, 0.20, 0.23}, line{0.85, 0.85, 0.80};
  MeshBuf m;
  Vec3 upl{0, 1, 0};
  auto quad = [&](Vec3 p1, Vec3 p2, Vec3 p3, Vec3 p4, Vec3 col) {
    for (Vec3 w : { p1, p2, p3, p1, p3, p4 }) {
      m.v.insert(m.v.end(), { (float)w.x, (float)w.y, (float)w.z,
                              (float)upl.x, (float)upl.y, (float)upl.z,
                              (float)col.x, (float)col.y, (float)col.z });
    }
  };
  auto ll = [&](double la, double lo) { return to_local(f, lla_to_ecef(la, lo, gh)); };
  auto strip = [&](double la1, double lo1, double la2, double lo2, bool ns) {
    quad(ll(la1, lo1), ll(la2, lo1), ll(la2, lo2), ll(la1, lo2), asph);
    double cx = (la1 + la2) / 2, cz = (lo1 + lo2) / 2;
    for (double t = -lenM * 0.45; t < lenM * 0.45; t += 90.0) {
      double s = t / 111000.0, e = (t + 30.0) / 111000.0, w = 0.75 / 111000.0;
      if (ns) quad(ll(cx + s, cz - w), ll(cx + e, cz - w), ll(cx + e, cz + w), ll(cx + s, cz + w), line);
      else    quad(ll(cx - w, cz + s), ll(cx + w, cz + s), ll(cx + w, cz + e), ll(cx - w, cz + e), line);
    }
    // threshold bars at both ends
    double hw = 22.5 / 111000.0;
    for (double end : { -0.5, 0.5 }) {
      for (int b = -4; b <= 4; b++) {
        if (b == 0) continue;
        double off = b * 3.0 / 111000.0;
        if (ns) quad(ll(cx + lenM * end / 111000.0 + end * 30.0 / 111000.0, cz + off - 1.0 / 111000.0),
                     ll(cx + lenM * end / 111000.0 + end * 30.0 / 111000.0, cz + off + 1.0 / 111000.0),
                     ll(cx + lenM * end / 111000.0, cz + off + 1.0 / 111000.0),
                     ll(cx + lenM * end / 111000.0, cz + off - 1.0 / 111000.0), line);
        else quad(ll(cx + off - 1.0 / 111000.0, cz + lenM * end / 111000.0 + end * 30.0 / 111000.0),
                  ll(cx + off + 1.0 / 111000.0, cz + lenM * end / 111000.0 + end * 30.0 / 111000.0),
                  ll(cx + off + 1.0 / 111000.0, cz + lenM * end / 111000.0),
                  ll(cx + off - 1.0 / 111000.0, cz + lenM * end / 111000.0), line);
      }
    }
    (void)hw;
  };
  double halfLen = lenM / 2 / 111000.0, w45 = 22.5 / 111000.0;
  strip(a.lat - halfLen, a.lon - w45, a.lat + halfLen, a.lon + w45, true);
  if (a.rwys >= 2) {
    double hw = 22.5 / (111000.0 * cos(a.lat * PI / 180.0));
    strip(a.lat - hw, a.lon - halfLen * cos(a.lat * PI / 180.0),
          a.lat + hw, a.lon + halfLen * cos(a.lat * PI / 180.0), false);
  }
  upload_obj_mesh(m.v, R.rw_vao, R.rw_vbo, R.rw_n);
}

// ---------------------------------------------------------------- clouds
// Stationary billboards on a 3.5 km hash grid around the aircraft,
// translucent, by the quality preset; the cells are kept in lat/lon and the
// quads rebuilt in the current frame, so the clouds sit still over the
// ground while the aircraft moves under them.
static void build_clouds(const Frame& f) {
  int dens = g.qs.clouds;
  if (dens <= 0) {
    if (R.cl_vao) { glDeleteVertexArrays(1, &R.cl_vao); R.cl_vao = 0; R.cl_vbo = 0; }
    R.cl_n = 0; R.cl_lat = g.plane.lat; R.cl_lon = g.plane.lon;
    return;
  }
  double dLat = g.plane.lat - R.cl_lat, dLon = (g.plane.lon - R.cl_lon) * cos(g.plane.lat * PI / 180.0);
  if (R.cl_lat == 0 && R.cl_lon == 0) dLat = dLon = 1e9;   // first layout
  if (R.cl_n >= 0 && hypot(dLat, dLon) * 111000.0 < 2500.0 && !R.cloud_lat.empty()) {
    // relayout not needed: rebuild the quads in the current frame only
  } else {
    R.cl_lat = g.plane.lat; R.cl_lon = g.plane.lon;
    const double CELL = 3500.0;
    double mx = g.plane.lon * 111000.0 * cos(g.plane.lat * PI / 180.0);
    double my = g.plane.lat * 111000.0;
    int cells = dens == 1 ? 3 : 5;
    R.cloud_lat.clear(); R.cloud_lon.clear(); R.cloud_alt.clear(); R.cloud_sx.clear(); R.cloud_sy.clear();
    for (int gy = -cells; gy <= cells; gy++) for (int gx = -cells; gx <= cells; gx++) {
      uint64_t cx = (uint64_t)floor(mx / CELL) + gx, cy = (uint64_t)floor(my / CELL) + gy;
      uint64_t h = cx * 1000003ull + cy * 47007ull;
      h ^= h >> 33; h *= 0xff51afd7ed558ccdull; h ^= h >> 33;
      if ((h % 1000) >= (dens == 1 ? 55u : 30u)) continue;
      double ox = mx + gx * CELL + (double)(h % 1000) / 1000.0 * CELL - CELL / 2;
      double oy = my + gy * CELL + (double)((h >> 10) % 1000) / 1000.0 * CELL - CELL / 2;
      R.cloud_lat.push_back(oy / 111000.0);
      R.cloud_lon.push_back(ox / (111000.0 * cos(g.plane.lat * PI / 180.0)));
      R.cloud_alt.push_back(1700.0 + (double)((h >> 20) % 1500));
      R.cloud_sx.push_back(380.0 + (double)((h >> 30) % 550));
      R.cloud_sy.push_back(300.0 + (double)((h >> 40) % 350));
    }
  }
  MeshBuf m;
  Vec3 upl{0, 1, 0};
  for (size_t i = 0; i < R.cloud_lat.size(); i++) {
    double la = R.cloud_lat[i], lo = R.cloud_lon[i];
    Vec3 c = to_local(f, lla_to_ecef(la, lo, R.cloud_alt[i]));
    double br = 0.90 + (double)(i % 10) / 100.0;
    Vec3 col{br, br, br + 0.02};
    Vec3 e2 = f.e * (R.cloud_sx[i] * 0.5), n2 = f.n * (R.cloud_sy[i] * 0.5);
    for (Vec3 w : { c - e2 - n2, c + e2 - n2, c + e2 + n2, c - e2 + n2,
                    c - e2 - n2, c + e2 + n2, c + e2 + n2, c - e2 + n2 }) {
      m.v.insert(m.v.end(), { (float)w.x, (float)w.y, (float)w.z,
                              (float)upl.x, (float)upl.y, (float)upl.z,
                              (float)col.x, (float)col.y, (float)col.z });
    }
  }
  upload_obj_mesh(m.v, R.cl_vao, R.cl_vbo, R.cl_n);
}

// ---------------------------------------------------------------- init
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
  glEnable(GL_DEPTH_TEST);
  R.init = true;
  LOGI("renderer init ok (local frame)");
}

// ---------------------------------------------------------------- frame
static void render_frame(double dt) {
  if (!R.init) init_renderer();
  const QualitySet& qs = g.qs;
  // physics substeps — every call. When the quality preset caps the frame
  // rate, a skipped draw must not skip simulated time as well.
  if (!g.paused) {
    int n = g.plane.spec->mass > 100000 ? 4 : 2;
    for (int i = 0; i < n; i++) physics(g.plane, dt / n);
  }
  {
    std::lock_guard<std::mutex> lk(g.db_mutex);
    find_nearest();
  }
  update_traffic(dt);

  // the local tangent frame everything is drawn in
  Frame f = frame_here();
  build_terrain(f);
  build_runway(f);
  build_clouds(f);

  // fps cap: the physics above ran; only the drawing below is gated
  if (qs.fps_cap > 0) {
    static double carry = 0;
    carry += dt;
    double want = 1.0 / qs.fps_cap;
    if (carry < want) return;
    carry = max(carry - want, 0.0);
  }

  glViewport(0, 0, g.vw, g.vh);
  glClearColor(0.5f, 0.7f, 0.9f, 1);
  glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
  glEnable(GL_DEPTH_TEST);

  Plane& p = g.plane;
  // sun direction by time of day, in the local frame
  double sunA = (g.tod / 24.0) * 6.28318530717959 - PI * 0.5;
  Vec3 sunE = (f.n * cos(sunA) + f.u * sin(sunA) + f.e * 0.18).norm();
  Vec3 sun = dir_local(f, sunE);

  // camera, in ECEF then carried into the local frame
  Vec3 eyeE;
  if (g.cam_mode == 1) {          // cockpit
    eyeE = p.pos + p.up * 1.2 + p.front * (p.spec->span * 0.06);
  } else {                        // chase / orbit / tower
    Vec3 back = p.front * -1;
    Vec3 camdir = back + p.up * (-0.25 + g.cam_pitch);
    if (g.cam_yaw != 0.0) {       // the drag control orbits the camera
      double cy = cos(g.cam_yaw), sy = sin(g.cam_yaw);
      camdir = (camdir * cy + p.up.cross(camdir) * sy);
    }
    camdir = camdir.norm();
    eyeE = p.pos + camdir * (p.spec->cam_dist * (g.cam_mode == 0 ? 1.0 : 2.0)) + p.up * 2;
  }
  Vec3 eye = to_local(f, eyeE);
  Vec3 at = to_local(f, p.pos + p.front * 4);
  float vp[16], proj[16], view[16];
  mpersp(proj, 60 * PI / 180, (double)g.vw / max(g.vh, 1), 2.0f, 60000.0f);
  mlook(view, eye, at, Vec3{0, 1, 0});
  mmul(vp, proj, view);

  // sky
  glUseProgram(R.sky_p);
  glDisable(GL_DEPTH_TEST);
  glBindVertexArray(R.sky_vao);
  glUniform3f(loc(R.sky_p, "uSun"), (float)sun.x, (float)sun.y, (float)sun.z);
  glUniform1f(loc(R.sky_p, "uTod"), (float)g.tod);
  glUniform1f(loc(R.sky_p, "uHaze"), 0.2f);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  glBindVertexArray(0);
  glEnable(GL_DEPTH_TEST);

  // terrain
  glUseProgram(R.ter_p);
  glUniformMatrix4fv(loc(R.ter_p, "uVP"), 1, GL_FALSE, vp);
  glUniform3f(loc(R.ter_p, "uEye"), (float)eye.x, (float)eye.y, (float)eye.z);
  glUniform3f(loc(R.ter_p, "uSun"), (float)sun.x, (float)sun.y, (float)sun.z);
  glUniform1f(loc(R.ter_p, "uTod"), (float)g.tod);
  glUniform1f(loc(R.ter_p, "uLOD"), (float)qs.terrain_lod);
  if (R.ter_n > 0) {
    glBindVertexArray(R.ter_vao);
    glDrawArrays(GL_TRIANGLES, 0, R.ter_n);
    glBindVertexArray(0);
  }

  // the runway pad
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

  // the aircraft: the body's basis carried into the local frame as the
  // model matrix, so the mesh's body coordinates land in the right place
  {
    Vec3 x = p.up.cross(p.front), y = p.up, z = p.front * -1;
    Vec3 xl = dir_local(f, x), yl = dir_local(f, y), zl = dir_local(f, z);
    Vec3 pl = to_local(f, p.pos);
    float model[16] = { (float)xl.x, (float)yl.x, (float)zl.x, 0,
                        (float)xl.y, (float)yl.y, (float)zl.y, 0,
                        (float)xl.z, (float)yl.z, (float)zl.z, 0,
                        (float)pl.x, (float)pl.y, (float)pl.z, 1 };
    glUseProgram(R.obj_p);
    glUniformMatrix4fv(loc(R.obj_p, "uVP"), 1, GL_FALSE, vp);
    glUniformMatrix4fv(loc(R.obj_p, "uModel"), 1, GL_FALSE, model);
    glUniform3f(loc(R.obj_p, "uEye"), (float)eye.x, (float)eye.y, (float)eye.z);
    glUniform3f(loc(R.obj_p, "uSun"), (float)sun.x, (float)sun.y, (float)sun.z);
    glUniform1f(loc(R.obj_p, "uTod"), (float)g.tod);
    glUniform4f(loc(R.obj_p, "uCol"), 1, 1, 1, 1);
    if (g.cam_mode != 1) {
      glBindVertexArray(R.ac_vao);
      glDrawArrays(GL_TRIANGLES, 0, R.ac_n);
      glBindVertexArray(0);
    }
  }

  // clouds: translucent, never written to depth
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

  // the AI traffic: distant airliner silhouettes, each in its own basis
  for (const Traffic& t : g.traffic) {
    Vec3 tpE = lla_to_ecef(t.lat, t.lon, t.alt);
    Vec3 tp = to_local(f, tpE);
    if (tp.len() > 90000.0) continue;
    double hdg = t.hdg * PI / 180.0;
    Vec3 tup = tpE.norm();
    Vec3 te = east_at(t.lat, t.lon), tn = north_at(t.lat, t.lon);
    Vec3 tf = (tn * cos(hdg) + te * sin(hdg)).norm();
    Vec3 right = tup.cross(tf);
    double sc = 30.0;
    Vec3 xl = dir_local(f, right), yl = dir_local(f, tup), zl = dir_local(f, tf * -1);
    float mm[16] = { (float)(xl.x * sc), (float)(yl.x * sc), (float)(zl.x * sc), 0,
                     (float)(xl.y * sc), (float)(yl.y * sc), (float)(zl.y * sc), 0,
                     (float)(xl.z * sc), (float)(yl.z * sc), (float)(zl.z * sc), 0,
                     (float)tp.x, (float)tp.y, (float)tp.z, 1 };
    glUseProgram(R.obj_p);
    glUniformMatrix4fv(loc(R.obj_p, "uVP"), 1, GL_FALSE, vp);
    glUniformMatrix4fv(loc(R.obj_p, "uModel"), 1, GL_FALSE, mm);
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
  // reset the flight state in place (Game holds a mutex: not copyable).
  // The airport database is NOT cleared: the menu loads it before the
  // flight starts, and it survives into every flight after.
  g.plane = Plane();
  g.nearest_apt = -1; g.apt_dist = 0; g.apt_bearing = 0;
  g.tod = 12.5; g.cam_mode = 0; g.cam_yaw = 0; g.cam_pitch = 0.25;
  g.paused = 0; g.hud_on = 1; g.t = 0; g.frames = 0;
  g.msg[0] = 0; g.msg_t = 0; g.vw = 0; g.vh = 0; g.wx = Metar{};
  g.traffic.clear();
  g.plane.spec_index = acIndex;
  g.plane.spec = &AIRCRAFT[acIndex];
  g.plane.fuel = g.plane.spec->fuel_kg;
  g.plane.gear_down = 1; g.plane.gear_pos = 1;
  build_aircraft_mesh(acIndex, true);
  LOGI("init aircraft %s (%d)", AIRCRAFT[acIndex].name, acIndex);
  return JNI_TRUE;
}

JNIEXPORT void JNICALL Java_com_fableflight_mobile_GlBridge_nativeResize(JNIEnv*, jobject, jint w, jint h) {
  g.vw = w; g.vh = h;
}

JNIEXPORT void JNICALL Java_com_fableflight_mobile_GlBridge_nativeRender(JNIEnv*, jobject, jdouble dt) {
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
    case 0:  // toggle gear — and the mesh carries the wheels in or out
      p.gear_down = !p.gear_down; snprintf(g.msg, sizeof g.msg, p.gear_down ? "Gear down" : "Gear up"); g.msg_t = 2;
      build_aircraft_mesh(p.spec_index, p.gear_down != 0);
      break;
    case 1:
      p.flap_notch = min(p.flap_notch + 1, p.spec->n_flaps - 1);
      snprintf(g.msg, sizeof g.msg, "Flaps %s", p.spec->n_flaps > 0 ? std::to_string((int)p.spec->flaps[p.flap_notch]).c_str() : "?"); g.msg_t = 2; break;
    case 2:
      p.flap_notch = max(p.flap_notch - 1, 0);
      snprintf(g.msg, sizeof g.msg, "Flaps %s", std::to_string((int)p.spec->flaps[p.flap_notch]).c_str()); g.msg_t = 2; break;
    case 3: p.brakes = !p.brakes; snprintf(g.msg, sizeof g.msg, p.brakes ? "Brakes on" : "Brakes off"); g.msg_t = 2; break;
    case 4: p.parking = !p.parking; snprintf(g.msg, sizeof g.msg, p.parking ? "Parking brake set" : "Parking brake off"); g.msg_t = 2; break;
    case 5: p.spoilers = !p.spoilers; snprintf(g.msg, sizeof g.msg, p.spoilers ? "Speedbrake out" : "Speedbrake in"); g.msg_t = 2; break;
    case 6: p.reverser = !p.reverser; snprintf(g.msg, sizeof g.msg, p.reverser ? "Reversers deployed" : "Reversers stowed"); g.msg_t = 2; break;
    case 7:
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
  g.grid_built = 0;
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
