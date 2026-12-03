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
 */

#include <string.h>

#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include <zmk/battery.h>
#include <zmk/behavior.h>
#include <zmk/ble.h>
#include <zmk/event_manager.h>
#include <zmk/events/battery_state_changed.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/keymap.h>
#include <zmk/matrix.h>

#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING)
#include <zmk/split/bluetooth/central.h>
#endif /* CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING */

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define SERVICE_UUID BT_UUID_128_ENCODE(0x48cde4f1, 0xf365, 0x4d41, 0x9c39, 0x75699c509e5c)
#define LAYER_UUID   BT_UUID_128_ENCODE(0x48cde4f2, 0xf365, 0x4d41, 0x9c39, 0x75699c509e5c)
#define STATE_UUID   BT_UUID_128_ENCODE(0x48cde4f3, 0xf365, 0x4d41, 0x9c39, 0x75699c509e5c)
#define EVENT_UUID   BT_UUID_128_ENCODE(0x48cde4f4, 0xf365, 0x4d41, 0x9c39, 0x75699c509e5c)

#define PROBE_MSG_KEY_EVENT 0x03

#define BATTERY_UNKNOWN 0xFF

/* ------------------------------------------------------------------ */
/* State (layer + batteries)                                          */
/* ------------------------------------------------------------------ */

/* Last peripheral battery level reported by the split central, in percent.
 * BATTERY_UNKNOWN until the peripheral has reported (or been read) once. */
static uint8_t peripheral_battery_level = BATTERY_UNKNOWN;

static uint8_t probe_peripheral_battery(void) {
#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING)
    uint8_t level;
    if (zmk_split_get_peripheral_battery_level(0, &level) == 0) {
        peripheral_battery_level = level;
    }
#endif /* CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING */

    return peripheral_battery_level;
}

static void probe_build_state(uint8_t state[3]) {
    state[0] = zmk_keymap_highest_layer_active();
    state[1] = zmk_battery_state_of_charge();
    state[2] = probe_peripheral_battery();
}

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
    BT_GATT_CCC(NULL, BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT));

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

static void send_state(struct k_work *work) {
    ARG_UNUSED(work);

    uint8_t state[3];
    probe_build_state(state);

    struct bt_conn *conn = zmk_ble_active_profile_conn();
    if (!conn) {
        return;
    }

    /* The legacy characteristic only ever carries the layer byte. */
    notify_if_subscribed(conn, LAYER_VALUE_ATTR_IDX, &state[0], 1);
    notify_if_subscribed(conn, STATE_VALUE_ATTR_IDX, state, sizeof(state));

    bt_conn_unref(conn);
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
    if (ev != NULL && ev->source == 0) {
        peripheral_battery_level = ev->state_of_charge;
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

        struct bt_conn *conn = zmk_ble_active_profile_conn();
        if (conn) {
            notify_if_subscribed(conn, EVENT_VALUE_ATTR_IDX, msg, sizeof(msg));
            bt_conn_unref(conn);
        }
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
