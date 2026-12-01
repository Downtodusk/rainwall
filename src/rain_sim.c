#include "rain_sim.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define PI_F 3.14159265358979f

// ---------------------------------------------------------------- random ---
static float rnd01(rain_sim* s) {
    // xorshift64*
    uint64_t x = s->rng;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    s->rng = x;
    return (float)((x * 0x2545F4914F6CDD1DULL) >> 40) * (1.0f / 16777216.0f);
}
static float rnd_range(rain_sim* s, float a, float b) { return a + rnd01(s) * (b - a); }
static float rnd_upto(rain_sim* s, float a) { return rnd01(s) * a; }
static float rnd_cubic(rain_sim* s, float a, float b) { float u = rnd01(s); return a + u * u * u * (b - a); }
static float rnd_sq(rain_sim* s, float a, float b) { float u = rnd01(s); return a + u * u * (b - a); }
static bool chance(rain_sim* s, float p) { return rnd01(s) <= p; }

// ---------------------------------------------------------------- arrays ---
static void* grow(void* p, int* cap, int need, size_t elem) {
    if (need <= *cap) return p;
    int c = *cap ? *cap : 256;
    while (c < need) c *= 2;
    void* q = realloc(p, (size_t)c * elem);
    if (!q) abort();
    *cap = c;
    return q;
}

static float area_multiplier(const rain_sim* s) {
    // Faithful to the original getter: width*height/scale (scale applied once).
    return sqrtf(s->width * s->height / s->scale / 786432.0f);
}
static float delta_r(const rain_sim* s) { return s->o.maxR - s->o.minR; }

// ------------------------------------------------------------ instances ---
static float drop_depth(const rain_sim* s, float r, float spreadX, float spreadY) {
    float u = (r - s->o.minR) / delta_r(s) * 0.9f;
    u = u < 0 ? 0 : (u > 1 ? 1 : u);
    u *= 1.0f / (0.5f * (spreadX + spreadY) + 1.0f);
    // the original pre-renders 255 sprite variants with blue = index
    return floorf(u * 254.0f) / 255.0f;
}

static void emit_sprite(rain_sim* s, rain_instance** arr, int* count, int* cap,
                        float x, float y, float r, float sx, float sy) {
    *arr = grow(*arr, cap, *count + 1, sizeof(rain_instance));
    const float sc = s->scale;
    rain_instance* d = &(*arr)[(*count)++];
    d->x = (x - r * 1.0f * (sx + 1)) * sc;
    d->y = (y - r * 1.5f * (sy + 1)) * sc;
    d->w = 2 * r * 1.0f * (sx + 1) * sc;
    d->h = 2 * r * 1.5f * (sy + 1) * sc;
    d->param = drop_depth(s, r, sx, sy);
}

static void emit_clear(rain_sim* s, float x, float y, float r) {
    s->droplet_inst = grow(s->droplet_inst, &s->droplet_cap, s->droplet_count + 1, sizeof(rain_instance));
    const float sc = s->scale;
    rain_instance* d = &s->droplet_inst[s->droplet_count++];
    d->x = (x - r) * sc;
    d->y = (y - r) * sc;
    d->w = 2 * r * sc;
    d->h = 2 * r * sc * 1.5f;
    d->param = 1.0f;
}

// ----------------------------------------------------------------- drops ---
static rain_drop new_drop(rain_sim* s) {
    rain_drop d;
    memset(&d, 0, sizeof d);
    d.isNew = true;
    d.pendingShrinkMs = -1;
    d.id = ++s->next_id;
    if (s->next_id == 0) d.id = s->next_id = 1;
    return d;
}

static bool can_create(const rain_sim* s) {
    return (float)s->drop_count < s->o.maxDrops * area_multiplier(s);
}

static void push_next(rain_sim* s, const rain_drop* d) {
    s->next = grow(s->next, &s->next_cap, s->next_count + 1, sizeof(rain_drop));
    s->next[s->next_count++] = *d;
}

static void sort_drops(rain_sim* s) {
    // Drops are nearly sorted from frame to frame: stable insertion sort.
    const float w = s->width / s->scale;
    rain_drop* a = s->drops;
    for (int i = 1; i < s->drop_count; i++) {
        rain_drop key = a[i];
        float k = key.y * w + key.x;
        int j = i - 1;
        while (j >= 0 && a[j].y * w + a[j].x > k) { a[j + 1] = a[j]; j--; }
        a[j + 1] = key;
    }
}

void rain_sim_init(rain_sim* s, float width_px, float height_px, float scale, uint64_t seed) {
    memset(s, 0, sizeof *s);
    s->width = width_px; s->height = height_px; s->scale = scale;
    s->rng = seed ? seed : 0x9E3779B97F4A7C15ULL;
    s->fade_keep = 1.0f;
}

void rain_sim_free(rain_sim* s) {
    free(s->drops); free(s->next); free(s->droplet_inst); free(s->drop_inst);
    memset(s, 0, sizeof *s);
}

void rain_sim_set_options(rain_sim* s, const rain_options* o) { s->o = *o; }

void rain_sim_clear_drops(rain_sim* s) {
    for (int i = 0; i < s->drop_count; i++) {
        s->drops[i].pendingShrinkMs = rnd_upto(s, 1200);
        s->drops[i].pendingShrink = 0.1f + rnd_upto(s, 0.5f);
    }
    s->textureCleaningIterations = 50;
}

static void update_droplets(rain_sim* s, float t, rain_segment* seg) {
    if (s->textureCleaningIterations > 0) {
        s->textureCleaningIterations -= 1 * t;
        s->fade_keep *= 1.0f - 0.05f * t;  // destination-out with alpha 0.05*t
    }
    seg->add_start = s->droplet_count;
    if (s->o.raining) {
        s->dropletsCounter += s->o.dropletsRate * t * area_multiplier(s);
        const float n = s->dropletsCounter;  // times(n): for (i=0; i<n; i++)
        for (int i = 0; (float)i < n; i++) {
            s->dropletsCounter--;
            float x = rnd_upto(s, s->width / s->scale);
            float y = rnd_upto(s, s->height / s->scale);
            float r = rnd_sq(s, s->o.dropletsSize[0], s->o.dropletsSize[1]);
            emit_sprite(s, &s->droplet_inst, &s->droplet_count, &s->droplet_cap, x, y, r, 0, 0);
        }
    }
    seg->add_count = s->droplet_count - seg->add_start;
}

static void update_rain(rain_sim* s, float t) {
    if (!s->o.raining) return;
    const float am = area_multiplier(s);
    const float limit = s->o.rainLimit * t * am;
    int count = 0;
    while (chance(s, s->o.rainChance * t * am) && (float)count < limit) {
        count++;
        float r = rnd_cubic(s, s->o.minR, s->o.maxR);
        if (!can_create(s)) continue;
        rain_drop d = new_drop(s);
        d.x = rnd_upto(s, s->width / s->scale);
        d.y = rnd_range(s, s->height / s->scale * s->o.spawnArea[0], s->height / s->scale * s->o.spawnArea[1]);
        d.r = r;
        d.momentum = 1 + (r - s->o.minR) * 0.1f + rnd_upto(s, 2);
        d.spreadX = 1.5f;
        d.spreadY = 1.5f;
        push_next(s, &d);
    }
}

void rain_sim_step(rain_sim* s, float t, float dt_ms, bool emit_drops) {
    const rain_options* o = &s->o;
    const float dr = delta_r(s);

    // clearDrops() schedules shrinking with setTimeout(random(1200))
    for (int i = 0; i < s->drop_count; i++) {
        rain_drop* d = &s->drops[i];
        if (d->pendingShrinkMs >= 0) {
            d->pendingShrinkMs -= dt_ms;
            if (d->pendingShrinkMs < 0) { d->shrink = d->pendingShrink; d->pendingShrinkMs = -1; }
        }
    }

    rain_segment dummy, *seg = s->seg_count < RAIN_MAX_SEGMENTS ? &s->segs[s->seg_count++] : &dummy;
    s->next_count = 0;
    update_droplets(s, t, seg);
    update_rain(s, t);
    sort_drops(s);

    if (emit_drops) s->drop_inst_count = 0;
    seg->clear_start = s->droplet_count;

    const int n = s->drop_count;
    rain_drop* cur = s->drops;
    for (int k = 0; k < n; k++) {
        rain_drop* e = &cur[k];
        if (e->killed) continue;

        if (chance(s, (e->r - o->minR * o->dropFallMultiplier) * (0.1f / dr) * t))
            e->momentum += rnd_upto(s, e->r / o->maxR * 4);
        if (o->autoShrink && e->r <= o->minR && chance(s, 0.05f * t))
            e->shrink += 0.01f;
        e->r -= e->shrink * t;
        if (e->r <= 0) e->killed = true;

        if (o->raining) {
            e->lastSpawn += e->momentum * t * o->trailRate;
            if (e->lastSpawn > e->nextSpawn && can_create(s)) {
                rain_drop tr = new_drop(s);
                tr.x = e->x + rnd_range(s, -e->r, e->r) * 0.1f;
                tr.y = e->y - e->r * 0.01f;
                tr.r = e->r * rnd_range(s, o->trailScaleRange[0], o->trailScaleRange[1]);
                tr.spreadY = e->momentum * 0.1f;
                tr.parent = e->id;
                push_next(s, &tr);
                e->r *= powf(0.97f, t);
                e->lastSpawn = 0;
                e->nextSpawn = rnd_range(s, o->minR, o->maxR) - e->momentum * 2 * o->trailRate + (o->maxR - e->r);
            }
        }

        e->spreadX *= powf(0.4f, t);
        e->spreadY *= powf(0.7f, t);

        const bool moving = e->momentum > 0;
        if (moving && !e->killed) {
            // The original moves per frame; scaling by t keeps 60 Hz identical
            // and makes other step rates behave.
            e->y += e->momentum * o->globalTimeScale * t;
            e->x += e->momentumX * o->globalTimeScale * t;
            if (e->y > s->height / s->scale + e->r) e->killed = true;
        }

        const bool check = (moving || e->isNew) && !e->killed;
        e->isNew = false;
        if (check) {
            const int end = k + 70 < n ? k + 70 : n;
            for (int j = k + 1; j < end; j++) {
                rain_drop* i = &cur[j];
                if (e->r > i->r && e->parent != i->id && i->parent != e->id && !i->killed) {
                    float dx = i->x - e->x, dy = i->y - e->y;
                    float dist = sqrtf(dx * dx + dy * dy);
                    if (dist < (e->r + i->r) * (o->collisionRadius + e->momentum * o->collisionRadiusIncrease * t)) {
                        float a1 = PI_F * e->r * e->r, a2 = PI_F * i->r * i->r;
                        float f = sqrtf((a1 + a2 * 0.8f) / PI_F);
                        // The original caps f with `s.maxR`, which is undefined
                        // there, so in practice it never caps. Kept uncapped.
                        e->r = f;
                        e->momentumX += dx * 0.1f;
                        e->spreadX = 0; e->spreadY = 0;
                        i->killed = true;
                        float boosted = e->momentum + f * o->collisionBoostMultiplier + o->collisionBoost;
                        if (boosted > 40) boosted = 40;
                        e->momentum = i->momentum > boosted ? i->momentum : boosted;
                    }
                }
            }
        }

        float m = 0.5f * o->minR - e->momentum;
        e->momentum -= 0.1f * (m > 1 ? m : 1) * t;
        if (e->momentum < 0) e->momentum = 0;
        e->momentumX *= powf(0.7f, t);

        if (!e->killed) {
            push_next(s, e);
            if (moving && o->dropletsRate > 0)
                emit_clear(s, e->x, e->y, e->r * o->dropletsCleaningRadiusMultiplier);
            if (emit_drops)
                emit_sprite(s, &s->drop_inst, &s->drop_inst_count, &s->drop_inst_cap,
                            e->x, e->y, e->r, e->spreadX, e->spreadY);
        }
    }
    seg->clear_count = s->droplet_count - seg->clear_start;

    // swap arrays: next becomes current
    rain_drop* tmp = s->drops; int tcap = s->drop_cap;
    s->drops = s->next; s->drop_count = s->next_count; s->drop_cap = s->next_cap;
    s->next = tmp; s->next_cap = tcap; s->next_count = 0;
}

void rain_sim_consume(rain_sim* s) {
    s->droplet_count = 0;
    s->seg_count = 0;
    s->fade_keep = 1.0f;
}

bool rain_sim_idle(const rain_sim* s) {
    return !s->o.raining && s->drop_count == 0 && s->textureCleaningIterations <= 0;
}
