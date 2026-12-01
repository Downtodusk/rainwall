// Headless Linux test harness: renders the scene with sokol_gfx (GL 4.1 core)
// into an offscreen framebuffer through EGL (no window), saves screenshots and
// prints timing and memory figures. Development tool only; the product is
// the Windows build.
//
// usage: harness [--size WxH] [--scale S] [--weather sunny|drizzle|rain|storm]
//                [--frames N] [--fps 60|30] [--half] [--shot out.ppm]
//                [--seq DIR EVERY] [--switch FRAME WEATHER]... [--cursor-sweep]
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include "sokol_gfx.h"
#include "sokol_log.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>

#include "../src/rain_scene.h"

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void print_mem(const char* tag) {
    FILE* f = fopen("/proc/self/status", "r");
    if (!f) return;
    char line[256];
    printf("[%s]", tag);
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, "VmRSS", 5) || !strncmp(line, "VmHWM", 5) || !strncmp(line, "RssAnon", 7)) {
            line[strcspn(line, "\n")] = 0;
            char* p = line; while (*p && *p != ':') p++;
            if (*p) { *p = 0; p++; while (*p == ' ' || *p == '\t') p++; }
            printf(" %s=%s", line, p);
        }
    }
    printf("\n");
    fclose(f);
}

static weather_id parse_weather(const char* s) {
    if (!strcmp(s, "sunny")) return WEATHER_SUNNY;
    if (!strcmp(s, "drizzle")) return WEATHER_DRIZZLE;
    if (!strcmp(s, "storm")) return WEATHER_STORM;
    return WEATHER_RAIN;
}

static void save_ppm(const char* path, int w, int h) {
    unsigned char* px = malloc((size_t)w * h * 4);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    FILE* f = fopen(path, "wb");
    if (!f) { free(px); return; }
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int y = h - 1; y >= 0; y--)          // GL rows are bottom-up
        for (int x = 0; x < w; x++)
            fwrite(px + ((size_t)y * w + x) * 4, 1, 3, f);
    fclose(f);
    free(px);
}

int main(int argc, char** argv) {
    int W = 1280, H = 720, frames = 600, fps = 60, seq_every = 0;
    float scale = 1.0f;
    bool half = false, sweep = false;
    weather_id weather = WEATHER_RAIN, switch_to[8];
    int switch_at[8], switch_count = 0;
    const char* shot = NULL; const char* seq_dir = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--size") && i + 1 < argc) sscanf(argv[++i], "%dx%d", &W, &H);
        else if (!strcmp(argv[i], "--scale") && i + 1 < argc) scale = (float)atof(argv[++i]);
        else if (!strcmp(argv[i], "--weather") && i + 1 < argc) weather = parse_weather(argv[++i]);
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--fps") && i + 1 < argc) fps = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--half")) half = true;
        else if (!strcmp(argv[i], "--shot") && i + 1 < argc) shot = argv[++i];
        else if (!strcmp(argv[i], "--seq") && i + 2 < argc) { seq_dir = argv[++i]; seq_every = atoi(argv[++i]); }
        else if (!strcmp(argv[i], "--switch") && i + 2 < argc && switch_count < 8) {
            switch_at[switch_count] = atoi(argv[++i]); switch_to[switch_count++] = parse_weather(argv[++i]);
        }
        else if (!strcmp(argv[i], "--cursor-sweep")) sweep = true;
        else { fprintf(stderr, "unknown argument %s\n", argv[i]); return 2; }
    }

    // --- EGL surfaceless GL 4.1 core context
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_display = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay dpy = get_display ? get_display(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL) : EGL_NO_DISPLAY;
    if (!eglInitialize(dpy, NULL, NULL)) { fprintf(stderr, "eglInitialize failed\n"); return 1; }
    eglBindAPI(EGL_OPENGL_API);
    const EGLint ctx_attr[] = {
        EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 1,
        EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE
    };
    EGLContext ctx = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, ctx_attr);
    if (!ctx || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) { fprintf(stderr, "no GL context\n"); return 1; }
    printf("GL: %s\n", glGetString(GL_RENDERER));
    print_mem("after-gl-context");

    // offscreen "swapchain"
    GLuint fbo, rb;
    glGenFramebuffers(1, &fbo);
    glGenRenderbuffers(1, &rb);
    glBindRenderbuffer(GL_RENDERBUFFER, rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, W, H);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);

    sg_desc desc = {0};
    desc.environment.defaults.color_format = SG_PIXELFORMAT_RGBA8;
    desc.environment.defaults.depth_format = SG_PIXELFORMAT_NONE;
    desc.environment.defaults.sample_count = 1;
    desc.logger.func = slog_func;
    sg_setup(&desc);

    scene_config cfg = {0};
    cfg.asset_dir = "assets";
    cfg.width = W; cfg.height = H; cfg.dpi_scale = scale;
    cfg.half_res_water = half;
    cfg.weather = weather;
    cfg.water_flip_y = true;
    cfg.color_format = SG_PIXELFORMAT_RGBA8;
    cfg.seed = 12345;
    if (!scene_init(&cfg)) { fprintf(stderr, "scene_init failed\n"); return 1; }
    print_mem("after-scene-init");

    sg_swapchain sc = {0};
    sc.width = W; sc.height = H; sc.sample_count = 1;
    sc.color_format = SG_PIXELFORMAT_RGBA8;
    sc.depth_format = SG_PIXELFORMAT_NONE;
    sc.gl.framebuffer = fbo;

    const double dt = 1.0 / fps;
    double t_update = 0, t_render = 0, t_finish = 0;
    int rendered = 0, max_drops = 0;
    for (int f = 0; f < frames; f++) {
        for (int k = 0; k < switch_count; k++) if (f == switch_at[k]) scene_set_weather(switch_to[k]);
        if (sweep) {
            float a = (float)f / 120.0f;
            scene_set_cursor(sinf(a), cosf(a * 0.7f));
        }
        double t0 = now_s();
        bool need = scene_update(dt);
        double t1 = now_s();
        if (need) {
            scene_render(&sc);
            double t2 = now_s();
            glFinish();
            double t3 = now_s();
            t_render += t2 - t1; t_finish += t3 - t2; rendered++;
        }
        t_update += t1 - t0;
        if (scene_drop_count() > max_drops) max_drops = scene_drop_count();
        if (seq_dir && seq_every > 0 && f % seq_every == 0) {
            char p[512]; snprintf(p, sizeof p, "%s/f%05d.ppm", seq_dir, f);
            save_ppm(p, W, H);
        }
    }
    printf("frames=%d rendered=%d drops_now=%d drops_max=%d\n", frames, rendered, scene_drop_count(), max_drops);
    printf("avg per frame: update %.3f ms, render submit %.3f ms, gpu wait %.3f ms\n",
           1000 * t_update / frames, rendered ? 1000 * t_render / rendered : 0, rendered ? 1000 * t_finish / rendered : 0);
    print_mem("end");
    if (shot) save_ppm(shot, W, H);
    scene_shutdown();
    sg_shutdown();
    return 0;
}
