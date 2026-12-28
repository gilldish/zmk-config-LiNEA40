/*
 * Persist the nemu-link radio mode (BLE / ESB 2.4GHz) across reboots.
 *
 * Acts like the physical mode switch on commercial keyboards: whatever
 * mode was last selected (explicit &nl_mode 0/1 keys, chord toggle, or
 * dongle-requested BLE return) is saved to settings, and the next boot
 * starts in that mode. BOOT_ESB stays OFF; with no saved value (first
 * boot, settings_reset) the keyboard boots in BLE as before.
 *
 * Compiled on both halves only (CONFIG_ZMK_NEMU_LINK_MODE_SWITCH);
 * the dongle has no mode to persist.
 *
 * This file holds the nemu-link module's single observer slot. On the
 * right half it also forwards every mode_changed call to
 * trackball_rate.c (connection-linked trackball rate), which cannot
 * register its own observer.
 */

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>

#include <zmk/nemu_link/control.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define MODE_SETTINGS_KEY "linea40/mode"

static bool saved_esb;
static bool pending_esb;
static bool save_pending;

static void save_work_handler(struct k_work *work) {
    ARG_UNUSED(work);
    uint8_t value = pending_esb ? 1 : 0;
    int err = settings_save_one(MODE_SETTINGS_KEY, &value, sizeof(value));
    if (err) {
        LOG_ERR("Failed to save nemu-link mode: %d", err);
        return;
    }
    saved_esb = pending_esb;
    save_pending = false;
}
static K_WORK_DEFINE(save_work, save_work_handler);

static void boot_esb_work_handler(struct k_work *work) {
    ARG_UNUSED(work);
    int err = zmk_nemu_link_request_mode(true);
    if (err) {
        LOG_ERR("Failed to restore saved ESB mode: %d", err);
    }
}
static K_WORK_DEFINE(boot_esb_work, boot_esb_work_handler);

#if IS_ENABLED(CONFIG_PMW3610)
extern void linea40_trackball_rate_mode_changed(bool esb, int error);
#endif

static void on_mode_changed(bool esb, int error) {
#if IS_ENABLED(CONFIG_PMW3610)
    /* Forward first: the early return below (mode already saved, e.g.
     * boot-time ESB restore) must not swallow the notification. */
    linea40_trackball_rate_mode_changed(esb, error);
#endif
    if (error != 0) {
        return;
    }
    if (esb == saved_esb && !save_pending) {
        return;
    }
    /* Callback must not block: defer the settings write to a workqueue. */
    pending_esb = esb;
    save_pending = true;
    k_work_submit(&save_work);
}

static const struct zmk_nemu_link_observer mode_observer = {
    .mode_changed = on_mode_changed,
};

static int mode_settings_set(const char *name, size_t len, settings_read_cb read_cb,
                             void *cb_arg) {
    if (strcmp(name, "mode") != 0) {
        return -ENOENT;
    }
    uint8_t value = 0;
    ssize_t read = read_cb(cb_arg, &value, sizeof(value));
    if (read < 0) {
        return (int)read;
    }
    saved_esb = value != 0;
    return 0;
}

static int mode_settings_commit(void) {
    if (saved_esb) {
        LOG_INF("Restoring saved nemu-link mode: ESB (2.4GHz)");
        k_work_submit(&boot_esb_work);
    }
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(linea40_mode, "linea40", NULL, mode_settings_set,
                               mode_settings_commit, NULL);

static int mode_persist_init(void) {
    int err = zmk_nemu_link_register_observer(&mode_observer);
    if (err) {
        LOG_ERR("Failed to register nemu-link mode observer: %d", err);
    }
    return err;
}
/* Register before input starts, per the observer API contract. */
SYS_INIT(mode_persist_init, APPLICATION, 90);
