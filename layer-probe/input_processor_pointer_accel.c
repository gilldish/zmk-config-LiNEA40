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

#if IS_ENABLED(CONFIG_ZMK_CUSTOM_SETTINGS)
#include <cormoran/zmk/custom_settings.h>

/* Runtime-adjustable acceleration parameters, exposed through the
 * custom-settings subsystem so DYA Studio / a future bridge app can
 * change them without reflashing. Defaults are the devicetree values
 * (instance 0; LiNEA40 has exactly one pointer-accel processor), so
 * with nothing saved the behaviour is identical to before. Values are
 * x100 fixed point, matching the DT property names. */
#define POINTER_ACCEL_SETTINGS_ID "linea40_pointer_accel"

#if IS_ENABLED(CONFIG_ZMK_STUDIO_RPC)
#include <zmk/studio/custom.h>

/* The generic custom-settings ListSettings handler resolves each
 * setting's subsystem id to a registered Studio RPC custom subsystem
 * index and silently drops entries that do not resolve (see
 * setting_to_proto in zmk-feature-custom-settings; the runtime input
 * processor module documents the same requirement for its
 * "cormoran_rip" id). Registering a same-named subsystem is therefore
 * required for these settings to appear in DYA Studio at all. The
 * handler itself handles nothing: editing goes through the generic
 * custom-settings RPC surface, exactly like the sample settings in
 * zmk-feature-custom-settings (zmk_config_sample).
 *
 * Where these six settings are visible in DYA Studio (verified
 * against cormoran/dya-studio sources, 2026-12-15): Settings tab ->
 * "Advanced Settings" (collapsed by default; expanding it triggers
 * the unscoped ListSettings load) -> the "linea40_pointer_accel"
 * section. They do NOT appear on the Trackball page: that page's
 * custom-settings list is scoped to the PMW3610 driver's
 * "cormoran__pmw3610" identifier only, next to the runtime input
 * processor ("mouse") controls. The Custom Subsystems page only
 * lists subsystem cards and links to their Web UI; it does not edit
 * settings itself.
 *
 * The UI URL therefore points at the generic custom-settings web
 * editor (the same URL the cormoran_custom_settings subsystem
 * advertises), so the Custom Subsystems card for this subsystem
 * links to a page that can actually list/edit these settings
 * (grouped under "linea40_pointer_accel") instead of showing
 * "No web UI available for this subsystem." */
static struct zmk_rpc_custom_subsystem_meta pointer_accel_custom_settings_meta = {
    ZMK_RPC_CUSTOM_SUBSYSTEM_UI_URLS("https://cormoran.github.io/zmk-feature-custom-settings/"),
    .security = ZMK_STUDIO_RPC_HANDLER_UNSECURED,
};

static bool linea40_pointer_accel_handle_request(const zmk_custom_CallRequest *req,
                                                  pb_callback_t *res) {
    ARG_UNUSED(req);
    ARG_UNUSED(res);
    return false;
}

ZMK_RPC_CUSTOM_SUBSYSTEM(linea40_pointer_accel, &pointer_accel_custom_settings_meta,
                         linea40_pointer_accel_handle_request);
#endif /* CONFIG_ZMK_STUDIO_RPC */
#define POINTER_ACCEL_SETTING(_name, _key, _default, _lo, _hi)                                    \
    ZMK_CUSTOM_SETTING_DEFINE(_name, POINTER_ACCEL_SETTINGS_ID, _key,                             \
                              ZMK_CUSTOM_SETTING_VALUE_TYPE_INT32,                                 \
                              ZMK_CUSTOM_SETTING_VALUE_INT32(_default),                            \
                              ZMK_CUSTOM_SETTING_CONFIDENTIALITY_RPC_PUBLIC,                       \
                              ZMK_CUSTOM_SETTING_PERMISSION_UNSECURE,                              \
                              ZMK_CUSTOM_SETTING_PERMISSION_SECURE,                                \
                              ZMK_CUSTOM_SETTING_RANGE_INT32(_lo, _hi))
POINTER_ACCEL_SETTING(pointer_accel_setting_low_gain, "low_gain_x100",
                      DT_INST_PROP(0, low_gain_x100), 10, 200);
POINTER_ACCEL_SETTING(pointer_accel_setting_max_gain, "max_gain_x100",
                      DT_INST_PROP(0, max_gain_x100), 10, 400);
POINTER_ACCEL_SETTING(pointer_accel_setting_center, "center_x100", DT_INST_PROP(0, center_x100),
                      10, 1000);
POINTER_ACCEL_SETTING(pointer_accel_setting_boost, "boost_x100", DT_INST_PROP_OR(0, boost_x100, 0),
                      0, 200);
POINTER_ACCEL_SETTING(pointer_accel_setting_boost_center, "boost_center_x100",
                      DT_INST_PROP_OR(0, boost_center_x100, 400), 50, 2000);
POINTER_ACCEL_SETTING(pointer_accel_setting_exponent, "exponent", 2, 1, 3);

static int32_t pointer_accel_read_setting(const char *key, int32_t fallback) {
    struct zmk_custom_setting_value value;
    if (zmk_custom_setting_read_by_key(POINTER_ACCEL_SETTINGS_ID, key, &value) != 0 ||
        value.type != ZMK_CUSTOM_SETTING_VALUE_TYPE_INT32) {
        return fallback;
    }
    return value.int32_value;
}

/* Effective config: DT defaults overlaid with any saved runtime values. */
static struct pointer_accel_config
pointer_accel_effective_config(const struct pointer_accel_config *dt_cfg) {
    struct pointer_accel_config cfg = *dt_cfg;
    cfg.low_gain_x100 = pointer_accel_read_setting("low_gain_x100", cfg.low_gain_x100);
    cfg.max_gain_x100 = pointer_accel_read_setting("max_gain_x100", cfg.max_gain_x100);
    cfg.center_x100 = pointer_accel_read_setting("center_x100", cfg.center_x100);
    cfg.boost_x100 = pointer_accel_read_setting("boost_x100", cfg.boost_x100);
    cfg.boost_center_x100 =
        pointer_accel_read_setting("boost_center_x100", cfg.boost_center_x100);
    cfg.exponent = pointer_accel_read_setting("exponent", 2);
    /* Defensive clamps: write-time range validation should keep saved
     * values inside these bounds, but a stale out-of-range value must
     * never reach a division. */
    cfg.low_gain_x100 = CLAMP(cfg.low_gain_x100, 10, 200);
    cfg.max_gain_x100 = CLAMP(cfg.max_gain_x100, 10, 400);
    cfg.center_x100 = CLAMP(cfg.center_x100, 10, 1000);
    cfg.boost_x100 = CLAMP(cfg.boost_x100, 0, 200);
    cfg.boost_center_x100 = CLAMP(cfg.boost_center_x100, 50, 2000);
    cfg.exponent = CLAMP(cfg.exponent, 1, 3);
    return cfg;
}
#endif /* CONFIG_ZMK_CUSTOM_SETTINGS */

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
#if IS_ENABLED(CONFIG_ZMK_CUSTOM_SETTINGS)
    struct pointer_accel_config logic = pointer_accel_effective_config(&cfg->logic);
#else
    const struct pointer_accel_config logic = cfg->logic;
#endif

    if (event->code == INPUT_REL_X) {
        event->value = pointer_accel_step_x(&logic, &data->state, now, event->value,
                                            event->sync != 0, remainder);
    } else if (event->code == INPUT_REL_Y) {
        event->value = pointer_accel_step_y(&logic, &data->state, now, event->value, remainder);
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
