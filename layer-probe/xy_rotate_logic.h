/*
 * Copyright (c) 2026
 * SPDX-License-Identifier: MIT
 *
 * Pure logic for the clockwise XY rotation input processor,
 * shared with the host-side numeric test (layer-probe/tests/).
 *
 * Reproduces the old trackball-20cw patch on main (which patched the
 * ZMK input listener): screen Y increases downward, so positive
 * angles rotate
 * clockwise, fractional remainders carried to the next report.
 * NOTE: the patch is named "20cw" and its comment says 20 degrees,
 * but its Q15 coefficients (cos=32270, sin=5690) are cos/sin of
 * 10 degrees. This processor keeps the coefficients verbatim to
 * reproduce the current firmware's actual behaviour; changing to a
 * true 20 degrees (30792/11207) would change the feel and needs a
 * separate user decision.
 *
 * Why not an existing processor:
 * - zip_xy_transform only swaps/inverts axes (90-degree steps).
 * - The runtime input processor has arbitrary-angle rotation, but it
 *   zeroes the first axis event of a pair and only emits the second
 *   axis' rotated component. The cormoran PMW3610 emits X first, so
 *   the rotated X component would be lost entirely (and it has no
 *   remainder carry). Verified in
 *   zmk-module-runtime-input-processor/src/pointing/
 *   input_processor_runtime.c (rotation block).
 *
 * Difference forced by the input-processor API: at X time the current
 * Y is unknown, so x' = cos*x - sin*prev_y uses the previous report's
 * y. The summed x displacement error telescopes to at most one
 * report's sin*|y|; steady motion is exact from the second report on.
 * Single-axis reports (the driver omits a zero axis) are recognised
 * via the sync flag: the missing axis is 0, and the cross component
 * (sin*x for X-only, -sin*y for Y-only) is accumulated in Q15 pending
 * state and added to the next event of that axis, so total
 * displacement is preserved. If movement stops during a long
 * single-axis run, the pending cross component stays undelivered
 * until the next movement on that axis (documented approximation;
 * see phase3 notes).
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#define XY_ROTATE_SCALE 32768
#define XY_ROTATE_COS 32270 /* cos(10 deg) * 32768, verbatim from old patch */
#define XY_ROTATE_SIN 5690  /* sin(10 deg) * 32768, verbatim from old patch */

struct xy_rotate_state {
    int32_t prev_y;        /* raw y input of the previous report */
    int32_t cur_x;         /* raw x input awaiting its paired Y */
    int64_t cur_x_time;    /* ms when cur_x arrived */
    bool have_cur_x;
    int64_t pending_x_q15; /* undelivered x' from Y-only reports */
    int64_t pending_y_q15; /* undelivered y' from X-only reports */
    int32_t rem_x_q15;     /* fractional remainder, |rem| < SCALE */
    int32_t rem_y_q15;
};

static inline int32_t xy_rotate_emit(int64_t total_q15, int32_t *remainder) {
    int64_t out = total_q15 / XY_ROTATE_SCALE;
    *remainder = (int32_t)(total_q15 % XY_ROTATE_SCALE);
    if (out > INT16_MAX) {
        out = INT16_MAX;
    } else if (out < INT16_MIN) {
        out = INT16_MIN;
    }
    return (int32_t)out;
}

/* Process one X event. sync != 0 means no Y event follows (y == 0). */
static inline int32_t xy_rotate_step_x(struct xy_rotate_state *st, int64_t now_ms, int32_t x,
                                       bool sync) {
    int64_t rot_x_q15;
    if (sync) {
        rot_x_q15 = (int64_t)XY_ROTATE_COS * x;
        st->pending_y_q15 += (int64_t)XY_ROTATE_SIN * x;
        st->prev_y = 0;
        st->have_cur_x = false;
    } else {
        rot_x_q15 = (int64_t)XY_ROTATE_COS * x - (int64_t)XY_ROTATE_SIN * st->prev_y;
        st->cur_x = x;
        st->cur_x_time = now_ms;
        st->have_cur_x = true;
    }

    int64_t total_q15 = rot_x_q15 + st->pending_x_q15 + st->rem_x_q15;
    st->pending_x_q15 = 0;
    return xy_rotate_emit(total_q15, &st->rem_x_q15);
}

/* Process one Y event. A Y arriving more than 2 ms after its X is
 * treated as Y-only (x == 0), same rationale as the accel processor. */
static inline int32_t xy_rotate_step_y(struct xy_rotate_state *st, int64_t now_ms, int32_t y) {
    int64_t rot_y_q15;
    if (st->have_cur_x && now_ms - st->cur_x_time <= 2) {
        rot_y_q15 = (int64_t)XY_ROTATE_SIN * st->cur_x + (int64_t)XY_ROTATE_COS * y;
        st->have_cur_x = false;
    } else {
        rot_y_q15 = (int64_t)XY_ROTATE_COS * y;
        st->pending_x_q15 += -(int64_t)XY_ROTATE_SIN * y;
    }
    st->prev_y = y;

    int64_t total_q15 = rot_y_q15 + st->pending_y_q15 + st->rem_y_q15;
    st->pending_y_q15 = 0;
    return xy_rotate_emit(total_q15, &st->rem_y_q15);
}
