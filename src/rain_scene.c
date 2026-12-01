#include "rain_scene.h"
#include "rain_sim.h"
#include "shaders.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_NO_STDIO_FAILURE_STRINGS
#ifdef _WIN32
#define STBI_WINDOWS_UTF8
#endif
#include "stb_image.h"

// ------------------------------------------------------------- presets ---
// Values from the WE wallpaper's index.min.js: the Raindrops defaults, the
// init options, and each weather entry merged over the default weather.
static const rain_options BASE_OPTIONS = {
    .raining = true,
    .minR = 20, .maxR = 50,
    .rainChance = 0.35f, .rainLimit = 6,
    .dropletsRate = 50, .dropletsSize = {3, 5.5f},
    .trailRate = 1, .trailScaleRange = {0.25f, 0.35f},
    .collisionRadiusIncrease = 0.0002f,
    .maxDrops = 900,
    .dropletsCleaningRadiusMultiplier = 0.28f,
    .globalTimeScale = 1,
    .autoShrink = true,
    .spawnArea = {-0.1f, 0.95f},
    .collisionRadius = 0.45f,
    .dropFallMultiplier = 1,
    .collisionBoostMultiplier = 0.05f,
    .collisionBoost = 1,
};

enum { TS_SUN, TS_DRIZZLE, TS_RAIN, TS_LIGHTNING, TS_COUNT };

typedef struct weather_preset {
    rain_options o;
    int texture_set;
    float flash_chance;
} weather_preset;

static weather_preset PRESETS[WEATHER_COUNT];

static void init_presets(void) {
    weather_preset* p;

    p = &PRESETS[WEATHER_SUNNY];
    p->o = BASE_OPTIONS;
    p->o.rainChance = 0; p->o.rainLimit = 0; p->o.raining = false;
    p->texture_set = TS_SUN;

    p = &PRESETS[WEATHER_DRIZZLE];
    p->o = BASE_OPTIONS;
    p->o.minR = 10; p->o.maxR = 40;
    p->o.rainChance = 0.15f; p->o.rainLimit = 2;
    p->o.dropletsRate = 10; p->o.dropletsSize[0] = 3.5f; p->o.dropletsSize[1] = 6;
    p->texture_set = TS_DRIZZLE;

    p = &PRESETS[WEATHER_RAIN];
    p->o = BASE_OPTIONS;
    p->texture_set = TS_RAIN;

    p = &PRESETS[WEATHER_STORM];
    p->o = BASE_OPTIONS;
    p->o.maxR = 55;
    p->o.rainChance = 0.4f;
    p->o.dropletsRate = 80;
    p->o.trailRate = 2.5f; p->o.trailScaleRange[0] = 0.25f; p->o.trailScaleRange[1] = 0.4f;
    p->texture_set = TS_RAIN;
    p->flash_chance = 0.1f;
}

static const char* TEXTURE_FILES[TS_COUNT][2] = {  // fg, bg
    { "texture-sun-fg.png",             "texture-sun-bg.png" },
    { "texture-drizzle-fg.png",         "texture-drizzle-bg.png" },
    { "texture-rain-fg.png",            "texture-rain-bg.png" },
    { "texture-storm-lightning-fg.png", "texture-storm-lightning-bg.png" },
};
// The original draws every fg into a 96x64 canvas and every bg into 384x256.
#define FG_W 96
#define FG_H 64
#define BG_W 384
#define BG_H 256
#define SPRITE_SIZE 64   // drop sprites are pre-rendered at 64x64

// --------------------------------------------------------------- state ---
typedef struct tween {
    bool active;
    float from, to, value, t, dur;
    int ease;  // 0 = quad out (TweenLite default), 1 = quint out
} tween;

static struct {
    bool ok;
    scene_config cfg;
    rain_sim sim;
    weather_id weather;
    uint64_t rng;

    // textures
    sg_image tex_img[TS_COUNT][2];
    sg_view tex_view[TS_COUNT][2];
    sg_image sprite_img[2];   // drop color, drop alpha
    sg_view sprite_view[2];
    sg_sampler smp;

    // weather crossfade, lightning, parallax
    int set_a, set_b;
    tween blend;
    tween flash;
    float flash_steps[12][2]; int flash_step_count, flash_step;
    double flash_timer;
    tween par_x, par_y;
    float cursor_x, cursor_y;

    double sim_accum;
    bool dirty;

    // gpu objects
    sg_shader sh_sprite, sh_comp;
    sg_pipeline pip_over, pip_erase, pip_comp;
    sg_buffer quad;
    sg_buffer inst; int inst_cap;
    sg_image rt_img[2];             // 0 = drops, 1 = droplets
    sg_view rt_att[2], rt_tex[2];
    int rt_w, rt_h;
    bool droplets_need_clear;

    rain_instance* scratch; int scratch_cap;
} S;

// ------------------------------------------------------------- helpers ---
static float rng01(void) {
    uint64_t x = S.rng;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    S.rng = x;
    return (float)((x * 0x2545F4914F6CDD1DULL) >> 40) * (1.0f / 16777216.0f);
}

static float ease(int kind, float k) {
    if (k >= 1) return 1;
    float u = 1 - k;
    if (kind == 1) return 1 - u * u * u * u * u;
    return 1 - u * u;
}

static void tween_start(tween* tw, float to, float dur, int kind) {
    tw->from = tw->value;
    tw->to = to;
    tw->t = 0;
    tw->dur = dur;
    tw->ease = kind;
    tw->active = true;
}

// returns true when the tween just finished
static bool tween_update(tween* tw, float dt) {
    if (!tw->active) return false;
    tw->t += dt;
    float k = tw->dur > 0 ? tw->t / tw->dur : 1;
    tw->value = tw->from + (tw->to - tw->from) * ease(tw->ease, k);
    if (k >= 1) { tw->value = tw->to; tw->active = false; return true; }
    return false;
}

// Box-filter downscale (RGBA8) by integer factors, to mimic canvas drawImage.
static unsigned char* downscale(const unsigned char* src, int w, int h, int nw, int nh) {
    unsigned char* dst = malloc((size_t)nw * nh * 4);
    if (!dst) return NULL;
    int fx = w / nw, fy = h / nh;
    for (int y = 0; y < nh; y++)
        for (int x = 0; x < nw; x++)
            for (int c = 0; c < 4; c++) {
                int sum = 0;
                for (int j = 0; j < fy; j++)
                    for (int i = 0; i < fx; i++)
                        sum += src[((y * fy + j) * w + (x * fx + i)) * 4 + c];
                dst[(y * nw + x) * 4 + c] = (unsigned char)((sum + fx * fy / 2) / (fx * fy));
            }
    return dst;
}

static bool load_texture(const char* name, int want_w, int want_h, sg_image* img, sg_view* view) {
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", S.cfg.asset_dir, name);
    int w, h, n;
    unsigned char* px = stbi_load(path, &w, &h, &n, 4);
    if (!px) { fprintf(stderr, "rain: cannot load %s\n", path); return false; }
    unsigned char* use = px;
    if (want_w > 0 && (w != want_w || h != want_h)) {
        if (w % want_w || h % want_h) { fprintf(stderr, "rain: %s has unexpected size %dx%d\n", path, w, h); stbi_image_free(px); return false; }
        use = downscale(px, w, h, want_w, want_h);
        w = want_w; h = want_h;
    }
    sg_image_desc d = {0};
    d.width = w; d.height = h;
    d.pixel_format = SG_PIXELFORMAT_RGBA8;
    d.data.ptr = use;
    d.data.size = (size_t)w * h * 4;
    d.label = name;
    *img = sg_make_image(&d);
    sg_view_desc vd = {0};
    vd.texture.image = *img;
    *view = sg_make_view(&vd);
    if (use != px) free(use);
    stbi_image_free(px);
    return sg_query_image_state(*img) == SG_RESOURCESTATE_VALID;
}

static void destroy_targets(void) {
    for (int i = 0; i < 2; i++) {
        if (S.rt_att[i].id) sg_destroy_view(S.rt_att[i]);
        if (S.rt_tex[i].id) sg_destroy_view(S.rt_tex[i]);
        if (S.rt_img[i].id) sg_destroy_image(S.rt_img[i]);
        S.rt_att[i].id = S.rt_tex[i].id = S.rt_img[i].id = 0;
    }
    S.rt_w = S.rt_h = 0;
}

static void ensure_targets(void) {
    int div = S.cfg.half_res_water ? 2 : 1;
    int w = (S.cfg.width + div - 1) / div, h = (S.cfg.height + div - 1) / div;
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (w == S.rt_w && h == S.rt_h && S.rt_img[0].id) return;
    destroy_targets();
    for (int i = 0; i < 2; i++) {
        sg_image_desc d = {0};
        d.usage.color_attachment = true;
        d.width = w; d.height = h;
        d.pixel_format = SG_PIXELFORMAT_RGBA8;
        d.sample_count = 1;
        d.label = i == 0 ? "water-drops" : "water-droplets";
        S.rt_img[i] = sg_make_image(&d);
        sg_view_desc a = {0};
        a.color_attachment.image = S.rt_img[i];
        S.rt_att[i] = sg_make_view(&a);
        sg_view_desc t = {0};
        t.texture.image = S.rt_img[i];
        S.rt_tex[i] = sg_make_view(&t);
    }
    S.rt_w = w; S.rt_h = h;
    S.droplets_need_clear = true;
}

static sg_pipeline make_sprite_pipeline(bool erase) {
    sg_pipeline_desc d = {0};
    d.shader = S.sh_sprite;
    d.layout.buffers[0].stride = 2 * sizeof(float);
    d.layout.buffers[1].stride = sizeof(rain_instance);
    d.layout.buffers[1].step_func = SG_VERTEXSTEP_PER_INSTANCE;
    d.layout.attrs[0].buffer_index = 0; d.layout.attrs[0].offset = 0;  d.layout.attrs[0].format = SG_VERTEXFORMAT_FLOAT2;
    d.layout.attrs[1].buffer_index = 1; d.layout.attrs[1].offset = 0;  d.layout.attrs[1].format = SG_VERTEXFORMAT_FLOAT4;
    d.layout.attrs[2].buffer_index = 1; d.layout.attrs[2].offset = 16; d.layout.attrs[2].format = SG_VERTEXFORMAT_FLOAT;
    d.depth.pixel_format = SG_PIXELFORMAT_NONE;
    d.colors[0].pixel_format = SG_PIXELFORMAT_RGBA8;
    d.colors[0].blend.enabled = true;
    if (erase) {  // canvas 'destination-out'
        d.colors[0].blend.src_factor_rgb = SG_BLENDFACTOR_ZERO;
        d.colors[0].blend.src_factor_alpha = SG_BLENDFACTOR_ZERO;
    } else {      // canvas 'source-over' on premultiplied colors
        d.colors[0].blend.src_factor_rgb = SG_BLENDFACTOR_ONE;
        d.colors[0].blend.src_factor_alpha = SG_BLENDFACTOR_ONE;
    }
    d.colors[0].blend.dst_factor_rgb = SG_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
    d.colors[0].blend.dst_factor_alpha = SG_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
    d.sample_count = 1;
    d.label = erase ? "sprite-erase" : "sprite-over";
    return sg_make_pipeline(&d);
}

// ---------------------------------------------------------------- api ---
bool scene_init(const scene_config* cfg) {
    memset(&S, 0, sizeof S);
    S.cfg = *cfg;
    S.rng = cfg->seed ? cfg->seed * 0x9E3779B97F4A7C15ULL + 1 : 0x2545F4914F6CDD1DULL;
    init_presets();

    for (int i = 0; i < TS_COUNT; i++) {
        if (!load_texture(TEXTURE_FILES[i][0], FG_W, FG_H, &S.tex_img[i][0], &S.tex_view[i][0])) return false;
        if (!load_texture(TEXTURE_FILES[i][1], BG_W, BG_H, &S.tex_img[i][1], &S.tex_view[i][1])) return false;
    }
    if (!load_texture("drop-color.png", SPRITE_SIZE, SPRITE_SIZE, &S.sprite_img[0], &S.sprite_view[0])) return false;
    if (!load_texture("drop-alpha.png", SPRITE_SIZE, SPRITE_SIZE, &S.sprite_img[1], &S.sprite_view[1])) return false;

    sg_sampler_desc sd = {0};
    sd.min_filter = SG_FILTER_LINEAR;
    sd.mag_filter = SG_FILTER_LINEAR;
    sd.wrap_u = SG_WRAP_CLAMP_TO_EDGE;
    sd.wrap_v = SG_WRAP_CLAMP_TO_EDGE;
    S.smp = sg_make_sampler(&sd);

    S.sh_sprite = make_sprite_shader();
    S.sh_comp = make_composite_shader();
    if (sg_query_shader_state(S.sh_sprite) != SG_RESOURCESTATE_VALID ||
        sg_query_shader_state(S.sh_comp) != SG_RESOURCESTATE_VALID) {
        fprintf(stderr, "rain: shader compilation failed\n");
        return false;
    }
    S.pip_over = make_sprite_pipeline(false);
    S.pip_erase = make_sprite_pipeline(true);

    sg_pipeline_desc pc = {0};
    pc.shader = S.sh_comp;
    pc.layout.attrs[0].format = SG_VERTEXFORMAT_FLOAT2;
    pc.depth.pixel_format = SG_PIXELFORMAT_NONE;
    pc.colors[0].pixel_format = cfg->color_format;
    pc.sample_count = 1;
    pc.label = "composite";
    S.pip_comp = sg_make_pipeline(&pc);

    static const float quad[12] = { 0,0, 1,0, 0,1,  0,1, 1,0, 1,1 };
    sg_buffer_desc qd = {0};
    qd.data.ptr = quad; qd.data.size = sizeof quad;
    qd.label = "quad";
    S.quad = sg_make_buffer(&qd);

    rain_sim_init(&S.sim, (float)cfg->width, (float)cfg->height, cfg->dpi_scale, cfg->seed + 7);
    S.weather = cfg->weather;
    rain_sim_set_options(&S.sim, &PRESETS[S.weather].o);
    S.set_a = S.set_b = PRESETS[S.weather].texture_set;
    S.dirty = true;
    S.ok = true;
    return true;
}

void scene_shutdown(void) {
    if (!S.ok) return;
    rain_sim_free(&S.sim);
    free(S.scratch);
    // sokol objects are released by sg_shutdown()
    memset(&S, 0, sizeof S);
}

void scene_resize(int width, int height, float dpi_scale) {
    if (width == S.cfg.width && height == S.cfg.height && dpi_scale == S.cfg.dpi_scale) return;
    S.cfg.width = width; S.cfg.height = height; S.cfg.dpi_scale = dpi_scale;
    // The original does not support resizing: restart the simulation.
    rain_sim_free(&S.sim);
    rain_sim_init(&S.sim, (float)width, (float)height, dpi_scale, S.rng);
    rain_sim_set_options(&S.sim, &PRESETS[S.weather].o);
    S.dirty = true;
}

weather_id scene_weather(void) { return S.weather; }

void scene_set_weather(weather_id w) {
    if (w < 0 || w >= WEATHER_COUNT || w == S.weather) return;
    S.weather = w;
    rain_sim_set_options(&S.sim, &PRESETS[w].o);
    rain_sim_clear_drops(&S.sim);
    // crossfade the background textures over one second
    if (S.blend.active) S.set_a = S.set_b;
    S.set_b = PRESETS[w].texture_set;
    S.blend.value = 0;
    tween_start(&S.blend, 1, 1.0f, 0);
    S.dirty = true;
}

void scene_set_half_res(bool half_res) {
    if (S.cfg.half_res_water == half_res) return;
    S.cfg.half_res_water = half_res;
    S.dirty = true;
}

void scene_set_cursor(float nx, float ny) {
    if (fabsf(nx - S.cursor_x) < 1e-4f && fabsf(ny - S.cursor_y) < 1e-4f) return;
    S.cursor_x = nx; S.cursor_y = ny;
    // each mousemove restarts a 1 s Quint.easeOut tween (TweenLite.to)
    tween_start(&S.par_x, nx, 1.0f, 1);
    tween_start(&S.par_y, ny, 1.0f, 1);
}

int scene_drop_count(void) { return S.sim.drop_count; }

static void start_flash(void) {
    // flash(): tween to 1, then 2..7 random flickers, back to 1, then fade out
    int n = 0;
    S.flash_steps[n][0] = 1; S.flash_steps[n][1] = 0.025f; n++;
    float count = 2 + rng01() * 5;
    for (int i = 0; (float)i < count && n < 10; i++) {
        S.flash_steps[n][0] = 0.1f + rng01() * 0.9f; S.flash_steps[n][1] = 0.025f; n++;
    }
    S.flash_steps[n][0] = 1; S.flash_steps[n][1] = 0.1f; n++;
    S.flash_steps[n][0] = 0; S.flash_steps[n][1] = 0.25f; n++;
    S.flash_step_count = n;
    S.flash_step = 0;
    tween_start(&S.flash, S.flash_steps[0][0], S.flash_steps[0][1], 1);
}

bool scene_update(double dt) {
    if (!S.ok) return false;
    if (dt < 0) dt = 0;
    // absorb vsync jitter so 60/30 Hz frames map to whole simulation steps
    if (fabs(dt - 1.0 / 60) < 0.002) dt = 1.0 / 60;
    else if (fabs(dt - 1.0 / 30) < 0.004) dt = 1.0 / 30;

    bool need = S.dirty;
    const float fdt = (float)dt;
    // Updates without renders in between: drop stale droplet work so the
    // per-frame queues stay bounded.
    if (S.sim.seg_count > RAIN_MAX_SEGMENTS - 4) rain_sim_consume(&S.sim);

    // lightning: checked every 500 ms
    S.flash_timer += dt;
    while (S.flash_timer >= 0.5) {
        S.flash_timer -= 0.5;
        float c = PRESETS[S.weather].flash_chance;
        if (c > 0 && rng01() <= c) start_flash();
    }
    if (S.flash.active) {
        need = true;
        if (tween_update(&S.flash, fdt)) {
            if (++S.flash_step < S.flash_step_count)
                tween_start(&S.flash, S.flash_steps[S.flash_step][0], S.flash_steps[S.flash_step][1], 1);
        }
    }

    if (S.blend.active) {
        need = true;
        if (tween_update(&S.blend, fdt)) { S.set_a = S.set_b; S.blend.value = 0; }
    }
    if (S.par_x.active || S.par_y.active) {
        need = true;
        tween_update(&S.par_x, fdt);
        tween_update(&S.par_y, fdt);
    }

    // fixed 60 Hz simulation, as the original runs once per animation frame
    S.sim_accum += dt;
    if (S.sim_accum > 4.0 / 60) S.sim_accum = 4.0 / 60;
    int steps = (int)(S.sim_accum * 60.0 + 1e-6);
    S.sim_accum -= steps / 60.0;
    if (rain_sim_idle(&S.sim)) steps = 0;
    for (int i = 0; i < steps; i++)
        rain_sim_step(&S.sim, 1.0f, 1000.0f / 60.0f, i == steps - 1);
    if (steps > 0) need = true;

    return need;
}

static int append_instances(const rain_instance* src, int count, int* total) {
    int start = *total;
    if (count <= 0) return start;
    int need = *total + count;
    if (need > S.scratch_cap) {
        int c = S.scratch_cap ? S.scratch_cap : 4096;
        while (c < need) c *= 2;
        rain_instance* p = realloc(S.scratch, (size_t)c * sizeof *p);
        if (!p) return start;
        S.scratch = p; S.scratch_cap = c;
    }
    memcpy(S.scratch + *total, src, (size_t)count * sizeof *src);
    *total = need;
    return start;
}

static void draw_sprites(sg_pipeline pip, int mode, sg_view tex0, sg_view tex1, int first, int count) {
    if (count <= 0) return;
    sg_apply_pipeline(pip);
    sg_bindings b = {0};
    b.vertex_buffers[0] = S.quad;
    b.vertex_buffers[1] = S.inst;
    b.vertex_buffer_offsets[1] = first * (int)sizeof(rain_instance);
    b.views[0] = tex0;
    b.views[1] = tex1;
    b.samplers[0] = S.smp;
    sg_apply_bindings(&b);
    sprite_vs_params vp = {{ 2.0f / (float)S.cfg.width, 2.0f / (float)S.cfg.height, (float)mode, 0 }};
    sg_apply_uniforms(0, &(sg_range){ &vp, sizeof vp });
    sg_draw(0, 6, count);
}

void scene_render(const sg_swapchain* swapchain) {
    if (!S.ok) return;
    ensure_targets();
    rain_sim* sim = &S.sim;

    // Gather this frame's sprite instances into one upload.
    int total = 0;
    int fade_first = -1;
    if (sim->fade_keep < 1.0f) {
        rain_instance fade = { 0, 0, (float)S.cfg.width, (float)S.cfg.height, 1.0f - sim->fade_keep };
        fade_first = append_instances(&fade, 1, &total);
    }
    int seg_add[RAIN_MAX_SEGMENTS], seg_clear[RAIN_MAX_SEGMENTS];
    for (int i = 0; i < sim->seg_count; i++) {
        seg_add[i] = append_instances(sim->droplet_inst + sim->segs[i].add_start, sim->segs[i].add_count, &total);
        seg_clear[i] = append_instances(sim->droplet_inst + sim->segs[i].clear_start, sim->segs[i].clear_count, &total);
    }
    int drops_first = append_instances(sim->drop_inst, sim->drop_inst_count, &total);

    if (total > S.inst_cap) {
        if (S.inst.id) sg_destroy_buffer(S.inst);
        int c = S.inst_cap ? S.inst_cap : 8192;
        while (c < total) c *= 2;
        sg_buffer_desc bd = {0};
        bd.size = (size_t)c * sizeof(rain_instance);
        bd.usage.vertex_buffer = true;
        bd.usage.write_transient = true;
        bd.label = "instances";
        S.inst = sg_make_buffer(&bd);
        S.inst_cap = c;
    }
    if (total > 0) {
        sg_write_buffer_desc wd = {0};
        wd.src.data.ptr = S.scratch;
        wd.src.data.size = (size_t)total * sizeof(rain_instance);
        wd.dst.buffer = S.inst;
        sg_write_buffer_transient(&wd);
    }

    // 1) persistent droplet layer
    sg_pass p1 = {0};
    p1.action.colors[0].load_action = S.droplets_need_clear ? SG_LOADACTION_CLEAR : SG_LOADACTION_LOAD;
    p1.action.colors[0].clear_value = (sg_color){ 0, 0, 0, 0 };
    p1.attachments.colors[0] = S.rt_att[1];
    p1.label = "droplets";
    sg_begin_pass(&p1);
    if (fade_first >= 0)
        draw_sprites(S.pip_erase, SPRITE_MODE_SOLID, S.sprite_view[0], S.sprite_view[1], fade_first, 1);
    for (int i = 0; i < sim->seg_count; i++) {
        draw_sprites(S.pip_over, SPRITE_MODE_DROP, S.sprite_view[0], S.sprite_view[1], seg_add[i], sim->segs[i].add_count);
        draw_sprites(S.pip_erase, SPRITE_MODE_ELLIPSE, S.sprite_view[0], S.sprite_view[1], seg_clear[i], sim->segs[i].clear_count);
    }
    sg_end_pass();
    S.droplets_need_clear = false;

    // 2) drops, redrawn every frame
    sg_pass p2 = {0};
    p2.action.colors[0].load_action = SG_LOADACTION_CLEAR;
    p2.action.colors[0].clear_value = (sg_color){ 0, 0, 0, 0 };
    p2.attachments.colors[0] = S.rt_att[0];
    p2.label = "drops";
    sg_begin_pass(&p2);
    draw_sprites(S.pip_over, SPRITE_MODE_DROP, S.sprite_view[0], S.sprite_view[1], drops_first, sim->drop_inst_count);
    sg_end_pass();

    // 3) composite into the swapchain
    sg_pass p3 = {0};
    p3.action.colors[0].load_action = SG_LOADACTION_DONTCARE;
    p3.swapchain = *swapchain;
    p3.label = "composite";
    sg_begin_pass(&p3);
    sg_apply_pipeline(S.pip_comp);
    sg_bindings b = {0};
    b.vertex_buffers[0] = S.quad;
    b.views[TEX_WATER_DROPS] = S.rt_tex[0];
    b.views[TEX_WATER_DROPLETS] = S.rt_tex[1];
    b.views[TEX_FG_A] = S.tex_view[S.set_a][0];
    b.views[TEX_BG_A] = S.tex_view[S.set_a][1];
    b.views[TEX_FG_B] = S.tex_view[S.set_b][0];
    b.views[TEX_BG_B] = S.tex_view[S.set_b][1];
    b.views[TEX_FG_FLASH] = S.tex_view[TS_LIGHTNING][0];
    b.views[TEX_BG_FLASH] = S.tex_view[TS_LIGHTNING][1];
    b.samplers[0] = S.smp;
    sg_apply_bindings(&b);
    const float W = (float)S.cfg.width, H = (float)S.cfg.height;
    composite_fs_params fp = {{
        { W, H, S.par_x.value, S.par_y.value },
        { 20.0f, 5.0f, (float)BG_W / (float)BG_H, 256.0f },  // parallaxFg, parallaxBg, textureRatio, minRefraction
        { 256.0f, 1.04f, 6.0f, 3.0f },                       // refractionDelta, brightness, alphaMultiply, alphaSubtract
        { S.blend.value, S.flash.value, S.cfg.water_flip_y ? 1.0f : 0.0f, 0 },
    }};
    sg_apply_uniforms(0, &(sg_range){ &fp, sizeof fp });
    sg_draw(0, 6, 1);
    sg_end_pass();
    sg_commit();

    rain_sim_consume(sim);
    S.dirty = false;
}
