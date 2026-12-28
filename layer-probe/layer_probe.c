/*
 * Layer probe for the LiNEA40 keymap display companion app.
 *
 * Exposes a small custom BLE GATT service that lets a host app follow the
 * keyboard state in real time:
 *
 *   Service        48cde4f1-f365-4d41-9c39-75699c509e5c
 *   Layer (legacy) 48cde4f2-f365-4d41-9c39-75699c509e5c
 *                    READ | NOTIFY, 1 byte: highest active layer.
 *                    (Kept byte-compatible with the original probe.)
 *   State          48cde4f3-f365-4d41-9c39-75699c509e5c
 *                    READ | NOTIFY, 3 bytes:
 *                      [0] highest active layer
 *                      [1] central battery level, percent (0-100)
 *                      [2] peripheral battery level, percent (0-100),
 *                          0xFF when unknown (not connected / not fetched yet)
 *                    Notified on layer changes and on battery changes of
 *                    either half.
 *   Key event      48cde4f4-f365-4d41-9c39-75699c509e5c
 *                    NOTIFY only, 3 bytes:
 *                      [0] 0x03 (message type)
 *                      [1] key position
 *                      [2] 1 = pressed, 0 = released
 *                    Sent only for positions whose resolved binding is a
 *                    hold-tap behavior (&lt, &mt and custom hold-taps), so
 *                    the host app can light those keys immediately, before
 *                    the hold-tap decides between its tap and hold actions.
 *                    (Ordinary keys are visible to the host as regular HID
 *                    input and need no extra signal.)
 *
 *   Resolution dbg 48cde4f5-f365-4d41-9c39-75699c509e5c
 *                    READ, UTF-8 text snapshot of the Resolution
 *                    Multiplier diagnostic ring log recorded in the
 *                    merged base (feature-report writes/reads and
 *                    Bluetooth connect/disconnect/security events
 *                    with timestamps and held values). Diagnostic
 *                    for the BLE scroll-jump-after-sleep/resume
 *                    investigation (2026-12-15); observation only.
 *                    This reuses the UUID of the former
 *                    reconnect-debug characteristic (removed in
 *                    phase 3 together with its recording code) so
 *                    the display app's existing f5 polling path
 *                    (read every 5 s, append to debug.log on change)
 *                    picks it up unchanged. Remove together with
 *                    the base-side recording once the mechanism is
 *                    identified.
 *
 * When the keyboard is used over USB, the same information is sent on a
 * second, vendor-defined HID interface (device HID_1, usage page 0xFF60,
 * usage 0x61, 32-byte input reports, requires
 * CONFIG_USB_HID_DEVICE_COUNT=2) as typed messages:
 *   [0x01, layer]
 *   [0x02, battery_central, battery_peripheral]
 *   [0x03, position, state]   (same format as the BLE key event above)
 *   [0x04, kind, left_transport, right_transport]
 *        kind: 0 = right half (BLE/USB central), 1 = nemu-link dongle
 *        transport: 0 = unknown/not seen, 1 = BLE, 2 = USB, 3 = 2.4GHz (ESB)
 * The messages are zero-padded to the full 32-byte report size.
 *
 * On the nemu-link dongle (no Bluetooth) only this USB raw-HID channel
 * runs; the GATT service and the f5 diagnostic are compiled out. Battery
 * bytes then carry [right, left] from the two ESB peripherals
 * (source 1 = right, source 0 = left), matching the app's
 * central=right / peripheral=left display.
 */

#include <stdio.h>
#include <string.h>

#include <zephyr/device.h>
#if IS_ENABLED(CONFIG_BT)
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#endif
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include <zmk/battery.h>
#include <zmk/behavior.h>
#if IS_ENABLED(CONFIG_ZMK_BLE)
#include <zmk/ble.h>
#endif
#include <zmk/event_manager.h>
#include <zmk/events/battery_state_changed.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/keymap.h>
#include <zmk/matrix.h>
#if IS_ENABLED(CONFIG_ZMK_POINTING_SMOOTH_SCROLLING)
#include <zmk/pointing/resolution_multipliers.h>
#endif /* CONFIG_ZMK_POINTING_SMOOTH_SCROLLING */

#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING)
#include <zmk/split/central.h>
#endif /* CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING */

#if IS_ENABLED(CONFIG_BOARD_NEMU_LINK_DONGLE)
#include <zmk/nemu_link/battery_status.h>
#endif /* CONFIG_BOARD_NEMU_LINK_DONGLE */

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define SERVICE_UUID BT_UUID_128_ENCODE(0x48cde4f1, 0xf365, 0x4d41, 0x9c39, 0x75699c509e5c)
#define LAYER_UUID   BT_UUID_128_ENCODE(0x48cde4f2, 0xf365, 0x4d41, 0x9c39, 0x75699c509e5c)
#define STATE_UUID   BT_UUID_128_ENCODE(0x48cde4f3, 0xf365, 0x4d41, 0x9c39, 0x75699c509e5c)
#define EVENT_UUID   BT_UUID_128_ENCODE(0x48cde4f4, 0xf365, 0x4d41, 0x9c39, 0x75699c509e5c)
#define DEBUG_UUID   BT_UUID_128_ENCODE(0x48cde4f5, 0xf365, 0x4d41, 0x9c39, 0x75699c509e5c)

#define PROBE_MSG_LAYER     0x01
#define PROBE_MSG_BATTERY   0x02
#define PROBE_MSG_KEY_EVENT 0x03
#define PROBE_MSG_STATUS    0x04

#define PROBE_KIND_RIGHT  0
#define PROBE_KIND_DONGLE 1

#define PROBE_TRANSPORT_UNKNOWN 0
#define PROBE_TRANSPORT_BLE     1
#define PROBE_TRANSPORT_USB     2
#define PROBE_TRANSPORT_ESB     3

#define BATTERY_UNKNOWN 0xFF

/* ------------------------------------------------------------------ */
/* USB raw HID output                                                 */
/* ------------------------------------------------------------------ */

#if IS_ENABLED(CONFIG_ZMK_USB)

#include <zephyr/usb/class/hid.h>
#include <zephyr/usb/class/usb_hid.h>

#include <zmk/hid.h>
#include <zmk/usb.h>

#define PROBE_HID_DEVICE_NAME "HID_1"
#define PROBE_HID_REPORT_SIZE 32
#define PROBE_HID_USAGE       0x61

/* HID_USAGE_PAGE with a two-byte value (the stock HID_USAGE_PAGE macro
 * only emits one data byte, which cannot express vendor page 0xFF60).
 * Same approach as the zmk-raw-hid module. */
#define HID_USAGE_PAGE16(page_lo, page_hi)                                                         \
    HID_ITEM(HID_ITEM_TAG_USAGE_PAGE, HID_ITEM_TYPE_GLOBAL, 2), page_lo, page_hi

static const uint8_t probe_hid_report_desc[] = {
    HID_USAGE_PAGE16(0x60, 0xFF), /* Usage page 0xFF60 (vendor defined) */
    HID_USAGE(PROBE_HID_USAGE),   /* Usage 0x61 */
    HID_COLLECTION(0x01),         /* Application */
    HID_LOGICAL_MIN8(0x00),
    HID_LOGICAL_MAX16(0xFF, 0x00),
    HID_REPORT_SIZE(0x08),
    HID_REPORT_COUNT(PROBE_HID_REPORT_SIZE),
    HID_USAGE(0x01),
    HID_INPUT(ZMK_HID_MAIN_VAL_DATA | ZMK_HID_MAIN_VAL_VAR | ZMK_HID_MAIN_VAL_ABS),
    HID_USAGE(0x02),
    HID_OUTPUT(ZMK_HID_MAIN_VAL_DATA | ZMK_HID_MAIN_VAL_VAR | ZMK_HID_MAIN_VAL_ABS |
               ZMK_HID_MAIN_VAL_NON_VOL),
    HID_END_COLLECTION,
};

static const struct device *probe_hid_dev;

static K_SEM_DEFINE(probe_hid_sem, 1, 1);

static void probe_hid_in_ready_cb(const struct device *dev) {
    ARG_UNUSED(dev);
    k_sem_give(&probe_hid_sem);
}

static const struct hid_ops probe_hid_ops = {
    .int_in_ready = probe_hid_in_ready_cb,
};

static void probe_usb_send(const uint8_t *data, size_t len) {
    if (probe_hid_dev == NULL || !zmk_usb_is_hid_ready()) {
        return;
    }
    if (len > PROBE_HID_REPORT_SIZE) {
        len = PROBE_HID_REPORT_SIZE;
    }
    if (k_sem_take(&probe_hid_sem, K_MSEC(10)) != 0) {
        return; /* Previous transfer still in flight; probe data is best-effort. */
    }

    /* Static, not on the stack: the nRF USB controller DMAs straight out of
     * this buffer and the transfer outlives the call. probe_hid_sem is held
     * until the transfer completes, so only one transfer reads it at once. */
    static uint8_t report[PROBE_HID_REPORT_SIZE];
    memset(report, 0, sizeof(report));
    memcpy(report, data, len);

    int err = hid_int_ep_write(probe_hid_dev, report, sizeof(report), NULL);
    if (err) {
        LOG_DBG("layer probe: raw HID write failed (%d)", err);
        k_sem_give(&probe_hid_sem);
    }
}

static void probe_usb_send_status(void); /* defined with the state below */

static void probe_usb_send_state(const uint8_t state[3]) {
    const uint8_t layer_msg[2] = {PROBE_MSG_LAYER, state[0]};
    const uint8_t battery_msg[3] = {PROBE_MSG_BATTERY, state[1], state[2]};
    probe_usb_send(layer_msg, sizeof(layer_msg));
    probe_usb_send(battery_msg, sizeof(battery_msg));
    probe_usb_send_status();
}

static int probe_usb_hid_init(void) {
    probe_hid_dev = device_get_binding(PROBE_HID_DEVICE_NAME);
    if (probe_hid_dev == NULL) {
        LOG_WRN("layer probe: %s not found (CONFIG_USB_HID_DEVICE_COUNT < 2?), "
                "USB raw HID output disabled",
                PROBE_HID_DEVICE_NAME);
        return 0;
    }

    usb_hid_register_device(probe_hid_dev, probe_hid_report_desc, sizeof(probe_hid_report_desc),
                            &probe_hid_ops);
    usb_hid_init(probe_hid_dev);

    return 0;
}

/* Run just after ZMK's own USB HID init (CONFIG_ZMK_USB_HID_INIT_PRIORITY,
 * default 95). */
SYS_INIT(probe_usb_hid_init, APPLICATION, 96);

#else /* !CONFIG_ZMK_USB */

static inline void probe_usb_send(const uint8_t *data, size_t len) {
    ARG_UNUSED(data);
    ARG_UNUSED(len);
}

static inline void probe_usb_send_state(const uint8_t state[3]) { ARG_UNUSED(state); }
static inline void probe_usb_send_status(void) {}

#endif /* CONFIG_ZMK_USB */

/* ------------------------------------------------------------------ */
/* State (layer + batteries)                                          */
/* ------------------------------------------------------------------ */

/* Last peripheral battery levels by split source, in percent.
 * BATTERY_UNKNOWN until that peripheral has reported once.
 * Right half: source 0 = left. Dongle: source 0 = left, source 1 = right. */
static uint8_t peripheral_battery_level[2] = {BATTERY_UNKNOWN, BATTERY_UNKNOWN};

#if IS_ENABLED(CONFIG_BOARD_NEMU_LINK_DONGLE)
/* Split sources (0 = left, 1 = right) that have sent a key position
 * event to this dongle. Battery levels alone cannot express "this half
 * is on ESB now": the level is remembered forever once reported, and a
 * peripheral battery event only fires when the level changes, so a
 * half joining ESB on its own (e.g. left chord while the right half
 * is powered off) produced no status report at all and the display
 * app stayed at 未接続. A position event is direct evidence that the
 * source is reaching the dongle over ESB. */
static uint8_t dongle_source_seen_mask;

/* Last status tuple handed to the app, so position events only trigger
 * a re-send when the per-half transports actually change (no periodic
 * traffic, no per-keypress reports). */
static uint8_t dongle_last_status[2] = {PROBE_TRANSPORT_UNKNOWN, PROBE_TRANSPORT_UNKNOWN};

static void probe_dongle_maybe_send_state(void);
extern struct k_work state_work;

static void probe_dongle_transports(uint8_t transports[2]) {
    /* Connected mask from the nemu-link module: set from fresh
     * authenticated STATE snapshots, cleared on link disconnect.
     * This is what lets a powered-off / departed half read as
     * unknown instead of keeping its stale ESB claim. */
    uint8_t battery_status[NEMU_LINK_BATTERY_STATUS_SIZE];
    nemu_link_battery_status_get(battery_status);
    const uint8_t known_mask = battery_status[3];
    const uint8_t connected_mask = battery_status[4];

    for (uint8_t source = 0; source < 2; source++) {
        if (connected_mask & BIT(source)) {
            transports[source] = PROBE_TRANSPORT_ESB;
        } else if (known_mask & BIT(source)) {
            /* Known to the module but not connected: this half has
             * left ESB (powered off, switched to BLE, out of range).
             * Report unknown rather than the stale ESB claim, even
             * if it sent key events earlier. */
            transports[source] = PROBE_TRANSPORT_UNKNOWN;
        } else {
            /* Module has no battery snapshot for this source yet;
             * a key event reaching the dongle is still direct
             * evidence of an ESB link. */
            transports[source] = (dongle_source_seen_mask & BIT(source))
                                     ? PROBE_TRANSPORT_ESB
                                     : PROBE_TRANSPORT_UNKNOWN;
        }
    }
}
#endif /* CONFIG_BOARD_NEMU_LINK_DONGLE */

static uint8_t probe_peripheral_battery(uint8_t source) {
#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING)
    uint8_t level;
    if (source < ARRAY_SIZE(peripheral_battery_level) &&
        zmk_split_central_get_peripheral_battery_level(source, &level) == 0) {
        peripheral_battery_level[source] = level;
    }
#endif /* CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING */

    return source < ARRAY_SIZE(peripheral_battery_level) ? peripheral_battery_level[source]
                                                         : BATTERY_UNKNOWN;
}

static void probe_build_state(uint8_t state[3]) {
    state[0] = zmk_keymap_highest_layer_active();
#if IS_ENABLED(CONFIG_BOARD_NEMU_LINK_DONGLE)
    /* Dongle has no battery of its own: [right, left] from ESB sources. */
    state[1] = probe_peripheral_battery(1);
    state[2] = probe_peripheral_battery(0);
#else
    state[1] = zmk_battery_state_of_charge();
    state[2] = probe_peripheral_battery(0);
#endif
}

#if IS_ENABLED(CONFIG_ZMK_USB)
static void probe_usb_send_status(void) {
#if IS_ENABLED(CONFIG_BOARD_NEMU_LINK_DONGLE)
    uint8_t transports[2];
    probe_dongle_transports(transports);
    dongle_last_status[0] = transports[0];
    dongle_last_status[1] = transports[1];
    const uint8_t msg[4] = {
        PROBE_MSG_STATUS, PROBE_KIND_DONGLE, transports[0], transports[1],
    };
#else
    const uint8_t msg[4] = {
        PROBE_MSG_STATUS, PROBE_KIND_RIGHT,
        peripheral_battery_level[0] == BATTERY_UNKNOWN ? PROBE_TRANSPORT_UNKNOWN
                                                       : PROBE_TRANSPORT_BLE,
        zmk_usb_is_hid_ready() ? PROBE_TRANSPORT_USB : PROBE_TRANSPORT_BLE,
    };
#endif
    probe_usb_send(msg, sizeof(msg));
}
#endif /* CONFIG_ZMK_USB */

#if IS_ENABLED(CONFIG_BT)
static ssize_t read_layer(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                          uint16_t len, uint16_t offset) {
    const uint8_t layer = zmk_keymap_highest_layer_active();
    return bt_gatt_attr_read(conn, attr, buf, len, offset, &layer, sizeof(layer));
}

static ssize_t read_state(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                          uint16_t len, uint16_t offset) {
    uint8_t state[3];
    probe_build_state(state);
    return bt_gatt_attr_read(conn, attr, buf, len, offset, state, sizeof(state));
}

/* Resolution Multiplier diagnostic snapshot (f5). The text is
 * regenerated only at offset 0 so a long read returns one consistent
 * snapshot even if a new event is recorded between chunks. */
static ssize_t read_debug(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                          uint16_t len, uint16_t offset) {
    static char debug_text[6144]; /* resdiag + advdiag diagnostic snapshot (2026-12-18, temporary) */
    static int debug_text_len;

    if (offset == 0) {
#if IS_ENABLED(CONFIG_ZMK_POINTING_SMOOTH_SCROLLING)
        debug_text_len = zmk_pointing_resolution_diag_format(debug_text, sizeof(debug_text));
#else
        debug_text_len = snprintf(debug_text, sizeof(debug_text), "resdiag unavailable");
#endif
    }
    return bt_gatt_attr_read(conn, attr, buf, len, offset, debug_text, debug_text_len);
}

/* Storage backing the (notify-only) key event characteristic value. */
static uint8_t key_event_value[3];

BT_GATT_SERVICE_DEFINE(layer_probe,
    BT_GATT_PRIMARY_SERVICE(BT_UUID_DECLARE_128(SERVICE_UUID)),
    BT_GATT_CHARACTERISTIC(BT_UUID_DECLARE_128(LAYER_UUID),
                           BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
                           BT_GATT_PERM_READ_ENCRYPT, read_layer, NULL, NULL),
    BT_GATT_CCC(NULL, BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT),
    BT_GATT_CHARACTERISTIC(BT_UUID_DECLARE_128(STATE_UUID),
                           BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
                           BT_GATT_PERM_READ_ENCRYPT, read_state, NULL, NULL),
    BT_GATT_CCC(NULL, BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT),
    BT_GATT_CHARACTERISTIC(BT_UUID_DECLARE_128(EVENT_UUID), BT_GATT_CHRC_NOTIFY,
                           BT_GATT_PERM_NONE, NULL, NULL, key_event_value),
    BT_GATT_CCC(NULL, BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT),
    BT_GATT_CHARACTERISTIC(BT_UUID_DECLARE_128(DEBUG_UUID), BT_GATT_CHRC_READ,
                           BT_GATT_PERM_READ_ENCRYPT, read_debug, NULL, NULL));

/* Attribute indices of the characteristic values inside the service above:
 * service declaration (0), then per characteristic: declaration, value, CCC. */
#define LAYER_VALUE_ATTR_IDX 2
#define STATE_VALUE_ATTR_IDX 5
#define EVENT_VALUE_ATTR_IDX 8

static void notify_if_subscribed(struct bt_conn *conn, size_t attr_idx, const void *data,
                                 uint16_t len) {
    const struct bt_gatt_attr *value = &layer_probe.attrs[attr_idx];
    if (bt_gatt_is_subscribed(conn, value, BT_GATT_CCC_NOTIFY)) {
        bt_gatt_notify(conn, value, data, len);
    }
}
#endif /* CONFIG_BT */

static void send_state(struct k_work *work) {
    ARG_UNUSED(work);

    uint8_t state[3];
    probe_build_state(state);

    probe_usb_send_state(state);

#if IS_ENABLED(CONFIG_BT)
    struct bt_conn *conn = zmk_ble_active_profile_conn();
    if (!conn) {
        return;
    }

    /* The legacy characteristic only ever carries the layer byte. */
    notify_if_subscribed(conn, LAYER_VALUE_ATTR_IDX, &state[0], 1);
    notify_if_subscribed(conn, STATE_VALUE_ATTR_IDX, state, sizeof(state));

    bt_conn_unref(conn);
#endif
}

K_WORK_DEFINE(state_work, send_state);

static int layer_changed(const zmk_event_t *event) {
    ARG_UNUSED(event);
    k_work_submit(&state_work);
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(layer_probe_layer, layer_changed);
ZMK_SUBSCRIPTION(layer_probe_layer, zmk_layer_state_changed);

static int battery_changed(const zmk_event_t *event) {
    ARG_UNUSED(event);
    k_work_submit(&state_work);
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(layer_probe_battery, battery_changed);
ZMK_SUBSCRIPTION(layer_probe_battery, zmk_battery_state_changed);

static int peripheral_battery_changed(const zmk_event_t *event) {
    const struct zmk_peripheral_battery_state_changed *ev =
        as_zmk_peripheral_battery_state_changed(event);
    if (ev != NULL && ev->source < ARRAY_SIZE(peripheral_battery_level)) {
        peripheral_battery_level[ev->source] = ev->state_of_charge;
    }
    k_work_submit(&state_work);
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(layer_probe_periph_battery, peripheral_battery_changed);
ZMK_SUBSCRIPTION(layer_probe_periph_battery, zmk_peripheral_battery_state_changed);

/* ------------------------------------------------------------------ */
/* Hold-tap key events                                                */
/* ------------------------------------------------------------------ */

/* Device names of every enabled hold-tap behavior instance (&lt, &mt and
 * any hold-taps defined by the keymap itself). Bindings store exactly
 * these names in their behavior_dev field (DEVICE_DT_NAME of the node),
 * so a plain string comparison identifies hold-tap bindings. */
#define HOLD_TAP_BEHAVIOR_NAME(node) DEVICE_DT_NAME(node),
static const char *const hold_tap_behavior_names[] = {
    DT_FOREACH_STATUS_OKAY(zmk_behavior_hold_tap, HOLD_TAP_BEHAVIOR_NAME)};

#if DT_NODE_EXISTS(DT_NODELABEL(trans))
static const char *const transparent_behavior_name = DEVICE_DT_NAME(DT_NODELABEL(trans));
#else
static const char *const transparent_behavior_name = NULL;
#endif

static bool is_hold_tap_behavior(const char *behavior_dev) {
    for (size_t i = 0; i < ARRAY_SIZE(hold_tap_behavior_names); i++) {
        if (strcmp(behavior_dev, hold_tap_behavior_names[i]) == 0) {
            return true;
        }
    }
    return false;
}

/* Resolve a position the same way the keymap does: walk the layer stack
 * from the top, skip inactive layers and transparent bindings; the first
 * remaining binding decides what the position does. */
static bool resolve_position_is_hold_tap(uint32_t position) {
    for (int layer_idx = ZMK_KEYMAP_LAYERS_LEN - 1; layer_idx >= 0; layer_idx--) {
        zmk_keymap_layer_id_t layer_id =
            zmk_keymap_layer_index_to_id((zmk_keymap_layer_index_t)layer_idx);
        if (layer_id == ZMK_KEYMAP_LAYER_ID_INVAL) {
            continue;
        }
        if (!zmk_keymap_layer_active(layer_id)) {
            continue;
        }

        const struct zmk_behavior_binding *binding =
            zmk_keymap_get_layer_binding_at_idx(layer_id, position);
        if (binding == NULL || binding->behavior_dev == NULL) {
            continue;
        }
        if (transparent_behavior_name != NULL &&
            strcmp(binding->behavior_dev, transparent_behavior_name) == 0) {
            continue;
        }

        return is_hold_tap_behavior(binding->behavior_dev);
    }

    return false;
}

struct probe_key_event {
    uint8_t position;
    uint8_t pressed; /* 1 = pressed, 0 = released */
};

K_MSGQ_DEFINE(probe_key_event_msgq, sizeof(struct probe_key_event), 16, 4);

static void send_key_events(struct k_work *work) {
    ARG_UNUSED(work);

    struct probe_key_event item;
    while (k_msgq_get(&probe_key_event_msgq, &item, K_NO_WAIT) == 0) {
        const uint8_t msg[3] = {PROBE_MSG_KEY_EVENT, item.position, item.pressed};

        probe_usb_send(msg, sizeof(msg));

#if IS_ENABLED(CONFIG_BT)
        struct bt_conn *conn = zmk_ble_active_profile_conn();
        if (conn) {
            notify_if_subscribed(conn, EVENT_VALUE_ATTR_IDX, msg, sizeof(msg));
            bt_conn_unref(conn);
        }
#endif
    }
}

K_WORK_DEFINE(key_event_work, send_key_events);

static int position_changed(const zmk_event_t *event) {
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(event);
    if (ev == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    /* Only real key positions are relevant here (this also filters out
     * virtual/sensor positions), and positions must fit the wire format. */
    if (ev->position >= ZMK_KEYMAP_LEN || ev->position > UINT8_MAX) {
        return ZMK_EV_EVENT_BUBBLE;
    }

#if IS_ENABLED(CONFIG_BOARD_NEMU_LINK_DONGLE)
    /* A key event from a split source proves that half is on ESB.
     * Re-send the state when the per-half transports changed since
     * the last report: this covers a half joining ESB alone (no
     * layer/battery event may fire) and the other half having
     * departed (its connected bit cleared) since. Steady typing
     * changes nothing and sends nothing. */
    if (ev->source < 2) {
        dongle_source_seen_mask |= BIT(ev->source);
        probe_dongle_maybe_send_state();
    }
#endif /* CONFIG_BOARD_NEMU_LINK_DONGLE */

    if (!resolve_position_is_hold_tap(ev->position)) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    const struct probe_key_event item = {
        .position = (uint8_t)ev->position,
        .pressed = ev->state ? 1 : 0,
    };
    if (k_msgq_put(&probe_key_event_msgq, &item, K_NO_WAIT) == 0) {
        k_work_submit(&key_event_work);
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(layer_probe_position, position_changed);
ZMK_SUBSCRIPTION(layer_probe_position, zmk_position_state_changed);


#if IS_ENABLED(CONFIG_BOARD_NEMU_LINK_DONGLE)
/* Re-send the state only when the per-half transports changed since
 * the last report. Called from key position events and from pointing
 * input events (trackball/encoder), so a half joining ESB is reported
 * on its first input of any kind, not only on a key press. Steady
 * input changes nothing and sends nothing (no periodic traffic). */
static void probe_dongle_maybe_send_state(void) {
    uint8_t transports[2];
    probe_dongle_transports(transports);
    if (transports[0] != dongle_last_status[0] || transports[1] != dongle_last_status[1]) {
        k_work_submit(&state_work);
    }
}

#include <zephyr/input/input.h>

static void probe_dongle_input_cb(struct input_event *evt, void *user_data) {
    ARG_UNUSED(evt);
    ARG_UNUSED(user_data);
    probe_dongle_maybe_send_state();
}
INPUT_CALLBACK_DEFINE(NULL, probe_dongle_input_cb, NULL);
#endif /* CONFIG_BOARD_NEMU_LINK_DONGLE */

/* Re-send the full state when the USB connection state changes, so the
 * display app learns the device kind and per-half transports right after
 * plug-in instead of waiting for the next layer/battery change. */
#include <zmk/events/usb_conn_state_changed.h>

static int usb_conn_changed(const zmk_event_t *event) {
    ARG_UNUSED(event);
    k_work_submit(&state_work);
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(layer_probe_usb_conn, usb_conn_changed);
ZMK_SUBSCRIPTION(layer_probe_usb_conn, zmk_usb_conn_state_changed);
