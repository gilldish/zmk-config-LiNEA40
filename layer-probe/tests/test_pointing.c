/*
 * Copyright (c) 2026
 * SPDX-License-Identifier: MIT
 *
 * Host-side numeric comparison for the phase-3 pointing reproduction.
 * Build & run:
 *   cc -std=c11 -Wall -Wextra -O2 -o /tmp/test_pointing test_pointing.c
 *   /tmp/test_pointing
 *
 * The "old" reference below transcribes, formula for formula:
 *  - pmw3610_apply_acceleration() from the PMW3610 driver fork
 *    (low 50 / max 120 / center 100 / exponent 2 / boost 35 /
 *     boost center 400, dt>100 or first report -> low gain,
 *     per-axis remainder carry, reset on snipe);
 *  - old trackball-20cw patch (main) rotation (Q15, remainder carry,
 *    applied to the paired XY report in the input listener);
 *  - the fork's 125 Hz software polling (hold first sample, emit the
 *    sum with the second; a held sample older than 128 ms is dropped);
 *  - the cormoran driver's REPORT_INTERVAL_MIN accumulation
 *    (dx/dy accumulate, report when >= interval since last report,
 *     accumulated delta purged when the gap since the last sample
 *     reaches the interval; zero axis events are omitted).
 * The "new" side calls the exact logic headers the firmware compiles
 * (../pointer_accel_logic.h, ../xy_rotate_logic.h), fed event by
 * event (X then Y, zero axes omitted, sync flag as the cormoran
 * driver sets it).
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../pointer_accel_logic.h"
#include "../xy_rotate_logic.h"

static int failures;

#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("FAIL %s:%d: ", __func__, __LINE__);                                            \
            printf(__VA_ARGS__);                                                                   \
            printf("\n");                                                                          \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

/* ---------------- old reference: driver acceleration ---------------- */

struct old_accel {
    int64_t last_time;
    int32_t rem_x, rem_y;
};

static void old_accel_report(struct old_accel *a, int64_t now, int32_t *px, int32_t *py) {
    int64_t dt = (a->last_time == 0) ? 0 : now - a->last_time;
    a->last_time = now;

    int32_t gain_x100;
    if (dt <= 0 || dt > 100) {
        gain_x100 = 50;
    } else {
        int32_t speed_x100 = (abs(*px) + abs(*py)) * 100 / (int32_t)dt;
        int64_t vn = speed_x100, cn = 100;
        vn *= speed_x100;
        cn *= 100;
        int32_t s_x10000 = (int32_t)(vn * 10000 / (vn + cn));
        gain_x100 = 50 + (120 - 50) * s_x10000 / 10000;
        int64_t bn = speed_x100, bc = 400;
        for (int i = 1; i < 4; i++) {
            bn *= speed_x100;
            bc *= 400;
        }
        int32_t bs_x10000 = (int32_t)(bn * 10000 / (bn + bc));
        gain_x100 += 35 * bs_x10000 / 10000;
    }

    int32_t tx = *px * gain_x100 + a->rem_x;
    int32_t ty = *py * gain_x100 + a->rem_y;
    *px = tx / 100;
    *py = ty / 100;
    a->rem_x = tx % 100;
    a->rem_y = ty % 100;
}

static int32_t old_gain_for_speed(int32_t speed_x100) {
    /* Driver gain at a given speed, via a synthetic dt=100 report. */
    struct old_accel a = {.last_time = 1000};
    int32_t x = speed_x100, y = 0; /* speed = x*100/100 */
    int32_t in = x;
    old_accel_report(&a, 1100, &x, &y);
    /* recover gain from remainder-exact arithmetic */
    return (x * 100 + a.rem_x) / in;
}

/* ---------------- old reference: 20cw rotation patch ---------------- */

struct old_rotate {
    int32_t rem_x, rem_y;
};

static void old_rotate_report(struct old_rotate *r, int32_t *px, int32_t *py) {
    const int32_t scale = 32768, cosine = 32270, sine = 5690;
    int32_t rx = cosine * *px - sine * *py + r->rem_x;
    int32_t ry = sine * *px + cosine * *py + r->rem_y;
    *px = rx / scale;
    *py = ry / scale;
    r->rem_x = rx % scale;
    r->rem_y = ry % scale;
}

/* ---------------- new chain (accel -> rotate), event fed ---------------- */

static const struct pointer_accel_config accel_cfg = {
    .low_gain_x100 = 50,
    .max_gain_x100 = 120,
    .center_x100 = 100,
    .boost_x100 = 35,
    .boost_center_x100 = 400,
};

struct new_chain {
    struct pointer_accel_state accel;
    int16_t accel_rem_x, accel_rem_y;
    struct xy_rotate_state rotate;
    int64_t total_x, total_y;
};

static void new_chain_report(struct new_chain *c, int64_t now, int32_t x, int32_t y) {
    /* cormoran driver: omit zero axes, X first, sync on last event */
    if (x != 0) {
        bool sync = (y == 0);
        int32_t ax = pointer_accel_step_x(&accel_cfg, &c->accel, now, x, sync, &c->accel_rem_x);
        c->total_x += xy_rotate_step_x(&c->rotate, now, ax, sync);
    }
    if (y != 0) {
        int32_t ay = pointer_accel_step_y(&accel_cfg, &c->accel, now, y, &c->accel_rem_y);
        c->total_y += xy_rotate_step_y(&c->rotate, now, ay);
    }
}

struct old_chain {
    struct old_accel accel;
    struct old_rotate rotate;
    int64_t total_x, total_y;
};

static void old_chain_report(struct old_chain *c, int64_t now, int32_t x, int32_t y) {
    if (x == 0 && y == 0) {
        return;
    }
    old_accel_report(&c->accel, now, &x, &y);
    if (x == 0 && y == 0) {
        return; /* driver suppresses the report entirely */
    }
    old_rotate_report(&c->rotate, &x, &y);
    c->total_x += x;
    c->total_y += y;
}

/* ---------------- 1. gain curve ---------------- */

static void test_gain_curve(void) {
    printf("== gain curve (speed counts/ms -> gain x100) ==\n");
    const int32_t speeds[] = {0, 10, 25, 50, 75, 100, 150, 200, 300, 400, 600, 800, 1200, 2000};
    for (size_t i = 0; i < sizeof(speeds) / sizeof(speeds[0]); i++) {
        int32_t v = speeds[i];
        /* new logic: abs_sum=v, dt=100 -> speed_x100 = v */
        int32_t g_new = pointer_accel_gain_x100(&accel_cfg, v, 100);
        int32_t g_old = (v == 0) ? 50 : old_gain_for_speed(v);
        printf("  v=%5d.%02d  old=%3d  new=%3d\n", v / 100, v % 100, g_old, g_new);
        CHECK(g_new == g_old, "gain mismatch at v=%d: old %d new %d", v, g_old, g_new);
    }
    /* dt rules */
    CHECK(pointer_accel_gain_x100(&accel_cfg, 100, 0) == 50, "dt=0 must be low gain");
    CHECK(pointer_accel_gain_x100(&accel_cfg, 100, 101) == 50, "dt=101 must be low gain");
    CHECK(pointer_accel_gain_x100(&accel_cfg, 100, 100) > 50, "dt=100 must use curve");
    CHECK(pointer_accel_gain_x100(&accel_cfg, 0, 8) == 50, "zero speed must be low gain");
}

/* ---------------- 2. steady diagonal sequences ---------------- */

static void steady_case(const char *name, int32_t x, int32_t y, int reports) {
    struct old_chain oc = {0};
    struct new_chain nc = {0};
    for (int i = 0; i < reports; i++) {
        int64_t now = 1000 + (int64_t)i * 8;
        old_chain_report(&oc, now, x, y);
        new_chain_report(&nc, now, x, y);
    }
    int64_t dx = nc.total_x - oc.total_x;
    int64_t dy = nc.total_y - oc.total_y;
    printf("  %-28s in=(%4d,%4d) x%d  old=(%lld,%lld) new=(%lld,%lld) diff=(%lld,%lld)\n", name,
           x, y, reports, (long long)oc.total_x, (long long)oc.total_y, (long long)nc.total_x,
           (long long)nc.total_y, (long long)dx, (long long)dy);
    /* Only the first two reports can differ: prev_y is unknown at the
     * first (error sin*|y_accel_first|, low gain) and still holds the
     * low-gain y at the second (error sin*|y_accel_steady -
     * y_accel_first|). Together <= sin*|y_accel_steady| <=
     * sin*|y|*1.55. After that prev_y tracks the steady y within the
     * remainder cycle (+-1). y totals must match exactly. */
    int64_t bound = (int64_t)(5690LL * abs(y) * 155 / 100 / 32768) + 2;
    CHECK(llabs(dx) <= bound, "%s: |dx|=%lld exceeds first-report bound %lld", name,
          (long long)llabs(dx), (long long)bound);
    CHECK(dy == 0, "%s: dy=%lld, expected exact", name, (long long)dy);
}

static void test_steady(void) {
    printf("== steady diagonal, dt=8ms (125 Hz) ==\n");
    steady_case("low  (1,1)", 1, 1, 200);
    steady_case("low  (2,-1)", 2, -1, 200);
    steady_case("mid  (4,2)", 4, 2, 200);   /* speed 0.75/ms */
    steady_case("mid  (8,0+diag 8,3)", 8, 3, 200);
    steady_case("high (16,6)", 16, 6, 200); /* speed 2.75/ms */
    steady_case("high (32,-12)", 32, -12, 200);
    steady_case("very high (64,24)", 64, 24, 100);
    steady_case("negative (-8,-3)", -8, -3, 200);
}

/* ---------------- 3. stop / restart, direction change ---------------- */

static void test_transients(void) {
    printf("== transients ==\n");
    /* Stop for 200 ms, restart: first report after pause = low gain. */
    struct old_chain oc = {0};
    struct new_chain nc = {0};
    int64_t now = 1000;
    for (int i = 0; i < 50; i++, now += 8) {
        old_chain_report(&oc, now, 8, 3);
        new_chain_report(&nc, now, 8, 3);
    }
    now += 200; /* pause */
    int64_t ocx = oc.total_x, ncx = nc.total_x;
    old_chain_report(&oc, now, 8, 3);
    new_chain_report(&nc, now, 8, 3);
    printf("  restart report dx old=%lld new=%lld (low gain both)\n",
           (long long)(oc.total_x - ocx), (long long)(nc.total_x - ncx));
    for (int i = 0; i < 50; i++) {
        now += 8;
        old_chain_report(&oc, now, 8, 3);
        new_chain_report(&nc, now, 8, 3);
    }
    printf("  stop/restart totals old=(%lld,%lld) new=(%lld,%lld) diff=(%lld,%lld)\n",
           (long long)oc.total_x, (long long)oc.total_y, (long long)nc.total_x,
           (long long)nc.total_y, (long long)(nc.total_x - oc.total_x),
           (long long)(nc.total_y - oc.total_y));
    CHECK(llabs(nc.total_x - oc.total_x) <= 4, "stop/restart dx too large");
    CHECK(nc.total_y == oc.total_y, "stop/restart dy must be exact");

    /* Direction reversal: y flips sign; speed estimate lags one report. */
    struct old_chain oc2 = {0};
    struct new_chain nc2 = {0};
    now = 1000;
    for (int i = 0; i < 100; i++, now += 8) {
        int32_t y = (i < 50) ? 6 : -6;
        old_chain_report(&oc2, now, 8, y);
        new_chain_report(&nc2, now, 8, y);
    }
    printf("  reversal totals old=(%lld,%lld) new=(%lld,%lld) diff=(%lld,%lld)\n",
           (long long)oc2.total_x, (long long)oc2.total_y, (long long)nc2.total_x,
           (long long)nc2.total_y, (long long)(nc2.total_x - oc2.total_x),
           (long long)(nc2.total_y - oc2.total_y));
    CHECK(llabs(nc2.total_x - oc2.total_x) <= 6, "reversal dx too large");
    CHECK(llabs(nc2.total_y - oc2.total_y) <= 2, "reversal dy too large");
}

/* ---------------- 4. single-axis reports ---------------- */

static void test_single_axis(void) {
    printf("== single-axis reports (zero axis omitted by driver) ==\n");
    /* Pure X: old emits diagonal; new emits X now, Y pending. */
    struct old_chain oc = {0};
    struct new_chain nc = {0};
    for (int i = 0; i < 100; i++) {
        int64_t now = 1000 + (int64_t)i * 8;
        old_chain_report(&oc, now, 4, 0);
        new_chain_report(&nc, now, 4, 0);
    }
    int64_t pending_y_counts = nc.rotate.pending_y_q15 / 32768;
    printf("  pure X x100: old=(%lld,%lld) new emitted=(%lld,%lld) pending_y=%lld counts\n",
           (long long)oc.total_x, (long long)oc.total_y, (long long)nc.total_x,
           (long long)nc.total_y, (long long)pending_y_counts);
    CHECK(nc.total_x == oc.total_x, "pure X: emitted X must match old");
    CHECK(llabs(pending_y_counts - oc.total_y) <= 1,
          "pure X: pending Y must preserve old total Y within 1");
    /* Next Y event flushes the pending component. */
    int64_t before = nc.total_y;
    new_chain_report(&nc, 1000 + 100 * 8, 0, 1);
    printf("  flush on next Y: emitted dy=%lld (pending + own)\n",
           (long long)(nc.total_y - before));
    CHECK(nc.rotate.pending_y_q15 == 0, "pending Y must flush on Y event");

    /* Pure Y: symmetric. */
    struct old_chain oc2 = {0};
    struct new_chain nc2 = {0};
    for (int i = 0; i < 100; i++) {
        int64_t now = 1000 + (int64_t)i * 8;
        old_chain_report(&oc2, now, 0, 4);
        new_chain_report(&nc2, now, 0, 4);
    }
    int64_t pending_x_counts = nc2.rotate.pending_x_q15 / 32768;
    printf("  pure Y x100: old=(%lld,%lld) new emitted=(%lld,%lld) pending_x=%lld counts\n",
           (long long)oc2.total_x, (long long)oc2.total_y, (long long)nc2.total_x,
           (long long)nc2.total_y, (long long)pending_x_counts);
    CHECK(nc2.total_y == oc2.total_y, "pure Y: emitted Y must match old");
    CHECK(llabs(pending_x_counts - oc2.total_x) <= 1,
          "pure Y: pending X must preserve old total X within 1");
}

/* ---------------- 5. snipe scaler 2/3 + rotate ---------------- */

/* zip_xy_scaler with track-remainders, per axis. */
struct scaler23 {
    int16_t rem_x, rem_y;
};
static int32_t scale23(int32_t v, int16_t *rem) {
    int32_t total = v * 2 + *rem;
    int32_t out = total / 3;
    *rem = (int16_t)(total - out * 3);
    return out;
}

static void test_snipe(void) {
    printf("== snipe: scaler 2/3 + rotate vs old CPI400 (no accel) ==\n");
    /* Physical motion giving (6,3) counts/report at CPI600 would give
     * (4,2) at CPI400. Old: rotate(4,2). New: scale23(6,3) -> (4,2),
     * then rotate. Totals must match within first-report bound. */
    struct old_rotate orot = {0};
    struct xy_rotate_state nrot = {0};
    struct scaler23 sc = {0};
    int64_t otx = 0, oty = 0, ntx = 0, nty = 0;
    for (int i = 0; i < 200; i++) {
        int32_t x = 4, y = 2;
        old_rotate_report(&orot, &x, &y);
        otx += x;
        oty += y;
        int32_t sx = scale23(6, &sc.rem_x);
        int32_t sy = scale23(3, &sc.rem_y);
        ntx += xy_rotate_step_x(&nrot, 1000 + i * 8, sx, false);
        nty += xy_rotate_step_y(&nrot, 1000 + i * 8, sy);
    }
    printf("  steady snipe old=(%lld,%lld) new=(%lld,%lld) diff=(%lld,%lld)\n", (long long)otx,
           (long long)oty, (long long)ntx, (long long)nty, (long long)(ntx - otx),
           (long long)(nty - oty));
    CHECK(llabs(ntx - otx) <= 2 && nty == oty, "snipe steady mismatch");

    /* Low-speed quantization: 1 count/report at CPI600. Scaler emits
     * 0,1,1,0,1,1... (total 2/3). Old CPI400 sensor would emit a
     * count roughly every 1.5 reports of the same physical motion;
     * total displacement over 300 reports must be 200 counts either
     * way (before rotation). */
    struct scaler23 sc2 = {0};
    int64_t sum = 0;
    for (int i = 0; i < 300; i++) {
        sum += scale23(1, &sc2.rem_x);
    }
    printf("  scaler 1x300 -> %lld (expect 200)\n", (long long)sum);
    CHECK(sum == 200, "scaler remainder total wrong: %lld", (long long)sum);
}

/* ---------------- 6. polling: old pairing vs REPORT_INTERVAL_MIN=8 ---------------- */

struct sample {
    int64_t t;
    int32_t x, y;
};

/* Old fork 125 Hz SW: hold first, emit sum with second; held sample
 * dropped if the next arrives >128 ms after it was held. */
struct old_poll {
    int64_t last_poll_time;
    int32_t last_x, last_y;
};
static bool old_poll_feed(struct old_poll *p, int64_t now, int32_t x, int32_t y, int32_t *ox,
                          int32_t *oy) {
    if (p->last_poll_time == 0 || now - p->last_poll_time > 128) {
        p->last_poll_time = now;
        p->last_x = x;
        p->last_y = y;
        return false;
    }
    *ox = x + p->last_x;
    *oy = y + p->last_y;
    p->last_poll_time = 0;
    p->last_x = p->last_y = 0;
    return *ox != 0 || *oy != 0;
}

/* Cormoran REPORT_INTERVAL_MIN: accumulate, purge stale, report when
 * the interval since the last report has elapsed. */
struct new_poll {
    int64_t last_smp_time, last_rpt_time;
    int32_t dx, dy;
};
static bool new_poll_feed(struct new_poll *p, int64_t now, int32_t x, int32_t y, int32_t interval,
                          int32_t *ox, int32_t *oy) {
    if (now - p->last_smp_time >= interval) {
        p->dx = 0;
        p->dy = 0;
    }
    p->last_smp_time = now;
    p->dx += x;
    p->dy += y;
    if (now - p->last_rpt_time < interval) {
        return false;
    }
    *ox = p->dx;
    *oy = p->dy;
    if (*ox != 0 || *oy != 0) {
        p->last_rpt_time = now;
        p->dx = p->dy = 0;
        return true;
    }
    return false;
}

static int64_t poll_dx, poll_dy;
static int poll_old_reports, poll_new_reports;
static void polling_case(const char *name, const struct sample *samples, int n) {
    struct old_poll op = {0};
    struct new_poll np = {0};
    struct old_chain oc = {0};
    struct new_chain nc = {0};
    int old_reports = 0, new_reports = 0;
    int64_t old_first = -1, old_last = 0, new_first = -1, new_last = 0;
    for (int i = 0; i < n; i++) {
        int32_t ox, oy;
        if (old_poll_feed(&op, samples[i].t, samples[i].x, samples[i].y, &ox, &oy)) {
            old_chain_report(&oc, samples[i].t, ox, oy);
            if (old_first < 0) old_first = samples[i].t;
            old_last = samples[i].t;
            old_reports++;
        }
        if (new_poll_feed(&np, samples[i].t, samples[i].x, samples[i].y, 8, &ox, &oy)) {
            new_chain_report(&nc, samples[i].t, ox, oy);
            if (new_first < 0) new_first = samples[i].t;
            new_last = samples[i].t;
            new_reports++;
        }
    }
    double old_hz = old_reports > 1 ? (old_reports - 1) * 1000.0 / (old_last - old_first) : 0;
    double new_hz = new_reports > 1 ? (new_reports - 1) * 1000.0 / (new_last - new_first) : 0;
    printf("  %-30s reports old=%d (%.1f Hz) new=%d (%.1f Hz)  totals old=(%lld,%lld) "
           "new=(%lld,%lld) diff=(%lld,%lld)\n",
           name, old_reports, old_hz, new_reports, new_hz, (long long)oc.total_x,
           (long long)oc.total_y, (long long)nc.total_x, (long long)nc.total_y,
           (long long)(nc.total_x - oc.total_x), (long long)(nc.total_y - oc.total_y));
    poll_dx = nc.total_x - oc.total_x;
    poll_dy = nc.total_y - oc.total_y;
    poll_old_reports = old_reports;
    poll_new_reports = new_reports;
}

static void test_polling(void) {
    printf("== polling: sensor samples every 4 ms (250 Hz) ==\n");
    static struct sample steady[400];
    for (int i = 0; i < 400; i++) {
        steady[i] = (struct sample){1000 + i * 4, 4, 2}; /* 1.5 counts/ms Manhattan */
    }
    polling_case("steady (4,2)/4ms", steady, 400);
    CHECK(poll_old_reports == poll_new_reports, "steady polling report count differs");
    CHECK(llabs(poll_dx) <= 4 && llabs(poll_dy) <= 4,
          "steady polling totals diff too large: (%lld,%lld)", (long long)poll_dx,
          (long long)poll_dy);

    static struct sample ramp[400];
    for (int i = 0; i < 400; i++) {
        int32_t x = 1 + i / 25; /* accelerate 1..16 per sample */
        ramp[i] = (struct sample){1000 + i * 4, x, x / 3};
    }
    polling_case("ramp up", ramp, 400);
    /* Report phase shifts by one sample (4 ms), so during acceleration
     * the speed estimate lags slightly; total must stay within 2%. */
    CHECK(llabs(poll_dx) <= 80 && llabs(poll_dy) <= 40,
          "ramp polling totals diff too large: (%lld,%lld)", (long long)poll_dx,
          (long long)poll_dy);

    /* Jittered sample timing 3/5 ms alternating, steady counts. */
    static struct sample jitter[400];
    int64_t t = 1000;
    for (int i = 0; i < 400; i++) {
        jitter[i] = (struct sample){t, 4, 2};
        t += (i % 2) ? 3 : 5;
    }
    polling_case("steady, 3/5ms jitter", jitter, 400);

    /* Move, stop (held/accumulated tail), restart after 300 ms. */
    static struct sample stopgo[220];
    int idx = 0;
    for (int i = 0; i < 101; i++) {
        stopgo[idx++] = (struct sample){1000 + i * 4, 4, 2};
    }
    for (int i = 0; i < 100; i++) {
        stopgo[idx++] = (struct sample){1700 + i * 4, 4, 2};
    }
    polling_case("stop 300ms / restart", stopgo, idx);

    /* Single isolated sample (tiny nudge): both schemes hold it and
     * never emit if nothing follows. */
    struct sample nudge[] = {{1000, 2, 1}};
    polling_case("isolated nudge (2,1)", nudge, 1);
    struct sample nudge2[] = {{1000, 2, 1}, {1004, 2, 1}};
    polling_case("two-sample nudge", nudge2, 2);
}

/* ---------------- 7. dt jitter effect on speed estimate ---------------- */

static void test_dt_jitter(void) {
    printf("== dt jitter at steady physical speed (8,3) per 8 ms ==\n");
    /* Same counts per report but dt alternates 7/9 ms: the speed
     * estimate (and gain) wobbles around the dt=8 value. Old driver
     * had the same property (dt from paired-report arrival), so this
     * quantifies the shared sensitivity, not a new error. */
    int32_t g8 = pointer_accel_gain_x100(&accel_cfg, 11, 8);
    int32_t g7 = pointer_accel_gain_x100(&accel_cfg, 11, 7);
    int32_t g9 = pointer_accel_gain_x100(&accel_cfg, 11, 9);
    printf("  gain dt=7:%d dt=8:%d dt=9:%d (x100)\n", g7, g8, g9);
    CHECK(g7 >= g8 && g8 >= g9, "gain must decrease with dt");
}

int main(void) {
    test_gain_curve();
    test_steady();
    test_transients();
    test_single_axis();
    test_snipe();
    test_polling();
    test_dt_jitter();
    printf("\n%s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
