/*
 * Copyright (c) 2026
 * SPDX-License-Identifier: MIT
 *
 * Speed-based pointer acceleration input processor. Reproduces the
 * gain curve that used to live in the PMW3610 driver fork (MOVE mode
 * only; snipe/scroll were unaccelerated, which the listener override
 * chains preserve by only placing this processor in the base chain).
 * The math lives in pointer_accel_logic.h so the host test can run
 * the exact same code.
 */

#define DT_DRV_COMPAT zmk_input_processor_pointer_accel

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <drivers/input_processor.h>

#include <zephyr/logging/log.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#include "pointer_accel_logic.h"

struct pointer_accel_dev_config {
    uint8_t type;
    struct pointer_accel_config logic;
};

struct pointer_accel_dev_data {
    struct pointer_accel_state state;
};

static int pointer_accel_handle_event(const struct device *dev, struct input_event *event,
                                      uint32_t param1, uint32_t param2,
                                      struct zmk_input_processor_state *state) {
    const struct pointer_accel_dev_config *cfg = dev->config;
    struct pointer_accel_dev_data *data = dev->data;

    if (event->type != cfg->type) {
        return ZMK_INPUT_PROC_CONTINUE;
    }

    int16_t *remainder = state ? state->remainder : NULL;
    int64_t now = k_uptime_get();

    if (event->code == INPUT_REL_X) {
        event->value = pointer_accel_step_x(&cfg->logic, &data->state, now, event->value,
                                            event->sync != 0, remainder);
    } else if (event->code == INPUT_REL_Y) {
        event->value =
            pointer_accel_step_y(&cfg->logic, &data->state, now, event->value, remainder);
    }

    return ZMK_INPUT_PROC_CONTINUE;
}

static struct zmk_input_processor_driver_api pointer_accel_driver_api = {
    .handle_event = pointer_accel_handle_event,
};

#define POINTER_ACCEL_INST(n)                                                                      \
    static struct pointer_accel_dev_data pointer_accel_data_##n = {};                              \
    static const struct pointer_accel_dev_config pointer_accel_config_##n = {                      \
        .type = DT_INST_PROP_OR(n, type, INPUT_EV_REL),                                            \
        .logic =                                                                                   \
            {                                                                                      \
                .low_gain_x100 = DT_INST_PROP(n, low_gain_x100),                                   \
                .max_gain_x100 = DT_INST_PROP(n, max_gain_x100),                                   \
                .center_x100 = DT_INST_PROP(n, center_x100),                                       \
                .boost_x100 = DT_INST_PROP_OR(n, boost_x100, 0),                                   \
                .boost_center_x100 = DT_INST_PROP_OR(n, boost_center_x100, 400),                   \
            },                                                                                     \
    };                                                                                             \
    DEVICE_DT_INST_DEFINE(n, NULL, NULL, &pointer_accel_data_##n, &pointer_accel_config_##n,       \
                          POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,                        \
                          &pointer_accel_driver_api);

DT_INST_FOREACH_STATUS_OKAY(POINTER_ACCEL_INST)
