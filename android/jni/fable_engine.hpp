// fable_engine.hpp — shared engine state and physics.
//
// Java + C++ port of the Rust desktop game (upstream FableFlightTeam/FableFlight,
// synced at a0d8618). All 19 aircraft fly with their real desktop Spec numbers
// (aircraft_data.hpp, extracted from src/aircraft/*/mod.rs). The desktop
// whole-aircraft flight model (handling gains + Spec aero tables) drives the
// physics; the world is the real Earth with the real airport database; the
// weather is live METAR/open-meteo fetched by the Java layer; ATC speaks
// through Android TTS (the desktop's Kokoro ONNX voices cannot run on phones);
// multiplayer relays become AI airlifers modelled from the same routes.
#include "aircraft_data.hpp"
#include <jni.h>
#include <android/log.h>
#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <GLES3/gl3.h>
#include <EGL/egl.h>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include <unordered_map>
#include <mutex>
#include <chrono>
#include <algorithm>
using std::max; using std::min;

#define TAG "FableEngine"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace fable {

static const double PI = 3.14159265358979;
static const double KT = 0.5144444;
static const double FT = 0.3048;
static const double G0 = 9.80665;
static const double R_EARTH = 6371000.0;

static double clampd(double v, double lo, double hi) { return v < lo ? lo : v > hi ? hi : v; }
static double lerp(double a, double b, double t) { return a + (b - a) * t; }

struct Vec3 {
  double x = 0, y = 0, z = 0;
  Vec3 operator+(const Vec3& o) const { return {x+o.x, y+o.y, z+o.z}; }
  Vec3 operator-(const Vec3& o) const { return {x-o.x, y-o.y, z-o.z}; }
  Vec3 operator*(double s) const { return {x*s, y*s, z*s}; }
  Vec3 operator-() const { return {-x, -y, -z}; }
  double dot(const Vec3& o) const { return x*o.x + y*o.y + z*o.z; }
  Vec3 cross(const Vec3& o) const { return {y*o.z - z*o.y, z*o.x - x*o.z, x*o.y - y*o.x}; }
  double len() const { return sqrt(dot(*this)); }
  Vec3 norm() const { double l = len(); return l > 1e-12 ? Vec3{x/l, y/l, z/l} : Vec3{0,0,0}; }
};

// ---------------------------------------------------------------- quality
// The first-launch picker's six levels, from potato phone to "phone of a tank".
// Mirrors the desktop Preset::apply ladders (graphics_core.rs) at phone scale.
enum Quality { Q_POTATO = 0, Q_VERYLOW, Q_LOW, Q_MEDIUM, Q_HIGH, Q_ULTRA, N_QUALITY };
static const char* QUALITY_NAMES[N_QUALITY] = { "Potato", "Very Low", "Low", "Medium", "High", "Ultra" };
static const char* QUALITY_NOTES[N_QUALITY] = {
  "For the weakest phones. 40% resolution, flat shading, no shadows, no clouds, no traffic, 30 fps cap. Blurry, but it flies.",
  "For old phones. 50% resolution, no shadows, billboard clouds, 2 AI aircraft.",
  "For mainstream phones. 60% resolution, coarse shadows, quick clouds, light traffic.",
  "For fast phones. 75% resolution, shadows, layered clouds, full traffic, sea shimmer.",
  "For flagship phones. 100% resolution, shadows, storm clouds, contrails, birds, full detail.",
  "For gaming phones. 125% render scale and everything drawn further out — the PC feel. Needs a tank of a phone."
};
struct QualitySet {
  float scale; int shadows, clouds, weather_fx, traffic_n, terrain_lod, scenery, fps_cap, water, contrails, birds;
};
static const QualitySet QSET[N_QUALITY] = {
  {0.40f, 0, 0, 0,  0, 1, 0, 30, 0, 0, 0},
  {0.50f, 0, 1, 0,  2, 1, 0, 30, 0, 0, 0},
  {0.60f, 1, 1, 1,  4, 1, 1, 60, 1, 0, 0},
  {0.75f, 1, 1, 1,  6, 2, 1, 60, 1, 1, 0},
  {1.00f, 1, 2, 2,  8, 2, 2,  0, 2, 1, 1},
  {1.25f, 1, 2, 2, 12, 3, 2,  0, 2, 1, 1},
};

// ---------------------------------------------------------------- externals
// Aircraft the hangar downloads (FGAddon packages): registered at run
// time by the Java layer, which parses the package's -set.xml for the
// numbers and its .ac for the mesh. Spec values start from the Cessna's
// (a sane light aircraft) and take what the package says.
struct ExtAircraft {
  std::string name, blurb;
  AcSpec spec;                // a copy of the Cessna's, then overridden
  std::vector<float> mesh;    // pos/nrm/col, 36-byte stride, body frame
  bool has_mesh = false;
};
static std::vector<ExtAircraft> EXT_AIRCRAFT;
// acIndex >= 1000 selects external (acIndex - 1000)

// ---------------------------------------------------------------- world data
struct Airport { std::string ident, iata, name, city, country; int kind; double lat, lon; double elev_m; int rwys; double longest; int paved, lighted, sched; };
struct Navaid { std::string ident, name; char type; double lat, lon; };
struct Traffic { std::string callsign; double lat, lon, alt, hdg, kt; };
struct Metar { int ok; double wind_dir, wind_kt, gust_kt, vis_m, temp_c, dew_c, qnh; int low, mid, high; char raw[220]; };

// ---------------------------------------------------------------- plane
struct Plane {
  const AcSpec* spec = nullptr;
  int spec_index = 0;
  // ECEF state
  double lat = 0, lon = 0, alt = 0;
  Vec3 pos{0, R_EARTH + 300, 0}, vel{0, 0, 0};
  Vec3 front{1, 0, 0}, up{0, 1, 0};
  double p = 0, q = 0, r = 0;
  // controls
  double pitch_in = 0, roll_in = 0, yaw_in = 0, throttle = 0;
  int flap_notch = 0; double flaps = 0;
  int gear_down = 1; double gear_pos = 1;
  int brakes = 0, parking = 0, spoilers = 0, reverser = 0, boost = 0;
  int engine_on = 0; double n1 = 0;
  double trim = 0;
  // state
  double ias = 0, tas = 0, alpha = 0, beta = 0, vs = 0, g_load = 1, heading = 0, mach = 0;
  double fuel = 0, damage = 0, on_ground = 1, stall_warn = 0, overspeed = 0;
  double alt_agl = 0;
};

// ---------------------------------------------------------------- game
struct Game {
  Plane plane;
  Quality quality = Q_LOW;
  QualitySet qs = QSET[Q_LOW];
  double tod = 12.5;             // time of day hours
  Metar wx{};
  int nearest_apt = -1; double apt_dist = 0, apt_bearing = 0;
  std::vector<Airport> airports;
  std::vector<Navaid> navaids;
  std::vector<Traffic> traffic;
  int cam_mode = 0;               // 0 chase 1 cockpit 2 orbit 3 tower
  double cam_yaw = 0, cam_pitch = 0.25;
  int paused = 0, hud_on = 1;
  double t = 0;
  char msg[256]{}; double msg_t = 0;
  int frames = 0; double fps = 0;
  int vw = 0, vh = 0;
  double start_elev = 0;          // ground elevation at spawn
  std::mutex db_mutex;            // airports: loaded on a worker, read on the GL thread
  volatile int grid_built = 0;    // set when the nearest-grid matches the airports
};
static Game g;

// ---------------------------------------------------------------- AI traffic
// The multiplayer stand-in: the desktop's relays need servers; a phone
// carries AI aircraft instead — a circuit of airliners around the player
// at cruise altitudes, flying simple holds, respawned when they drift far.
// The quality preset's traffic_n sets how many.
static void update_traffic(double dt) {
  Plane& p = g.plane;
  int want = clampd(g.qs.traffic_n, 0, 12);
  while ((int)g.traffic.size() < want) {
    Traffic t;
    double ang = (double)(g.traffic.size() * 2.4);
    double d = 25000.0 + 18000.0 * ((g.traffic.size() * 7) % 5) / 4.0;
    t.lat = p.lat + cos(ang) * d / 111000.0;
    t.lon = p.lon + sin(ang) * d / (111000.0 * cos(p.lat * PI / 180.0));
    t.alt = 2400.0 + 2900.0 * ((g.traffic.size() * 11) % 4);
    t.hdg = fmod(340.0 + g.traffic.size() * 137.0, 360.0);
    t.kt = 240.0 + ((g.traffic.size() * 29) % 90);
    char cs[16];
    snprintf(cs, sizeof cs, "FBL%02d", (int)g.traffic.size() + 1);
    t.callsign = cs;
    g.traffic.push_back(t);
  }
  while ((int)g.traffic.size() > want) g.traffic.pop_back();
  for (auto& t : g.traffic) {
    // fly the heading, bank slowly around a wandered course
    t.hdg = fmod(t.hdg + sin(g.t * 0.02 + t.kt) * dt * 8.0, 360.0);
    double v = t.kt * KT;
    t.lat += cos(t.hdg * PI / 180.0) * v * dt / 111000.0;
    t.lon += sin(t.hdg * PI / 180.0) * v * dt / (111000.0 * cos(t.lat * PI / 180.0));
    t.alt += sin(g.t * 0.05 + t.kt) * dt * 90.0;
    // keep them near the player
    double d = hypot((t.lat - p.lat) * 111000.0, (t.lon - p.lon) * 111000.0 * cos(p.lat * PI / 180.0));
    if (d > 60000.0) {   // respawned opposite the player, coming the other way
      t.lat = p.lat - (t.lat - p.lat) * 0.9;
      t.lon = p.lon - (t.lon - p.lon) * 0.9;
      t.hdg = fmod(t.hdg + 180.0, 360.0);
    }
  }
}

// ---------------------------------------------------------------- atmosphere
static double air_density(double alt) {
  if (alt < 11000) return 1.225 * pow(1 - 6.5e-3 * alt / 288.15, 4.2561);
  return 0.3639 * exp(-(alt - 11000) / 6300.0);
}
static double air_pressure(double alt) {
  if (alt < 11000) return 101325 * pow(1 - 6.5e-3 * alt / 288.15, 5.2559);
  return 22632 * exp(-(alt - 11000) / 6300.0);
}
static double sound_speed(double alt) { return 340.29 * sqrt(air_density(alt) / 1.225); }

// ---------------------------------------------------------------- helpers
static Vec3 lla_to_ecef(double lat, double lon, double alt) {
  double la = lat * PI / 180, lo = lon * PI / 180, r = R_EARTH + alt;
  return Vec3{r * cos(la) * sin(lo), r * sin(la), r * cos(la) * cos(lo)};
}
static void ecef_to_lla(const Vec3& p, double& lat, double& lon) {
  lat = asin(clampd(p.y / p.len(), -1, 1)) * 180 / PI;
  lon = atan2(p.x, p.z) * 180 / PI;
}
static Vec3 up_at(double lat, double lon) { return lla_to_ecef(lat, lon, 0).norm(); }
static Vec3 east_at(double lat, double lon) {
  double lo = lon * PI / 180;
  return Vec3{cos(lo), 0, -sin(lo)}.norm();
}
static Vec3 north_at(double lat, double lon) {
  double la = lat * PI / 180, lo = lon * PI / 180;
  return Vec3{-sin(la) * sin(lo), cos(la), -sin(la) * cos(lo)}.norm();
}

// Terrain height (m): rolling plains + mountain belts, negative under the
// sea (the water surface itself; the renderer shades it blue by depth).
// The desktop's real-elevation tiles (terrain.rs) are replaced by this
// procedural field — the phone-friendly stand-in that still gives mountains,
// valleys and coastlines, with the airports flattened onto it.
static double terrain_height(double lat, double lon) {
  double x = lon * 111000.0 * cos(lat * PI / 180.0), y = lat * 111000.0;
  double h = 0, a = 600.0, f = 1.0 / 120000.0;
  for (int i = 0; i < 4; i++) {
    h += sin(x * f * 1.7 + i * 2.1) * cos(y * f * 1.3 + i * 1.7) * a;
    a *= 0.45; f *= 2.7;
  }
  double belt = fabs(sin((lat + 25.0 * sin(lon * 0.043)) * PI / 180.0 * 3.0 + 1.2));
  h += (1 - belt) * (1 - belt) * 2600.0;
  return h;
}

// what the wheels and the sea's surface sit on: the terrain, at sea level
// or above
// the height the loaded elevation tiles give (set by the renderer once the
// world's tiles arrive; before that the procedural field stands in)
static double (*g_height_hook)(double, double) = nullptr;
static double ground_height(double lat, double lon) {
  if (g_height_hook) return max(g_height_hook(lat, lon), 0.0);
  return max(terrain_height(lat, lon), 0.0);
}

// ---------------------------------------------------------------- flight
// Controls move the controls; the Spec aero table makes the forces. The
// desktop handling-gain model: authority ~ q/q_ref, damping by damp_v.
static void physics(Plane& p, double dt) {
  const AcSpec* s = p.spec;
  const EngineDef& e = s->engine;
  double rho = air_density(p.alt);
  Vec3 up = p.pos.norm();
  // air-relative velocity: the METAR wind in the local frame
  Vec3 east = east_at(p.lat, p.lon), north = north_at(p.lat, p.lon);
  double wd = g.wx.wind_dir * PI / 180.0, ws = g.wx.wind_kt * KT + g.wx.gust_kt * KT * 0.0;
  Vec3 wind = (east * sin(wd + PI) + north * cos(wd + PI)) * -ws;   // blowing FROM wind_dir
  Vec3 v_air = p.vel - wind;
  double V = v_air.len();
  double qbar = 0.5 * rho * V * V;
  double a_speed = sound_speed(p.alt);
  double mach = V / a_speed;

  // angles — the desktop's body-frame convention (plane.rs:
  // atan2(-vb.y, -vb.z)): nose above the velocity is a positive angle of
  // attack, velocity right of the nose a positive sideslip.
  // up x front is the aircraft's right (front x up points left).
  Vec3 fwd = p.front, upv = p.up, rightv = upv.cross(fwd);
  double alpha = 0, beta = 0;
  if (V > 2) {
    alpha = atan2(-v_air.dot(upv), v_air.dot(fwd));
    beta = asin(clampd(v_air.dot(rightv) / V, -1, 1));
  }
  p.alpha = alpha; p.beta = beta; p.mach = mach;

  // ---- engine thrust
  double thrust = 0;
  if (p.engine_on) {
    double lapse = air_density(p.alt) / 1.225;
    if (e.kind == 1) {          // turbofan
      double target = e.idle + (1 - e.idle) * p.throttle;
      double spool = target > p.n1 ? e.spool_up : e.spool_down;
      p.n1 = clampd(p.n1 + (target - p.n1) * clampd(spool * dt, 0, 1), 0, 1.05);
      double mlapse = clampd(1 - 0.74 * mach + 0.30 * mach * mach, 0.15, 1.8);
      thrust = e.n * e.thrust * (e.idle_thrust + (1 - e.idle_thrust) * p.n1 * p.n1) * mlapse * lapse;
      if (p.boost) thrust *= e.boost;
      if (p.reverser) thrust = -thrust * e.reverse * 0.55;
      double ff = s->fuel_flow[0] + (s->fuel_flow[1] + (s->fuel_flow[2] - s->fuel_flow[1]) * p.throttle) * p.throttle;
      p.fuel = max(0.0, p.fuel - ff * dt * (p.boost ? 1.8 : 1.0));
    } else if (e.kind == 0) {  // piston + fixed prop
      double power = e.power * p.throttle * pow(lapse, 0.7);
      thrust = clampd(power / max(0.32 * V, 8.0), 0, e.thrust * 1.05 * lapse);
      double ff = s->fuel_flow[0] + (s->fuel_flow[1] + (s->fuel_flow[2] - s->fuel_flow[1]) * p.throttle) * p.throttle;
      p.fuel = max(0.0, p.fuel - ff * dt);
      p.n1 = p.throttle;
    } else if (e.kind == 2) {  // X-15 motor
      double amb = air_pressure(p.alt);
      double tv = e.thrust_vac + amb * 0.35 * 0.0;  // sea-level ~ thrust_vac*(1 - p_amb/p_vac)
      tv = e.thrust_vac - amb * (e.thrust_vac / 101325.0) * 0.5;
      thrust = clampd(tv, 0, e.thrust_vac) * clampd(p.throttle, e.throttle_min, 1.0);
      p.fuel = max(0.0, p.fuel - s->fuel_flow[1] * p.throttle * dt);
    } else if (e.kind == 3) {  // Starship booster
      thrust = 73.5e6 * clampd(p.throttle, 0.4, 1.0) * (1 + p.alt / 1000.0 * 0.12);
      p.fuel = max(0.0, p.fuel - 3.4e6 * dt / 160.0 * p.throttle);
    } else {                    // H145 rotor
      double rotor = 47000.0 * p.throttle * lapse;   // N along mast
      thrust = rotor;
    }
    if (p.fuel <= 0) { p.fuel = 0; p.engine_on = 0; }
  } else {
    p.n1 = max(0.0, p.n1 - dt * 0.4);
  }

  // ---- aerodynamics
  double cl = s->cl0 + s->cl_a * alpha;
  double cl_flap = s->flap_cl * p.flaps;
  double stall_a = s->stall_alpha + s->stall_flap * p.flaps;
  double cl_stall = (s->cl0 + s->cl_a * stall_a);
  if (alpha > stall_a) {
    double over = (alpha - stall_a) / 0.25;
    cl = cl_stall / (1 + over * over);
    p.stall_warn = clampd(over, 0, 1);
  } else {
    p.stall_warn = alpha > stall_a - 0.05 ? 1 : 0;
  }
  double cl_tot = cl + cl_flap;
  double cd = s->cd0 + s->k_ind * cl_tot * cl_tot;
  if (mach > s->mcrit && s->mcrit > 0) cd += s->cd_wave * (mach - s->mcrit) * (mach - s->mcrit) * 8;
  cd += s->cd_gear * p.gear_pos;
  cd += (s->cd_flap[0] + s->cd_flap[1] * p.flaps) * p.flaps;
  cd += s->spoiler_cd * p.spoilers;
  double lift = cl_tot * qbar * s->wing_area;
  double drag = cd * qbar * s->wing_area;

  // forces in ECEF
  Vec3 F = p.front * thrust;
  Vec3 vdir = V > 0.5 ? v_air.norm() : p.front;
  // Aerodynamic lift stands perpendicular to the airflow, not to the body:
  // taken along the body's up it leans back with the nose and drags the
  // takeoff roll to a stop short of flying speed. Project the body up onto
  // the plane perpendicular to the airflow, in the body's own plane.
  Vec3 lift_dir = (upv - vdir * upv.dot(vdir));
  lift_dir = lift_dir.len() > 1e-9 ? lift_dir.norm() : upv;
  F = F + lift_dir * lift - vdir * drag;
  if (e.kind == 4) F = F + p.up * 0 - p.front * thrust * 0;  // rotor thrust already along front*0
  if (e.kind == 4) { F = F - p.front * thrust; F = F + p.up * thrust; }
  double m = s->mass + p.fuel;
  F = F + up * -1 * m * G0;

  // ---- rotation: handling gains (the desktop model)
  double auth = clampd(qbar / s->q_ref, 0.0, 3.0) * (s->cl_a / 5.0);
  // level-trim angle of attack (the desktop's alpha_level): hands-off, the
  // pitch term flies the wing back to the angle of attack that carries the
  // weight at the current speed, not a fixed one
  double alpha_level = clampd(
      (m * G0 / max(qbar * s->wing_area, 1.0) - s->cl0 - cl_flap) / s->cl_a, -0.05, s->alpha_trim);
  double roll_rate = p.roll_in * 2.2 * auth;                              // right positive
  double pitch_rate = (p.pitch_in * 1.1 + (alpha_level - alpha) * 0.55) * auth;  // nose up positive
  double yaw_rate = (p.yaw_in * 0.7 + beta * 0.45) * auth;                 // right positive, weathervane into the slip
  double damp = clampd(3.0 * dt, 0, 1);
  // Body rates about the (front, up, right) axes: a positive turn about the
  // front axis rolls left, about the up axis yaws right, and about the right
  // axis pitches down — so the pilot-positive rates above come in with the
  // signs that make the plane answer the stick the way a pilot expects.
  p.p += (-roll_rate - p.p) * damp;
  p.q += (yaw_rate - p.q) * damp;
  p.r += (-pitch_rate - p.r) * damp;
  if (e.kind == 4) {  // helicopter: cyclic rates slower, yaw from pedals
    p.p += (-p.roll_in * 0.9 - p.p) * damp;
    p.q += (p.yaw_in * 1.1 - p.q) * damp;
    p.r += (-p.pitch_in * 0.7 - p.r) * damp;
  }

  // integrate attitude about body axes; on the ground, nose-up rotation
  // pitches the body about the wheels (physics of rotating for takeoff)
  double ground_pitch = 0;
  double agl_now = p.pos.len() - (R_EARTH + ground_height(p.lat, p.lon));
  if (p.on_ground && agl_now < 3.0 && V > 8.0) {
    ground_pitch = p.pitch_in * clampd(V / 30.0, 0.2, 1.0) * 0.55;
  }
  Vec3 w = p.front * p.p + p.up * p.q + rightv * (p.r - ground_pitch);
  Vec3 nf = (fwd + w.cross(fwd) * dt).norm();
  Vec3 nu = (upv + w.cross(upv) * dt).norm();
  // On the wheels the undercarriage holds the body's pitch attitude near
  // level, whatever asked it to rotate (stick, trim or rotation lift):
  // past ~10 degrees nose-up the tail strikes the runway, past a few
  // degrees nose-down the nose gear digs in. Clamp the attitude itself.
  if (p.on_ground && agl_now < 3.0) {
    double att = asin(clampd(nf.dot(up), -1.0, 1.0));
    if (att > 0.17 || att < -0.05) {
      double target = att > 0.17 ? 0.17 : -0.05;
      double d = att - target;
      Vec3 body_right = nu.cross(nf).norm();
      nf = (nf + body_right.cross(nf) * d).norm();
      nu = (nu + body_right.cross(nu) * d).norm();
    }
  }
  Vec3 nr = nf.cross(nu);
  p.front = nf; p.up = nr.cross(nf);

  // integrate
  Vec3 acc = F * (1.0 / m);
  p.vel = p.vel + acc * dt;
  p.pos = p.pos + p.vel * dt;

  // derived
  Vec3 nup = p.pos.norm();
  p.alt = p.pos.len() - R_EARTH;
  p.tas = V;
  p.ias = sqrt(2 * qbar / 1.225);
  p.vs = p.vel.dot(nup);
  ecef_to_lla(p.pos, p.lat, p.lon);
  Vec3 east2 = east_at(p.lat, p.lon), north2 = north_at(p.lat, p.lon);
  double hdg = atan2(p.front.dot(east2), p.front.dot(north2)) * 180 / PI;
  p.heading = fmod(hdg + 360, 360);
  p.g_load = clampd(1.0 + acc.dot(p.up) / G0, -4, 14);
  p.overspeed = p.ias > s->vne ? 1 : 0;

  // ---- ground contact
  double ground = R_EARTH + ground_height(p.lat, p.lon);
  double agl = p.pos.len() - ground;
  p.alt_agl = agl;
  double gear_h = p.gear_down ? 1.6 : 0.5;
  if (agl < gear_h + s->span * 0.12) {
    // wheels on the ground: hold wheel height while not lifting; the pin
    // lets go by itself once lift makes the vertical velocity positive
    double rest_h = ground + gear_h + s->span * 0.12;
    if (p.vel.dot(nup) < 0.5) {
      p.pos = p.pos.norm() * rest_h;
      double sink = -p.vel.dot(nup);
      p.vel = p.vel - nup * p.vel.dot(nup);
      if (sink > 4.0) p.damage += (sink - 4.0) * 0.08;
      // rolling friction + brakes: a constant deceleration (mu * g), the
      // rolling resistance of the wheels — not a share of the speed, which
      // would grow with the roll speed and cap it artificially
      double mu = (p.brakes || p.parking) ? 0.45 : 0.02;
      double roll = mu * G0 * dt;
      if (p.vel.len() > 0.2) p.vel = p.vel - p.vel.norm() * min(roll, p.vel.len());
    }
    p.on_ground = 1;
  } else {
    p.on_ground = 0;
  }


  // damage: over-g and overspeed
  if (fabs(p.g_load) > s->g_break) p.damage += (fabs(p.g_load) - s->g_break) * dt * 0.15;
  if (p.ias > s->flutter_v * 1.2) p.damage += (p.ias - s->flutter_v * 1.2) * dt * 0.01;
  p.damage = clampd(p.damage, 0, 1);
}

// ---------------------------------------------------------------- aircraft geometry (for the camera & culling)
static double plane_halfspan(const Plane& p) { return p.spec->span; }

// ---------------------------------------------------------------- airports db
// Loaded by the Java layer from assets (airports.tsv.gz) and pushed in
// through the JNI bulk call; the nearest search runs in C++ each few frames.
static void find_nearest() {
  if (g.airports.empty()) return;
  const Plane& p = g.plane;
  int best = -1; double bd = 1e18;
  // coarse grid over the airports (rebuilt after a bulk load resets grid_built)
  static std::unordered_map<int64_t, std::vector<int>> grid;
  if (!g.grid_built) {
    grid.clear();
    for (size_t i = 0; i < g.airports.size(); i++) {
      int64_t key = (int64_t)floor(g.airports[i].lat) * 100000 + (int64_t)floor(g.airports[i].lon);
      grid[key].push_back((int)i);
    }
    g.grid_built = 1;
  }
  double lat = p.lat, lon = p.lon;
  for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
    int64_t key = (int64_t)floor(lat + dy) * 100000 + (int64_t)floor(lon + dx);
    auto it = grid.find(key);
    if (it == grid.end()) continue;
    for (int i : it->second) {
      const Airport& a = g.airports[i];
      double d = hypot((a.lat - lat) * 111000, (a.lon - lon) * 111000 * cos(lat * PI / 180));
      if (d < bd) { bd = d; best = i; }
    }
  }
  if (best >= 0) {
    g.nearest_apt = best;
    g.apt_dist = bd;
    const Airport& a = g.airports[best];
    double brg = atan2((a.lon - lon) * 111000 * cos(lat * PI / 180), (a.lat - lat) * 111000) * 180 / PI;
    g.apt_bearing = fmod(brg + 360, 360);
  }
}

}  // namespace fable
