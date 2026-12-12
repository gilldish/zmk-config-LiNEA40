/*
 * Copyright (c) 2026
 * SPDX-License-Identifier: MIT
 *
 * Pure logic for the pointer acceleration input processor, shared with
 * the host-side numeric test (layer-probe/tests/test_pointing.c).
 *
 * This reproduces the speed-based gain of the old PMW3610 driver fork
 * (pmw3610_apply_acceleration):
 *   speed = (|x| + |y|) * 100 / dt   [counts/ms, x100, Manhattan]
 *   gain  = low + (max - low) * s + boost * bs
 *   s     = v^2 / (v^2 + center^2),  bs = v^4 / (v^4 + boost_center^4)
 *   dt <= 0 or dt > 100 ms (first report / after a pause): low gain.
 * Fractional remainders are carried per axis (x100 units), exactly as
 * the driver did.
 *
 * Difference forced by the input-processor API: events arrive one axis
 * at a time (X first, then Y, from the cormoran PMW3610 driver), so at
 * X time the current Y is not known yet. The speed estimate therefore
 * uses the previous report's |y| when a Y event follows (sync == 0).
 * When the X event is the whole report (sync == 1, Y absent = 0) or
 * the report is Y-only, the estimate is exact. For steady motion the
 * estimate equals the driver value from the second report on; the
 * total-displacement error from the estimate is bounded by one
 * report's |y| contribution to the speed (see phase3 notes).
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

struct pointer_accel_config {
    int32_t low_gain_x100;
    int32_t max_gain_x100;
    int32_t center_x100;
    int32_t boost_x100;
    int32_t boost_center_x100;
};

struct pointer_accel_state {
    int64_t last_report_time; /* ms, 0 = no report yet */
    int32_t prev_y_abs;       /* raw |y| of the previous report */
    int32_t cur_gain_x100;    /* gain decided at X, reused for paired Y */
    int64_t cur_x_time;       /* ms when the paired X arrived */
    bool expect_y;            /* X with sync == 0 seen, Y should follow */
};

/* Gain for one report. abs_sum = |x| + |y| estimate, dt in ms. */
static inline int32_t pointer_accel_gain_x100(const struct pointer_accel_config *cfg,
                                              int32_t abs_sum, int64_t dt) {
    if (dt <= 0 || dt > 100) {
        return cfg->low_gain_x100;
    }

    int32_t speed_x100 = (int32_t)(abs_sum * 100 / dt);
    /* Cap far above any physical speed (40 counts/ms = 40000 counts/s)
     * so speed^4 cannot overflow int64. The driver had no cap; the gain
     * is fully saturated long before this point, so the cap only
     * changes absurd inputs where the driver would overflow. */
    if (speed_x100 > 4000) {
        speed_x100 = 4000;
    }

    int64_t vn = (int64_t)speed_x100 * speed_x100;
    int64_t cn = (int64_t)cfg->center_x100 * cfg->center_x100;
    int32_t s_x10000 = (int32_t)(vn * 10000 / (vn + cn));
    int32_t gain_x100 =
        cfg->low_gain_x100 + (cfg->max_gain_x100 - cfg->low_gain_x100) * s_x10000 / 10000;

    if (cfg->boost_x100 > 0) {
        int64_t bn = vn * vn;
        int64_t bc0 = (int64_t)cfg->boost_center_x100 * cfg->boost_center_x100;
        int64_t bc = bc0 * bc0;
        int32_t bs_x10000 = (int32_t)(bn * 10000 / (bn + bc));
        gain_x100 += cfg->boost_x100 * bs_x10000 / 10000;
    }

    return gain_x100;
}

static inline int32_t pointer_accel_apply(int32_t value, int32_t gain_x100, int16_t *remainder) {
    int32_t total = value * gain_x100;
    if (remainder) {
        total += *remainder;
    }
    int32_t out = total / 100;
    if (remainder) {
        *remainder = (int16_t)(total % 100);
    }
    if (out > INT16_MAX) {
        out = INT16_MAX;
    } else if (out < INT16_MIN) {
        out = INT16_MIN;
    }
    return out;
}

/* Process one X event. sync != 0 means no Y event follows (y == 0). */
static inline int32_t pointer_accel_step_x(const struct pointer_accel_config *cfg,
                                           struct pointer_accel_state *st, int64_t now_ms,
                                           int32_t x, bool sync, int16_t *remainder) {
    int64_t dt = (st->last_report_time == 0) ? 0 : now_ms - st->last_report_time;
    st->last_report_time = now_ms;

    int32_t est_y_abs = sync ? 0 : st->prev_y_abs;
    st->cur_gain_x100 = pointer_accel_gain_x100(cfg, abs(x) + est_y_abs, dt);
    st->cur_x_time = now_ms;
    st->expect_y = !sync;
    if (sync) {
        st->prev_y_abs = 0;
    }

    return pointer_accel_apply(x, st->cur_gain_x100, remainder);
}

/* Process one Y event. A Y arriving more than 2 ms after its X is
 * treated as a Y-only report (x == 0): the paired Y is emitted by the
 * driver in the same report, so a late Y means the chain changed
 * mid-report (layer switch) or the X went to another override. */
static inline int32_t pointer_accel_step_y(const struct pointer_accel_config *cfg,
                                           struct pointer_accel_state *st, int64_t now_ms,
                                           int32_t y, int16_t *remainder) {
    int32_t gain_x100;
    if (st->expect_y && now_ms - st->cur_x_time <= 2) {
        gain_x100 = st->cur_gain_x100;
    } else {
        int64_t dt = (st->last_report_time == 0) ? 0 : now_ms - st->last_report_time;
        st->last_report_time = now_ms;
        gain_x100 = pointer_accel_gain_x100(cfg, abs(y), dt);
    }
    st->expect_y = false;
    st->prev_y_abs = abs(y);

    return pointer_accel_apply(y, gain_x100, remainder);
}
