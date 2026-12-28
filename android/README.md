# FableFlight Mobile

**An open-world flight simulator of the real Earth, rebuilt in Java + C++ for Android.**

This is the mobile port of [FableFlight](https://github.com/FableFlightTeam/FableFlight)
(the open-source Rust flight simulator), with the language changed from Rust to
Java (UI, menus, HUD, touch controls, TTS, weather) and C++ (flight physics,
world, GLES3 renderer) so it runs on the weakest phones — no feature dropped,
nothing removed: everything the desktop game has either came over as it was,
or was replaced by the phone-friendly service that does the same job.

## What came over

| Desktop (Rust) | Mobile (Java + C++) |
| --- | --- |
| 19 built-in aircraft, real Spec tables | The same 19, the same tables — `src/aircraft/*/mod.rs` extracted verbatim into `android/jni/aircraft_data.hpp` |
| The aircraft picker's stills | The same pictures, shipped in the APK (`assets/aircraft/*.png`) |
| Whole-aircraft flight model (`plane.rs`, `aero.rs`) | The same model: lift/drag from the Spec aero table, handling-gain rates, stall, over-g damage, gear, flaps, spoilers, reversers, afterburner |
| Every airport on Earth (`airports.tsv.gz`, OurAirports) | The same database, shipped in the APK and loaded at spawn |
| The moving map | A north-up moving map over the same database, pinch to zoom (MAP on the action bar) |
| Live weather (METAR from aviationweather.gov) | The same feed, fetched by Java and pushed to the engine |
| ATC voices (Kokoro ONNX) — cannot run on a phone | Android TTS speaks the same calls |
| Engine, wind and warning sounds | Synthesised from the live flight state, per engine kind (piston buzz, fan whine, rocket roar, rotor chop) |
| egui menus and HUD | Java views: same structure, same English text |
| wgpu renderer (Vulkan/DX12, ray queries) | GLES3 renderer: sky dome, sun, terrain rings, depth-shaded water, clouds, runway pads at the airports, per-type aircraft silhouettes with liveries |
| OpenXR VR | Phone gyro camera (no headset needed) |
| Multiplayer relays | Not carried over: the AI traffic stands in offline |
| The hangar's FGAddon downloads | The same catalogue and packages, downloaded over the phone's network, unpacked and flown with our flight model at the package's own numbers, drawn with its own .ac mesh |
| The streamed world (Esri imagery + AWS terrain) | The same two feeds, fetched and cached by Java, drawn textured by the engine |

The whole scene is drawn in a **local tangent frame centred on the aircraft**
(camera-relative): ECEF coordinates are six-million-metre doubles whose last
float bits are half-metre steps, so vertices drawn directly jitter — in the
local frame every coordinate the GPU sees is exact, the terrain grid is
dense near the aircraft (250 m cells within 4 km) and coarse far out (4 km
cells to the horizon), the land is slope-shaded from the mesh's own
derivatives (mountains fold with the sun), the sea carries the sun's glint,
and the runway pad has threshold bars and centreline dashes.

The aircraft are drawn per type: a fuselage with a proper nose cone and
tail cone, the cockpit's dark windows band, swept tapered wings with
dihedral and winglets, the fin(s) in the airline's accent, engine pods on
pylons with dark intakes, the C-130's four-blade props, the H145's
five-blade rotor and Fenestron, and the landing gear — which folds away
with the gear lever. The touch controls are a virtual stick (lower left,
with its knob drawn), a throttle strip (lower right, with its fill), a
camera drag (the top of the screen orbits the chase camera) and the action
bar (engine, gear, flaps, brakes, boost, camera, map, pause).

## The quality picker

On first launch the game asks how strong your phone is — six levels, each a
full settings profile (resolution scale, shadows, clouds, traffic, terrain
LOD, fps cap), from **Potato** (a phone that can barely run a browser: 40%
resolution, no shadows, no clouds, 30 fps) to **Ultra** (a gaming phone that
gives the PC feel: 125% render scale, everything on and drawn further out).
Change it any time — the levels live in `android/jni/fable_engine.hpp`
(`QSET`), mirroring the desktop presets.

## Building the APK

```bash
cd android
./build.sh          # needs: Android SDK (platform 34, build-tools 35.0.1),
                    # NDK 27, JDK 17+
```

The toolchain can live anywhere — pass `SDK`, `NDK` and `JDK` through the
environment (for example `SDK=/opt/android-sdk JDK=/opt/jdk17 ./build.sh`);
with nothing set, the historical defaults are used. The script compiles the
C++ engine with the NDK, the Java layer with javac, dexes with d8, packages
with aapt2 and signs with apksigner — the same pipeline Gradle would run,
without Gradle. Output: `android/FableFlight.apk`.

Signing uses `android/release.keystore`, which ships in the repository, so
every build of the game — this machine or any other — signs with the same key
and installs over an existing copy without an uninstall.

## Device support

The APK ships four ABIs — arm64-v8a, armeabi-v7a, x86_64 and x86 — so every
phone and every Android emulator finds a library to load. Each library is
linked with `-Wl,-z,max-page-size=16384` and the manifest sets
`android:extractNativeLibs="true"`: the native engine loads on 4 KB-page and
16 KB-page (Android 15+) devices alike, which is what keeps the game off the
old "engine unavailable" black screen. The C++ runtime is linked statically
into the engine (`-static-libstdc++`), so the library carries no dependency
the APK does not itself ship — not even `libc++_shared.so`. The EGL surface
is chosen by a best-fit picker instead of an exact 8/8/8 + depth-24 request,
so phones with unusual framebuffer layouts still get a surface.

## Layout

```
android/
  app/src/main/java/com/fableflight/mobile/   # MainActivity, GlBridge (JNI)
  app/src/main/assets/airports.tsv.gz         # the desktop game's airport database
  jni/                                        # the C++ engine
    fable_engine.hpp      # state, quality presets, flight physics, world data
    fable_render.cpp      # GLES3 renderer + JNI bridge
    aircraft_data.hpp     # generated from src/aircraft/*/mod.rs (19 aircraft)
```

The Rust desktop game this port carries over remains the reference: `src/`,
`assets/`, `docs/` are untouched. The port rewrites nothing it could reuse:
every number in `aircraft_data.hpp` is read out of the desktop source, not
retyped.

## The aircraft

Eleven of the nineteen fly as the desktop game's own 3D models, verbatim:
the `assets/*.bin.gz` meshes (a320, a350, b2, concorde, f22, f4, fa18,
g650, sr71, starship, x15 — 66 MB uncompressed, shipped in the APK's
`assets/models/`), parsed by the same FFAC reader the desktop uses and
concatenated piece by piece into the engine's mesh. The rest keep the
procedural silhouette the port draws.

## Roadmap

- Runway geometry at the airports (the data is already in the database)
- AI traffic from the same routes the desktop relays fly
- Hangar downloads (FGAddon catalog) over the phone's network
- Multiplayer: the relay protocol is plain JSON over HTTPS (`relay/`), a phone
  can speak it — needs a mobile-friendly session UI first
