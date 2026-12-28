// test_mesh.cpp — headless check of the renderer's geometry: every one of
// the 19 aircraft must build a mesh of finite vertices with the size of a
// real silhouette (fuselage, wings, tails — not a box), and the frame path
// must run — terrain, water, clouds, camera orbit — without a NaN in the
// flight state. The GL entry points are the hoststub no-ops; the mesh
// floats pass through glstub_on_upload.
#include <cstdio>
#include <cmath>
#include <vector>
#include <algorithm>

#define JNIEXPORT
#define JNICALL

#include "fable_render.cpp"

static std::vector<float> uploaded;
void glstub_on_upload(const void* data, long bytes) {
  uploaded.assign((const float*)data, (const float*)data + bytes / 4);
}

int main() {
  using namespace fable;
  int fails = 0;

  // ---- every aircraft's mesh: built, finite, the size of a silhouette
  for (int i = 0; i < N_AIRCRAFT; i++) {
    uploaded.clear();
    if (!Java_com_fableflight_mobile_GlBridge_nativeInit(nullptr, nullptr, i)) {
      printf("%-10s FAIL: nativeInit refused\n", AIRCRAFT[i].id);
      fails++;
      continue;
    }
    size_t tris = uploaded.size() / 9;   // 3 vertices of 9 floats each
    bool finite = std::all_of(uploaded.begin(), uploaded.end(),
                              [](float f) { return std::isfinite(f); });
    printf("%-10s mesh: %5zu triangles, %s\n", AIRCRAFT[i].id, tris,
           finite ? "finite" : "NaN!");
    if (tris < 100 || !finite) fails++;
  }

  // ---- the frame path: spawn, quality High (clouds and traffic on), 10 s
  // of frames, the camera dragged around — terrain, water, clouds, the AI
  // traffic and the uniforms all run
  Java_com_fableflight_mobile_GlBridge_nativeSetQuality(nullptr, nullptr, 4);
  Java_com_fableflight_mobile_GlBridge_nativeSpawnAt(nullptr, nullptr, 37.6188, -122.3709, 70.0, 2.0);
  Java_com_fableflight_mobile_GlBridge_nativeResize(nullptr, nullptr, 800, 600);
  g.plane.engine_on = 1;
  g.plane.throttle = 0.8;
  for (int k = 0; k < 600; k++) {
    if (k == 300) Java_com_fableflight_mobile_GlBridge_nativeSetCam(nullptr, nullptr, 1.1, 0.4);
    Java_com_fableflight_mobile_GlBridge_nativeRender(nullptr, nullptr, 1.0 / 60.0);
  }
  // the AI traffic must have been laid out, flying and finite
  if (g.traffic.empty() || g.traffic.size() != 8) {   // High preset flies 8
    printf("FAIL: AI traffic %zu (want 8)\n", g.traffic.size());
    fails++;
  }
  for (const Traffic& t : g.traffic) {
    if (!std::isfinite(t.lat + t.lon + t.alt + t.hdg + t.kt) || t.lat > 90 || t.lat < -90
        || t.lon > 180 || t.lon < -180) {
      printf("FAIL: traffic %s is not on the planet\n", t.callsign.c_str());
      fails++;
      break;
    }
  }
  double state = g.plane.pos.x + g.plane.pos.y + g.plane.pos.z + g.plane.alt
                 + g.plane.ias + g.plane.heading + g.plane.g_load;
  printf("after 10 s of frames: ias=%.1f kt, %s\n", g.plane.ias / KT,
         std::isfinite(state) ? "state finite" : "STATE NaN!");
  if (!std::isfinite(state)) fails++;

  // ---- the sea is negative terrain: the water must sit below the land
  double sea = terrain_height(0.0, -140.0), land = terrain_height(40.0, 0.0);
  printf("terrain: land=%.0f m, sea=%.0f m\n", land, sea);
  if (sea >= 0.0 || land < 0.0) { printf("FAIL: the sea is not below the land\n"); fails++; }

  printf(fails ? "FAIL (%d)\n" : "PASS\n", fails);
  return fails ? 1 : 0;
}
