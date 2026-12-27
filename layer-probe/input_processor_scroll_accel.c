/*
 * Copyright (c) 2026
 * SPDX-License-Identifier: MIT
 *
 * Speed-based acceleration for trackball scrolling. Applied to the X/Y
 * events before the XY-to-scroll mapper: the gain follows a smooth
 * Hill curve s = v^2 / (v^2 + c^2) of the smoothed movement speed,
 * interpolating between the low-speed gain and the maximum gain.
 * Fractional remainders are carried over via the processor state.
 */

#define DT_DRV_COMPAT zmk_input_processor_scroll_accel

#include <stdlib.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <drivers/input_processor.h>

#include <zephyr/logging/log.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

struct scroll_accel_config {
    uint8_t type;
    bool rate_mode;
    uint16_t low_gain_x100;
    uint16_t max_gain_x100;
    uint16_t center_x100;
    uint16_t smoothing_alpha_x100;
    bool first_report_sample;
    size_t codes_len;
    uint16_t codes[];
};

struct scroll_accel_data {
    int64_t last_time;
    int32_t speed_x100;
};

static int scroll_accel_handle_event(const struct device *dev, struct input_event *event,
                                     uint32_t param1, uint32_t param2,
                                     struct zmk_input_processor_state *state) {
    const struct scroll_accel_config *cfg = dev->config;
    struct scroll_accel_data *data = dev->data;

    if (event->type != cfg->type) {
        return ZMK_INPUT_PROC_CONTINUE;
    }

    bool match = false;
    for (int i = 0; i < cfg->codes_len; i++) {
        if (cfg->codes[i] == event->code) {
            match = true;
            break;
        }
    }
    if (!match || event->value == 0) {
        return ZMK_INPUT_PROC_CONTINUE;
    }

    int64_t now = k_uptime_get();
    int64_t dt = (data->last_time == 0) ? 0 : now - data->last_time;
    data->last_time = now;

    if (cfg->rate_mode && dt > 100) {
        /* Long pause between detents: the spin has clearly stopped,
         * so forget the previous speed estimate. */
        data->speed_x100 = 0;
    }

    if (dt > 0 && dt <= 100) {
        int32_t sample;
        if (cfg->rate_mode) {
            /* Wheel events from a detented encoder: one event per detent,
             * so the speed signal is the event rate (events/sec, x100).
             * Clamp dt so multi-tick bursts from a single detent do not
             * read as an impossibly fast spin. */
            int64_t dtc = (dt < 15) ? 15 : dt;
            sample = (int32_t)(100000 / dtc);
        } else {
            sample = (int32_t)(abs(event->value) * 100 / dt);
        }
        int32_t alpha = cfg->smoothing_alpha_x100;
        data->speed_x100 = (data->speed_x100 == 0)
                               ? sample
                               : (data->speed_x100 * (100 - alpha) + sample * alpha) / 100;
    } else if (cfg->first_report_sample && !cfg->rate_mode) {
        /* First report after a long pause (or ever): estimate the speed
         * from this report alone, assuming the nominal 8ms report
         * interval, instead of applying the stale/low gain to the
         * initial flick movement. */
        data->speed_x100 = (int32_t)(abs(event->value) * 100 / 8);
    }

    int64_t v = data->speed_x100;
    int64_t c = cfg->center_x100;
    int32_t s_x10000 = (int32_t)(v * v * 10000 / (v * v + c * c));
    int32_t gain_x100 = cfg->low_gain_x100 +
                        (cfg->max_gain_x100 - cfg->low_gain_x100) * s_x10000 / 10000;

    int32_t total = event->value * gain_x100;
    if (state && state->remainder) {
        total += *state->remainder;
    }
    event->value = (int16_t)(total / 100);
    if (state && state->remainder) {
        *state->remainder = (int16_t)(total % 100);
    }

    return ZMK_INPUT_PROC_CONTINUE;
}

static struct zmk_input_processor_driver_api scroll_accel_driver_api = {
    .handle_event = scroll_accel_handle_event,
};

#define SCROLL_ACCEL_INST(n)                                                                       \
    static struct scroll_accel_data scroll_accel_data_##n = {};                                    \
    static const struct scroll_accel_config scroll_accel_config_##n = {                            \
        .type = DT_INST_PROP(n, type),                                                             \
        .rate_mode = DT_INST_PROP_OR(n, rate_mode, false),                                          \
        .low_gain_x100 = DT_INST_PROP(n, low_gain_x100),                                           \
        .max_gain_x100 = DT_INST_PROP(n, max_gain_x100),                                           \
        .center_x100 = DT_INST_PROP(n, center_x100),                                               \
        .smoothing_alpha_x100 = DT_INST_PROP_OR(n, smoothing_alpha_x100, 50),                      \
        .first_report_sample = DT_INST_PROP_OR(n, first_report_sample, false),                     \
        .codes_len = DT_INST_PROP_LEN(n, codes),                                                   \
        .codes = DT_INST_PROP(n, codes),                                                           \
    };                                                                                             \
    DEVICE_DT_INST_DEFINE(n, NULL, NULL, &scroll_accel_data_##n, &scroll_accel_config_##n,         \
                          POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,                        \
                          &scroll_accel_driver_api);

DT_INST_FOREACH_STATUS_OKAY(SCROLL_ACCEL_INST)
