/*
 * PS3_DRAW_DISTANCE=<factor>: loaded objects are drawn that much farther (or,
 * below 1, nearer) away. Ported from the inFAMOUS 1 port's draw_distance.c.
 *
 * The engine (shared with inFAMOUS 1) gives each scene-tree node one of eight
 * "max render distance" classes from a table in the EBOOT; the SPU
 * visibility job draws a node while its distance is under (class distance x
 * the camera's LOD scale). inFAMOUS 2's table is at
 *
 *   0x009DB380  f32[8]  0, 400, 750, 1500, 3500, 6000, 15000, FLT_MAX
 *
 * (inFAMOUS 1: 0x0078AE90, 0 .. 12000, 1e6). The knob scales classes 1-6;
 * entry 0 and the last ("always") stay. The SPU work grows with the square
 * of the distance, so on a phone this is the frame rate:
 *
 *   PS3_DRAW_DISTANCE=<0.9-4>       the factor (1 = the PS3's); unset: 1
 *   PS3_DRAW_DISTANCE_PCT=<90-400>  in PS3_TOGGLE_FILE: the same, live
 *   PS3_DRAW_DISTANCE_AUTO=<fps>    hold that frame rate, the factor moving
 *                                   between PS3_DRAW_DISTANCE_MIN (0.9) and
 *                                   PS3_DRAW_DISTANCE (1)
 */
#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

extern uint8_t* vm_base;

#define DD_TABLE_EA   0x009DB380u
#define DD_CLASSES    8

/* The PS3's table, to check that the EBOOT is the one this was read from. */
static const float dd_stock[DD_CLASSES] = { 0.0f, 400.0f, 750.0f, 1500.0f, 3500.0f, 6000.0f, 15000.0f, FLT_MAX };

/* The factor from the environment: 1 when unset or not a number, clamped
 * to [0.9, 4]. The floor is Erik's rule: frame rate comes from making the
 * code faster, not from cutting the game's draw distance below 90%. Past 4
 * the SPU job's work, which grows with the square of it, is too much. */
static float dd_factor(const char* e)
{
    if (!e || !*e) return 1.0f;
    char* end = NULL;
    const float f = strtof(e, &end);
    if (end == e || !(f == f)) return 1.0f;
    return f < 0.9f ? 0.9f : f > 4.0f ? 4.0f : f;
}

/* Class i of the table at `factor`: 0 and the last ("always") unchanged. */
static float dd_scaled(int i, float factor)
{
    if (i <= 0 || i >= DD_CLASSES - 1) return dd_stock[i < 0 ? 0 : i >= DD_CLASSES ? DD_CLASSES - 1 : i];
    return dd_stock[i] * factor;
}

static float dd_r(uint32_t ea)
{
    const uint8_t* p = vm_base + ea;
    const uint32_t u = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
    float f; memcpy(&f, &u, 4); return f;
}
static void dd_w(uint32_t ea, float f)
{
    uint32_t u; memcpy(&u, &f, 4);
    uint8_t* p = vm_base + ea;
    p[0] = (uint8_t)(u >> 24); p[1] = (uint8_t)(u >> 16); p[2] = (uint8_t)(u >> 8); p[3] = (uint8_t)u;
}

/* Write the table for `factor`. The first write checks that the table is the
 * PS3's (this EBOOT's); later ones rewrite it from the stock values. 1 if
 * written, 0 if the table is not the expected one. */
static int dd_checked;
static int dd_apply(float factor)
{
    if (!vm_base) return 0;
    if (!dd_checked) {
        for (int i = 0; i < DD_CLASSES; i++)
            if (dd_r(DD_TABLE_EA + 4u * (uint32_t)i) != dd_stock[i]) return 0;
        dd_checked = 1;
    }
    for (int i = 0; i < DD_CLASSES; i++)
        dd_w(DD_TABLE_EA + 4u * (uint32_t)i, dd_scaled(i, factor));
    return 1;
}

#ifndef DRAW_DISTANCE_TEST
#include "ps3emu/ps3_toggles.h"

/* Once per presented frame (main.cpp). The first call applies
 * PS3_DRAW_DISTANCE (the ELF is loaded before the first frame; the world is
 * not built yet); then, about twice a second, PS3_DRAW_DISTANCE_PCT from
 * PS3_TOGGLE_FILE (100 = the PS3's) changes it live, for A/B on one scene. */
/* PS3_DRAW_DISTANCE_AUTO=<fps>: hold that frame rate by moving the factor
 * between PS3_DRAW_DISTANCE_MIN (default 0.9) and PS3_DRAW_DISTANCE (default
 * 1): the visibility job's SPU work grows with the square of the distance, and
 * on a phone that is the frame. Once a second: below the target the factor
 * drops 0.1, well above it climbs back 0.05 -- pop-in only while it is needed. */
static double dd_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

void infamous2_draw_distance_frame(void)
{
    static int state;      /* 0 first frame, 1 running, -1 table not found */
    static float current = 1.0f;
    static unsigned frames;
    static float auto_fps, auto_lo, auto_hi;
    static double auto_t0;
    static unsigned auto_n;
    if (state < 0) return;
    float want = current;
    if (state == 0) {
        state = 1;
        want = dd_factor(getenv("PS3_DRAW_DISTANCE"));
        const char* a = getenv("PS3_DRAW_DISTANCE_AUTO");
        if (a && *a && atof(a) > 0) {
            auto_fps = (float)atof(a);
            auto_hi = want;
            auto_lo = dd_factor(getenv("PS3_DRAW_DISTANCE_MIN") ? getenv("PS3_DRAW_DISTANCE_MIN") : "0.9");
            if (auto_lo > auto_hi) auto_lo = auto_hi;
            auto_t0 = dd_now();
            fprintf(stderr, "[draw distance] auto: hold %.1f fps with x%.2f .. x%.2f\n",
                    (double)auto_fps, (double)auto_lo, (double)auto_hi);
        }
        if (want == 1.0f) return;
    } else if (auto_fps > 0) {
        ++auto_n;
        const double t = dd_now();
        if (t - auto_t0 < 1.0) return;
        const float fps = (float)(auto_n / (t - auto_t0));
        auto_n = 0;
        auto_t0 = t;
        if (fps < auto_fps - 0.5f) want = current - 0.1f;
        else if (fps > auto_fps + 2.0f) want = current + 0.05f;
        else return;
        if (want < auto_lo) want = auto_lo;
        if (want > auto_hi) want = auto_hi;
        if (fabsf(want - current) < 0.01f) return;
    } else {
        if (++frames % 30) return;
        const int pct = ps3_toggle_get("PS3_DRAW_DISTANCE_PCT", -1);
        if (pct < 0) return;
        char buf[16];
        snprintf(buf, sizeof buf, "%g", pct / 100.0);
        want = dd_factor(buf);
        if (want == current) return;
    }
    if (dd_apply(want)) {
        current = want;
        fprintf(stderr, "[draw distance] x%.2f: object distances %.0f .. %.0f\n",
                (double)want, (double)dd_scaled(1, want), (double)dd_scaled(DD_CLASSES - 2, want));
    } else {
        state = -1;
        fprintf(stderr, "[draw distance] not applied: the distance table at %08X is not the expected one\n",
                DD_TABLE_EA);
    }
}
#endif
