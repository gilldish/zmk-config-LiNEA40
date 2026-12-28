/*
 * Connection-linked trackball report rate (right half only).
 *
 * The PMW3610 RUN sampling interval is selected by the low nibble of the
 * PERFORMANCE register (0x11): 0x0D = 4ms sampling (250Hz), 0x00 = 8ms
 * sampling (125Hz). The cormoran driver never writes the low nibble, so
 * the sensor stays at its power-up default (8ms) and the software
 * report_interval_min thinning cannot raise the effective rate above
 * 125Hz on its own.
 *
 * Policy: ESB (2.4GHz dongle) or USB HID connection -> 250Hz;
 * Bluetooth -> 125Hz (battery saving; BLE connection interval is the
 * bottleneck there anyway). This module is authoritative for
 * report_interval_min_ms as well (4ms fast / 8ms slow); a DYA-saved
 * value is overridden on boot and on every mode/USB change.
 *
 * The upper nibble of PERFORMANCE (force-awake) is preserved.
 *
 * Mode notifications arrive via mode_persist.c, not a directly
 * registered observer: the nemu-link module has a single observer
 * slot, already taken by mode_persist (APPLICATION 90). Registering
 * here as well fails with -EALREADY and mode changes would never
 * arrive (USB direct still worked via the ZMK USB listener, which
 * masked this). mode_persist forwards every mode_changed call to
 * linea40_trackball_rate_mode_changed() on the right half.
 */

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <zmk/event_manager.h>
#include <zmk/events/usb_conn_state_changed.h>
#include <zmk/nemu_link/control.h>
#include <zmk/usb.h>

#include <cormoran/pmw3610/pmw3610_api.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define PMW3610_REG_PERFORMANCE 0x11
#define PERFORMANCE_LOW_250HZ 0x0D
#define PERFORMANCE_LOW_125HZ 0x00

static bool esb_mode;
static bool usb_hid;

static void apply_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(apply_work, apply_work_handler);

static void apply_work_handler(struct k_work *work) {
    ARG_UNUSED(work);
    if (pmw3610_device_count() == 0) {
        return;
    }
    const struct device *dev = pmw3610_get_device(0);
    if (dev == NULL || !pmw3610_is_ready(dev)) {
        /* Sensor async init (power-up reset) not finished yet; retry. */
        k_work_reschedule(&apply_work, K_MSEC(100));
        return;
    }
    bool fast = esb_mode || usb_hid;
    uint8_t value = 0;
    int err = pmw3610_read_register(dev, PMW3610_REG_PERFORMANCE, &value);
    if (err) {
        LOG_ERR("trackball_rate: PERFORMANCE read failed: %d", err);
        return;
    }
    uint8_t target = (value & 0xF0) | (fast ? PERFORMANCE_LOW_250HZ : PERFORMANCE_LOW_125HZ);
    if (target != value) {
        err = pmw3610_write_register(dev, PMW3610_REG_PERFORMANCE, target);
        if (err) {
            LOG_ERR("trackball_rate: PERFORMANCE write failed: %d", err);
            return;
        }
    }
    err = pmw3610_set_report_interval_min(dev, fast ? 4 : 8);
    if (err) {
        LOG_ERR("trackball_rate: report_interval set failed: %d", err);
        return;
    }
    LOG_INF("trackball_rate: %s (PERFORMANCE 0x%02x -> 0x%02x)", fast ? "250Hz" : "125Hz", value,
            target);
}

static void schedule_apply(void) {
    k_work_reschedule(&apply_work, K_NO_WAIT);
}

/* Called by mode_persist.c's observer (the module's only observer
 * slot); see the file header. */
void linea40_trackball_rate_mode_changed(bool esb, int error) {
    if (error != 0) {
        return;
    }
    esb_mode = esb;
    schedule_apply();
}

static int usb_conn_changed(const zmk_event_t *eh) {
    const struct zmk_usb_conn_state_changed *ev = as_zmk_usb_conn_state_changed(eh);
    if (ev == NULL) {
        return 0;
    }
    usb_hid = ev->conn_state == ZMK_USB_CONN_HID;
    schedule_apply();
    return 0;
}
ZMK_LISTENER(trackball_rate_usb, usb_conn_changed);
ZMK_SUBSCRIPTION(trackball_rate_usb, zmk_usb_conn_state_changed);

static int trackball_rate_init(void) {
    usb_hid = zmk_usb_get_conn_state() == ZMK_USB_CONN_HID;
    esb_mode = zmk_nemu_link_owns_radio();
    /* Boot mode is BLE unless mode_persist restores ESB (the forwarded
     * mode_changed will fire then). Apply once sensor init completes. */
    k_work_schedule(&apply_work, K_MSEC(500));
    return 0;
}
SYS_INIT(trackball_rate_init, APPLICATION, 91);
