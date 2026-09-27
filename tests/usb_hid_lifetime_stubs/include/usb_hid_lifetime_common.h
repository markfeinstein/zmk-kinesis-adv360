/* SPDX-License-Identifier: MIT */
#pragma once

#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CONFIG_ZMK_LOG_LEVEL 0
#define CONFIG_ZMK_USB_BOOT 1
#define CONFIG_ZMK_POINTING 1
#define CONFIG_ZMK_POINTING_SMOOTH_SCROLLING 0
#define CONFIG_ZMK_HID_INDICATORS 0
#define CONFIG_HID_INTERRUPT_EP_MPS 32
#define CONFIG_ZMK_USB_HID_INIT_PRIORITY 50

#define IS_ENABLED(config_macro) (config_macro)
#define LOG_MODULE_DECLARE(...)
#define LOG_ERR(...) ((void)0)
#define LOG_DBG(...) ((void)0)
#define ARG_UNUSED(x) ((void)(x))
#define BUILD_ASSERT(cond, msg) _Static_assert(cond, msg)
#define __aligned(x) __attribute__((aligned(x)))
#define APPLICATION 0
#define SYS_INIT(fn, level, priority)
#define K_MSEC(ms) (ms)
#define K_NO_WAIT 0
#define K_FOREVER (-1)

struct device {
    int unused;
};

struct k_sem {
    int count;
    int limit;
    int next_result;
    int take_count;
    int give_count;
    int reset_count;
};

struct k_mutex {
    bool locked;
    int lock_count;
    int unlock_count;
    int blocked_count;
};

extern void (*stub_sem_take_before_result_hook)(void);
extern void (*stub_sem_take_after_acquire_hook)(void);

#define K_SEM_DEFINE(name, initial_count, count_limit)                                              \
    struct k_sem name = {                                                                           \
        .count = (initial_count), .limit = (count_limit), .next_result = 0, .take_count = 0,         \
        .give_count = 0, .reset_count = 0,                                                          \
    }

#define K_MUTEX_DEFINE(name) struct k_mutex name = {0}

static inline int k_sem_take(struct k_sem *sem, int32_t timeout) {
    ARG_UNUSED(timeout);
    sem->take_count++;
    if (stub_sem_take_before_result_hook != NULL) {
        void (*hook)(void) = stub_sem_take_before_result_hook;
        stub_sem_take_before_result_hook = NULL;
        hook();
    }
    if (sem->next_result != 0) {
        int result = sem->next_result;
        sem->next_result = 0;
        return result;
    }
    if (sem->count <= 0) {
        return -EAGAIN;
    }
    sem->count--;
    if (stub_sem_take_after_acquire_hook != NULL) {
        void (*hook)(void) = stub_sem_take_after_acquire_hook;
        stub_sem_take_after_acquire_hook = NULL;
        hook();
    }
    return 0;
}

static inline void k_sem_give(struct k_sem *sem) {
    sem->give_count++;
    if (sem->count < sem->limit) {
        sem->count++;
    }
}

static inline void k_sem_reset(struct k_sem *sem) {
    sem->reset_count++;
    sem->count = 0;
}

static inline int k_mutex_lock(struct k_mutex *mutex, int32_t timeout) {
    ARG_UNUSED(timeout);
    mutex->lock_count++;
    if (mutex->locked) {
        mutex->blocked_count++;
        return -EAGAIN;
    }
    mutex->locked = true;
    return 0;
}

static inline void k_mutex_unlock(struct k_mutex *mutex) {
    assert(mutex->locked);
    mutex->unlock_count++;
    mutex->locked = false;
}

typedef int k_spinlock_key_t;
struct k_spinlock {
    int unused;
};

static inline k_spinlock_key_t k_spin_lock(struct k_spinlock *lock) {
    ARG_UNUSED(lock);
    return 0;
}

static inline void k_spin_unlock(struct k_spinlock *lock, k_spinlock_key_t key) {
    ARG_UNUSED(lock);
    ARG_UNUSED(key);
}

enum usb_dc_status_code {
    USB_DC_ERROR,
    USB_DC_RESET,
    USB_DC_CONNECTED,
    USB_DC_CONFIGURED,
    USB_DC_DISCONNECTED,
    USB_DC_SUSPEND,
    USB_DC_RESUME,
    USB_DC_UNKNOWN,
    USB_DC_SOF,
    USB_DC_CLEAR_HALT,
};

struct usb_setup_packet {
    uint16_t wValue;
};

#define HID_PROTOCOL_BOOT 0U
#define HID_PROTOCOL_REPORT 1U
#define HID_BOOT_IFACE_CODE_KEYBOARD 1U

#define ZMK_HID_REPORT_ID_KEYBOARD 1U
#define ZMK_HID_REPORT_ID_CONSUMER 2U
#define ZMK_HID_REPORT_ID_MOUSE 3U
#define ZMK_HID_REPORT_ID_LEDS 4U

struct hid_ops {
    void (*protocol_change)(const struct device *dev, uint8_t protocol);
    void (*int_in_ready)(const struct device *dev);
    int (*get_report)(const struct device *dev, struct usb_setup_packet *setup, int32_t *len,
                      uint8_t **data);
    int (*set_report)(const struct device *dev, struct usb_setup_packet *setup, int32_t *len,
                      uint8_t **data);
};

struct zmk_hid_keyboard_report {
    uint8_t report_id;
    uint8_t modifiers;
    uint8_t reserved;
    uint8_t keys[19];
};

typedef struct {
    uint8_t report_id;
    uint8_t modifiers;
    uint8_t reserved;
    uint8_t keys[6];
} zmk_hid_boot_report_t;

struct zmk_hid_consumer_report {
    uint8_t report_id;
    uint8_t usage[6];
};

struct zmk_hid_mouse_report {
    uint8_t report_id;
    uint8_t buttons;
    int16_t x;
    int16_t y;
    int8_t wheel;
    int8_t hwheel;
    uint8_t padding[2];
};

static const uint8_t zmk_hid_report_desc[4] = {0x05, 0x01, 0x09, 0x06};

struct zmk_hid_keyboard_report *zmk_hid_get_keyboard_report(void);
zmk_hid_boot_report_t *zmk_hid_get_boot_report(void);
struct zmk_hid_consumer_report *zmk_hid_get_consumer_report(void);
struct zmk_hid_mouse_report *zmk_hid_get_mouse_report(void);
enum usb_dc_status_code zmk_usb_get_status(void);
int usb_wakeup_request(void);
int hid_int_ep_write(const struct device *dev, const uint8_t *data, uint32_t data_len,
                     uint32_t *bytes_ret);
const struct device *device_get_binding(const char *name);
void usb_hid_register_device(const struct device *dev, const uint8_t *desc, size_t size,
                             const struct hid_ops *ops);
int usb_hid_set_proto_code(const struct device *dev, uint8_t proto_code);
int usb_hid_init(const struct device *dev);
