// test_flight.cpp — headless check of the mobile flight model, the same idea
// as the desktop's plane.rs tests: spawn a Cessna on the "runway", full
// throttle, rotate, and see the numbers come out sane. Run on the host
// (x86_64) with a stub for the GL entry points.
#include "fable_engine.hpp"
#include <cstdio>
#include <cmath>

namespace fable {
// The renderer is stubbed out for the host build: physics only.
}

int main() {
  using namespace fable;
  g.plane.spec = &AIRCRAFT[0];     // Cessna 172RG
  g.plane.spec_index = 0;
  g.plane.fuel = g.plane.spec->fuel_kg;
  g.plane.gear_down = 1; g.plane.gear_pos = 1;
  g.plane.engine_on = 1;
  g.plane.throttle = 1.0;
  // on the runway, wheels on the ground (the game's spawnAt), not dropped
  double th = terrain_height(37.6188, -122.3709);
  g.plane.pos = lla_to_ecef(37.6188, -122.3709, th + 2.8);
  g.plane.front = north_at(37.6188, -122.3709);
  g.plane.up = g.plane.pos.norm();
  g.plane.on_ground = 1;
  g.plane.vel = g.plane.front * 0;

  double dt = 1.0 / 60.0;
  // ground roll, then the rotation: full throttle, pull at 10 s
  for (int i = 0; i < 3600; i++) {
    physics(g.plane, dt);
    if (i % 300 == 0) {
      printf("t=%3ds ias=%6.1f kt alt=%7.1f m agl=%6.1f on_ground=%d v=%5.1f m/s n1=%.2f\n",
        i / 60, g.plane.ias / 0.5144444, g.plane.alt, g.plane.alt_agl,
        (int)g.plane.on_ground, g.plane.vel.len(), g.plane.n1);
    }
    // pull up a little after 10 s of roll
    if (i > 600) g.plane.pitch_in = 0.8;
  }
  printf("final: ias=%.1f kt alt=%.1f m agl=%.1f on_ground=%d\n",
    g.plane.ias / 0.5144444, g.plane.alt, g.plane.alt_agl, (int)g.plane.on_ground);
  if (g.plane.on_ground || g.plane.alt_agl < 5.0) {
    printf("FAIL: the Cessna never left the ground — check the takeoff path\n");
    return 1;
  }
  printf("PASS: airborne after the takeoff roll\n");
  return 0;
}
