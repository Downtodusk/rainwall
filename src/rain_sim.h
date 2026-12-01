// Raindrop simulation: a C port of raindrops.js from Codrops' RainEffect
// (Lucas Bebber), as shipped in the Wallpaper Engine web wallpaper.
// Pure CPU code, no graphics API. It produces lists of sprite instances that
// the renderer draws into two "water map" render targets.
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct rain_options {
    bool  raining;
    float minR, maxR;
    float rainChance, rainLimit;
    float dropletsRate;
    float dropletsSize[2];
    float trailRate;
    float trailScaleRange[2];
    float collisionRadiusIncrease;
    float maxDrops;
    float dropletsCleaningRadiusMultiplier;
    float globalTimeScale;
    bool  autoShrink;
    float spawnArea[2];
    float collisionRadius;
    float dropFallMultiplier;
    float collisionBoostMultiplier;
    float collisionBoost;
} rain_options;

// One sprite instance, in device pixels (y down). `param` is the drop depth
// (blue channel) for drop sprites, or an alpha value for solid erase quads.
typedef struct rain_instance {
    float x, y, w, h;
    float param;
} rain_instance;

// Droplet-layer work produced by one simulation step: first add droplets,
// then erase the areas swept by moving drops.
typedef struct rain_segment {
    int add_start, add_count;
    int clear_start, clear_count;
} rain_segment;

typedef struct rain_drop {
    float x, y, r;
    float spreadX, spreadY;
    float momentum, momentumX;
    float lastSpawn, nextSpawn;
    float shrink;
    float pendingShrinkMs;  // < 0: none (emulates clearDrops' setTimeout)
    float pendingShrink;
    uint32_t id, parent;    // parent == 0: none
    bool isNew, killed;
} rain_drop;

#define RAIN_MAX_SEGMENTS 8

typedef struct rain_sim {
    rain_options o;
    float width, height;   // device pixels
    float scale;           // device pixels per logical pixel
    uint64_t rng;
    uint32_t next_id;

    rain_drop* drops; int drop_count; int drop_cap;
    rain_drop* next;  int next_count; int next_cap;

    float dropletsCounter;
    float textureCleaningIterations;

    // Output of the steps since the last rain_sim_consume().
    float fade_keep;  // droplet layer multiplier (1 = no fade)
    rain_instance* droplet_inst; int droplet_count; int droplet_cap;
    rain_segment segs[RAIN_MAX_SEGMENTS]; int seg_count;
    // Drop sprites from the most recent step that asked for drawing.
    rain_instance* drop_inst; int drop_inst_count; int drop_inst_cap;
} rain_sim;

void rain_sim_init(rain_sim* s, float width_px, float height_px, float scale, uint64_t seed);
void rain_sim_free(rain_sim* s);
void rain_sim_set_options(rain_sim* s, const rain_options* o);
// Weather change: existing drops shrink away, droplets fade out.
void rain_sim_clear_drops(rain_sim* s);
// One update of the original code at 60 Hz (t = 1). dt_ms drives timers.
void rain_sim_step(rain_sim* s, float t, float dt_ms, bool emit_drops);
// Called after the renderer has drawn the droplet-layer work.
void rain_sim_consume(rain_sim* s);
// True when nothing will change anymore without input (no rain, no drops).
bool rain_sim_idle(const rain_sim* s);
