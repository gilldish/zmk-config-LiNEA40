/*
 * Copyright (c) 2026
 * SPDX-License-Identifier: MIT
 *
 * Clockwise XY rotation input processor (old patch coefficients),
 * replacing
 * the old trackball-20cw patch on main. The math lives in
 * xy_rotate_logic.h
 * so the host test can run the exact same code. Instantiate one node
 * per listener chain (base / snipe) so their state stays separate.
 */

#define DT_DRV_COMPAT zmk_input_processor_xy_rotate

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <drivers/input_processor.h>

#include <zephyr/logging/log.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#include "xy_rotate_logic.h"

struct xy_rotate_dev_config {
    uint8_t type;
};

struct xy_rotate_dev_data {
    struct xy_rotate_state state;
};

static int xy_rotate_handle_event(const struct device *dev, struct input_event *event,
                                  uint32_t param1, uint32_t param2,
                                  struct zmk_input_processor_state *state) {
    const struct xy_rotate_dev_config *cfg = dev->config;
    struct xy_rotate_dev_data *data = dev->data;

    if (event->type != cfg->type) {
        return ZMK_INPUT_PROC_CONTINUE;
    }

    int64_t now = k_uptime_get();

    if (event->code == INPUT_REL_X) {
        event->value = xy_rotate_step_x(&data->state, now, event->value, event->sync != 0);
    } else if (event->code == INPUT_REL_Y) {
        event->value = xy_rotate_step_y(&data->state, now, event->value);
    }

    return ZMK_INPUT_PROC_CONTINUE;
}

static struct zmk_input_processor_driver_api xy_rotate_driver_api = {
    .handle_event = xy_rotate_handle_event,
};

#define XY_ROTATE_INST(n)                                                                          \
    static struct xy_rotate_dev_data xy_rotate_data_##n = {};                                      \
    static const struct xy_rotate_dev_config xy_rotate_config_##n = {                              \
        .type = DT_INST_PROP_OR(n, type, INPUT_EV_REL),                                            \
    };                                                                                             \
    DEVICE_DT_INST_DEFINE(n, NULL, NULL, &xy_rotate_data_##n, &xy_rotate_config_##n, POST_KERNEL,   \
                          CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &xy_rotate_driver_api);

DT_INST_FOREACH_STATUS_OKAY(XY_ROTATE_INST)
