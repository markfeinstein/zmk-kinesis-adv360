/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>
#include <errno.h>

#include <adv360/hid_delivery_policy.h>

#define CONFIG_ZMK_LOG_LEVEL 0
#define CONFIG_ZMK_BLE_KEYBOARD_REPORT_QUEUE_SIZE 2
#define CONFIG_ZMK_BLE_CONSUMER_REPORT_QUEUE_SIZE 2
#define CONFIG_ZMK_BLE_MOUSE_REPORT_QUEUE_SIZE 2
#define CONFIG_ZMK_BLE_INIT_PRIORITY 50
#define CONFIG_ZMK_POINTING 1
#define CONFIG_ZMK_POINTING_SMOOTH_SCROLLING 0
#define CONFIG_ZMK_HID_INDICATORS 0
#define CONFIG_ZMK_BEHAVIOR_METADATA 0
#define CONFIG_ZMK_STUDIO 0
#define ZMK_BLE_PROFILE_COUNT 3

#define IS_ENABLED(config_macro) (config_macro == 1)
#define BIT(n) (1U << (n))
#define __packed __attribute__((__packed__))
#define ARG_UNUSED(x) (void)(x)
#define BUILD_ASSERT(cond, msg) _Static_assert(cond, msg)
#define LOG_MODULE_DECLARE(...)
#define LOG_DBG(...)
#define LOG_WRN(...)
#define LOG_INF(...)
#define LOG_ERR(...)
#define SYS_INIT(fn, level, prio)
#define APPLICATION 0
#define CODE_UNREACHABLE __builtin_unreachable()

#define ZMK_HID_REPORT_ID_KEYBOARD 1
#define ZMK_HID_REPORT_ID_CONSUMER 2
#define ZMK_HID_REPORT_ID_MOUSE 3
#define BT_SECURITY_L2 2
#define BT_GATT_CCC_NOTIFY 1
#define BT_ATT_ERR_INVALID_OFFSET 7
#define BT_ATT_ERR_INVALID_ATTRIBUTE_LEN 13
#define BT_ATT_ERR_UNLIKELY 14
#define BT_GATT_ERR(err) (-(err))

#define BT_UUID_HIDS 0
#define BT_UUID_HIDS_INFO 0
#define BT_UUID_HIDS_REPORT_MAP 0
#define BT_UUID_HIDS_REPORT 0
#define BT_UUID_HIDS_REPORT_REF 0
#define BT_UUID_HIDS_CTRL_POINT 0
#define BT_GATT_CHRC_READ 0x01
#define BT_GATT_CHRC_NOTIFY 0x02
#define BT_GATT_CHRC_WRITE 0x04
#define BT_GATT_CHRC_WRITE_WITHOUT_RESP 0x08
#define BT_GATT_PERM_READ 0x01
#define BT_GATT_PERM_WRITE 0x02
#define BT_GATT_PERM_READ_ENCRYPT 0x04
#define BT_GATT_PERM_WRITE_ENCRYPT 0x08
struct bt_conn;
struct bt_gatt_attr;

typedef ssize_t (*bt_gatt_read_func_t)(struct bt_conn *conn,
                                       const struct bt_gatt_attr *attr,
                                       void *buf, uint16_t len, uint16_t offset);
typedef ssize_t (*bt_gatt_write_func_t)(struct bt_conn *conn,
                                        const struct bt_gatt_attr *attr,
                                        const void *buf, uint16_t len,
                                        uint16_t offset, uint8_t flags);
typedef void (*bt_gatt_ccc_changed_func_t)(const struct bt_gatt_attr *attr,
                                           uint16_t value);

struct bt_gatt_attr {
    void *user_data;
    bt_gatt_read_func_t read;
    bt_gatt_write_func_t write;
    bt_gatt_ccc_changed_func_t ccc_changed;
};

struct adv360_stub_gatt_registration {
    bt_gatt_read_func_t read;
    bt_gatt_write_func_t write;
    bt_gatt_ccc_changed_func_t ccc_changed;
    void *user_data;
};

#define BT_GATT_PRIMARY_SERVICE(...) {0}
#define BT_GATT_CHARACTERISTIC(uuid, props, perm, read_fn, write_fn, user_data_ptr) \
    { .read = (read_fn), .write = (write_fn), .user_data = (user_data_ptr) }
#define BT_GATT_CCC(changed_fn, perm) { .ccc_changed = (changed_fn) }
#define BT_GATT_DESCRIPTOR(uuid, perm, read_fn, write_fn, user_data_ptr) \
    { .read = (read_fn), .write = (write_fn), .user_data = (user_data_ptr) }

struct bt_gatt_notify_params {
    const struct bt_gatt_attr *attr;
    const void *data;
    uint16_t len;
};

#define BT_GATT_SERVICE_DEFINE(name, ...) \
    static struct { struct bt_gatt_attr attrs[16]; } name; \
    static const struct adv360_stub_gatt_registration name##_registrations[] \
        __attribute__((used)) = { __VA_ARGS__ }

struct bt_conn {
    int profile;
    int refs;
    bool security_requested;
};

struct bt_conn_cb {
    void (*connected)(struct bt_conn *conn, uint8_t err);
    void (*disconnected)(struct bt_conn *conn, uint8_t reason);
};

static struct bt_conn_cb *stub_registered_conn_cb;

static inline int bt_conn_cb_register(struct bt_conn_cb *cb) {
    stub_registered_conn_cb = cb;
    return 0;
}

static inline struct bt_conn *bt_conn_ref(struct bt_conn *conn) {
    if (conn != NULL) {
        conn->refs++;
    }
    return conn;
}

static inline void bt_conn_unref(struct bt_conn *conn) {
    if (conn != NULL) {
        conn->refs--;
    }
}

static inline const void *bt_conn_get_dst(struct bt_conn *conn) { return conn; }
static inline int bt_conn_set_security(struct bt_conn *conn, int level) {
    ARG_UNUSED(level);
    if (conn != NULL) {
        conn->security_requested = true;
    }
    return 0;
}

struct zmk_hid_keyboard_report_body {
    uint8_t modifiers;
    uint8_t _reserved;
    uint8_t keys[6];
};

struct zmk_hid_consumer_report_body {
    uint16_t keys[6];
};

struct zmk_hid_mouse_report_body {
    uint16_t buttons;
    int16_t d_x;
    int16_t d_y;
    int16_t d_scroll_y;
    int16_t d_scroll_x;
};

struct zmk_hid_led_report_body { uint8_t leds; };
struct zmk_hid_keyboard_report { struct zmk_hid_keyboard_report_body body; };
struct zmk_hid_consumer_report { struct zmk_hid_consumer_report_body body; };
struct zmk_hid_mouse_report { struct zmk_hid_mouse_report_body body; };

static const uint8_t zmk_hid_report_desc[] = {0};
static struct zmk_hid_keyboard_report stub_keyboard_report;
static struct zmk_hid_consumer_report stub_consumer_report;
static struct zmk_hid_mouse_report stub_mouse_report;

static inline struct zmk_hid_keyboard_report *zmk_hid_get_keyboard_report(void) {
    return &stub_keyboard_report;
}
static inline struct zmk_hid_consumer_report *zmk_hid_get_consumer_report(void) {
    return &stub_consumer_report;
}
static inline struct zmk_hid_mouse_report *zmk_hid_get_mouse_report(void) {
    return &stub_mouse_report;
}

static inline ssize_t bt_gatt_attr_read(struct bt_conn *conn, const struct bt_gatt_attr *attr,
                                        void *buf, uint16_t len, uint16_t offset,
                                        const void *value, uint16_t value_len) {
    ARG_UNUSED(conn);
    ARG_UNUSED(attr);
    if (offset > value_len) {
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
    }
    uint16_t remaining = value_len - offset;
    uint16_t copy_len = len < remaining ? len : remaining;
    memcpy(buf, (const uint8_t *)value + offset, copy_len);
    return copy_len;
}

typedef uint32_t k_timeout_t;
#define K_NO_WAIT 0U
#define K_MSEC(ms) ((k_timeout_t)(ms))

struct k_spinlock { int unused; };
typedef int k_spinlock_key_t;
static inline k_spinlock_key_t k_spin_lock(struct k_spinlock *lock) { ARG_UNUSED(lock); return 0; }
static inline void k_spin_unlock(struct k_spinlock *lock, k_spinlock_key_t key) { ARG_UNUSED(lock); ARG_UNUSED(key); }

struct k_msgq {
    uint8_t *buffer;
    size_t msg_size;
    size_t capacity;
    size_t used;
    size_t read;
    size_t write;
};

#define K_MSGQ_DEFINE(name, msg_size_value, capacity_value, align_value) \
    static uint8_t name##_storage[(msg_size_value) * (capacity_value)]; \
    static struct k_msgq name = { name##_storage, (msg_size_value), (capacity_value), 0, 0, 0 }

static inline int k_msgq_put(struct k_msgq *q, const void *data, k_timeout_t timeout) {
    ARG_UNUSED(timeout);
    if (q->used >= q->capacity) {
        return -EAGAIN;
    }
    memcpy(q->buffer + q->write * q->msg_size, data, q->msg_size);
    q->write = (q->write + 1U) % q->capacity;
    q->used++;
    return 0;
}

static inline int k_msgq_get(struct k_msgq *q, void *data, k_timeout_t timeout) {
    ARG_UNUSED(timeout);
    if (q->used == 0U) {
        return -ENOMSG;
    }
    memcpy(data, q->buffer + q->read * q->msg_size, q->msg_size);
    q->read = (q->read + 1U) % q->capacity;
    q->used--;
    return 0;
}

static inline uint32_t k_msgq_num_used_get(struct k_msgq *q) { return (uint32_t)q->used; }

struct k_work { int unused; };
struct k_work_delayable {
    void (*handler)(struct k_work *work);
    uint32_t last_delay_ms;
    uint32_t schedule_count;
};

#define K_WORK_DELAYABLE_DEFINE(name, handler_fn) \
    static struct k_work_delayable name = { .handler = (handler_fn) }

static inline int k_work_reschedule(struct k_work_delayable *work, k_timeout_t delay) {
    work->last_delay_ms = delay;
    work->schedule_count++;
    return 0;
}

static uint32_t stub_now_ms;
static inline uint32_t k_uptime_get_32(void) { return stub_now_ms; }

#define ZMK_TRANSPORT_BLE 1
#define ZMK_TRANSPORT_USB 2
struct zmk_endpoint_instance {
    int transport;
    struct { int profile_index; } ble;
};

static struct zmk_endpoint_instance stub_selected_endpoint = {
    .transport = ZMK_TRANSPORT_BLE,
    .ble = { .profile_index = 0 },
};
static struct bt_conn stub_conn0 = { .profile = 0, .refs = 1 };
static struct bt_conn stub_conn1 = { .profile = 1, .refs = 1 };
static struct bt_conn stub_conn2 = { .profile = 2, .refs = 1 };
static struct bt_conn *stub_active_conn = &stub_conn0;

static inline struct zmk_endpoint_instance zmk_endpoint_get_selected(void) {
    return stub_selected_endpoint;
}
static inline struct bt_conn *zmk_ble_active_profile_conn(void) {
    return bt_conn_ref(stub_active_conn);
}
static inline int zmk_ble_profile_index(const void *dst) {
    const struct bt_conn *conn = (const struct bt_conn *)dst;
    return conn == NULL ? -1 : conn->profile;
}

typedef int zmk_event_t;
static int stub_endpoint_event;
static int stub_profile_event;
static inline const void *as_zmk_endpoint_changed(const zmk_event_t *eh) {
    ARG_UNUSED(eh);
    return stub_endpoint_event ? &stub_endpoint_event : NULL;
}
static inline const void *as_zmk_ble_active_profile_changed(const zmk_event_t *eh) {
    ARG_UNUSED(eh);
    return stub_profile_event ? &stub_profile_event : NULL;
}
#define ZMK_LISTENER(name, fn)
#define ZMK_SUBSCRIPTION(listener, event_type)

struct notify_observation {
    enum adv360_hid_delivery_class klass;
    int profile;
    uint16_t len;
    uint8_t first;
    uint8_t keyboard_key0;
    uint16_t buttons;
    int16_t mouse_dx;
};

static int stub_notify_results[64];
static size_t stub_notify_result_count;
static size_t stub_notify_result_index;
static struct notify_observation stub_notifications[64];
static size_t stub_notification_count;
static void (*stub_before_notify)(const struct bt_gatt_notify_params *params);

static inline int bt_gatt_notify_cb(struct bt_conn *conn,
                                    const struct bt_gatt_notify_params *params) {
    if (stub_before_notify != NULL) {
        stub_before_notify(params);
    }
    enum adv360_hid_delivery_class klass = ADV360_HID_DELIVERY_KEYBOARD;
    if (params->len == sizeof(struct zmk_hid_consumer_report_body)) {
        klass = ADV360_HID_DELIVERY_CONSUMER;
    } else if (params->len == sizeof(struct zmk_hid_mouse_report_body)) {
        klass = ADV360_HID_DELIVERY_MOUSE;
    }
    if (stub_notification_count < 64U) {
        struct notify_observation observation = {
            .klass = klass,
            .profile = conn == NULL ? -1 : conn->profile,
            .len = params->len,
            .first = params->data == NULL ? 0 : *(const uint8_t *)params->data,
        };
        if (klass == ADV360_HID_DELIVERY_KEYBOARD && params->data != NULL) {
            const struct zmk_hid_keyboard_report_body *report = params->data;
            observation.keyboard_key0 = report->keys[0];
        } else if (klass == ADV360_HID_DELIVERY_MOUSE && params->data != NULL) {
            const struct zmk_hid_mouse_report_body *report = params->data;
            observation.buttons = report->buttons;
            observation.mouse_dx = report->d_x;
        }
        stub_notifications[stub_notification_count++] = observation;
    }
    if (stub_notify_result_index < stub_notify_result_count) {
        return stub_notify_results[stub_notify_result_index++];
    }
    return 0;
}
