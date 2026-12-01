// The rain wallpaper scene: weather presets, transitions, lightning, mouse
// parallax and the sokol_gfx renderer. Platform code owns the window, the
// graphics device and the frame pacing, and calls into this.
#pragma once
#include <stdbool.h>
#include "sokol_gfx.h"

typedef enum weather_id {
    WEATHER_SUNNY = 0,
    WEATHER_DRIZZLE,   // 小雨
    WEATHER_RAIN,      // 大雨
    WEATHER_STORM,     // 暴雨 (lightning)
    WEATHER_COUNT
} weather_id;

typedef struct scene_config {
    const char* asset_dir;        // folder holding the PNG textures
    int width, height;            // drawable size in device pixels
    float dpi_scale;              // device pixels per logical pixel
    bool half_res_water;          // render the drop layers at half resolution
    weather_id weather;
    bool water_flip_y;            // true on GL (render targets are bottom-up)
    sg_pixel_format color_format; // swapchain format
    unsigned long long seed;
} scene_config;

bool scene_init(const scene_config* cfg);
void scene_shutdown(void);
void scene_resize(int width, int height, float dpi_scale);
void scene_set_weather(weather_id w);
weather_id scene_weather(void);
void scene_set_half_res(bool half_res);
// Cursor relative to the wallpaper, -1..1 on both axes.
void scene_set_cursor(float nx, float ny);
// Advance by dt seconds. Returns true if a new frame should be drawn.
bool scene_update(double dt);
void scene_render(const sg_swapchain* swapchain);
// Number of live drops (for stats).
int scene_drop_count(void);
