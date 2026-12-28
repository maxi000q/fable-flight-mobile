#include <cstddef>
#pragma once
// Host stub for the Android AssetManager: a no-op for the headless checks.
struct AAssetManager;
struct AAsset;
enum { AASSET_MODE_BUFFER = 3 };
static inline AAsset* AAssetManager_open(AAssetManager*, const char*, int) { return nullptr; }
static inline const void* AAsset_getBuffer(AAsset*) { return nullptr; }
static inline size_t AAsset_getLength(AAsset*) { return 0; }
static inline void AAsset_close(AAsset*) { }
