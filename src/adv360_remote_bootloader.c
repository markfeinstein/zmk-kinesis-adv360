/*
 * Host-triggered remote peripheral bootloader orchestration.
 *
 * The split-sync transport owns the private GATT channel and exposes the narrow
 * adv360_request_peripheral_bootloader() command sender.  This file owns the
 * central-half CDC ACM baud/DTR polling that decides when to send that command.
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#include "adv360_build_role.h"

#if ADV360_IS_CENTRAL_BUILD
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/init.h>
#include <zephyr/logging/log.h>
#include <zmk/events/usb_conn_state_changed.h>
#include <zmk/usb.h>

#include "adv360_split_sync.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);
#if DT_HAS_CHOSEN(adv360_remote_bootloader_uart)
#define ADV360_REMOTE_CDC_NODE DT_CHOSEN(adv360_remote_bootloader_uart)
#elif DT_NUM_INST_STATUS_OKAY(zephyr_cdc_acm_uart) == 1
#define ADV360_REMOTE_CDC_NODE DT_INST(0, zephyr_cdc_acm_uart)
#elif DT_NUM_INST_STATUS_OKAY(zephyr_cdc_acm_uart) > 1
#error "ADV360_REMOTE_BOOTLOADER_TRIGGER found multiple zephyr,cdc-acm-uart devices; set chosen adv360,remote-bootloader-uart to the CDC ACM node to watch"
#else
#error "ADV360_REMOTE_BOOTLOADER_TRIGGER requires a zephyr,cdc-acm-uart device"
#endif

BUILD_ASSERT(DT_NODE_HAS_STATUS(ADV360_REMOTE_CDC_NODE, okay),
             "ADV360_REMOTE_BOOTLOADER_TRIGGER selected CDC ACM node must be okay");
BUILD_ASSERT(DT_NODE_HAS_COMPAT(ADV360_REMOTE_CDC_NODE, zephyr_cdc_acm_uart),
             "chosen adv360,remote-bootloader-uart must point to a zephyr,cdc-acm-uart node");

static const struct device *const adv360_remote_cdc_dev = DEVICE_DT_GET(ADV360_REMOTE_CDC_NODE);

/* Use the module-owned poll interval override symbol declared in Kconfig; if
 * it is unavailable, keep a safe default so this code remains buildable. */
#ifdef CONFIG_ADV360_REMOTE_BOOTLOADER_TRIGGER_POLL_MS
#define ADV360_REMOTE_BOOTLOADER_POLL_MS CONFIG_ADV360_REMOTE_BOOTLOADER_TRIGGER_POLL_MS
#else
#define ADV360_REMOTE_BOOTLOADER_POLL_MS 50
#endif

/* Keep a host trigger short-lived. If the peripheral is unavailable when the
 * baud-touch happens, require the user to retry instead of rebooting the
 * peripheral unexpectedly when it reconnects much later. */
#define ADV360_REMOTE_BOOTLOADER_PENDING_TIMEOUT_MS 10000

BUILD_ASSERT(CONFIG_ADV360_REMOTE_BOOTLOADER_TRIGGER_BAUD > 0 &&
                 CONFIG_ADV360_REMOTE_BOOTLOADER_TRIGGER_BAUD != 1200,
             "ADV360_REMOTE_BOOTLOADER_TRIGGER_BAUD must be positive and differ from the local 1200-baud trigger");

static void adv360_remote_bootloader_poll(struct k_work *work);

static K_WORK_DELAYABLE_DEFINE(adv360_remote_bootloader_poll_work, adv360_remote_bootloader_poll);

/* CDC ACM line-control drivers should be fast, but polling them on the global
 * system workqueue makes a bad/slow driver visible as keyboard-wide latency.
 * Use a tiny private queue so remote-bootloader polling cannot starve unrelated
 * input/Bluetooth/status work. */
#define ADV360_REMOTE_BOOTLOADER_WORKQ_STACK_SIZE 2048
#define ADV360_REMOTE_BOOTLOADER_WORKQ_PRIORITY   10
static struct k_work_q adv360_remote_bootloader_workq;
static K_THREAD_STACK_DEFINE(adv360_remote_bootloader_workq_stack,
                             ADV360_REMOTE_BOOTLOADER_WORKQ_STACK_SIZE);
static bool adv360_remote_bootloader_workq_started;

static int adv360_remote_bootloader_schedule(k_timeout_t delay)
{
    if (adv360_remote_bootloader_workq_started) {
        return k_work_schedule_for_queue(&adv360_remote_bootloader_workq,
                                         &adv360_remote_bootloader_poll_work,
                                         delay);
    }
    return k_work_schedule(&adv360_remote_bootloader_poll_work, delay);
}

static K_MUTEX_DEFINE(adv360_remote_bootloader_mutex);
static bool     adv360_remote_bootloader_usb_connected;
static bool     adv360_remote_bootloader_pending;
static bool     adv360_remote_bootloader_warned;
static uint32_t adv360_remote_bootloader_baud_rate;
static int64_t  adv360_remote_bootloader_pending_until;

static void adv360_remote_bootloader_reset_locked(void)
{
    adv360_remote_bootloader_usb_connected = false;
    adv360_remote_bootloader_pending = false;
    adv360_remote_bootloader_warned = false;
    adv360_remote_bootloader_baud_rate = 0;
    adv360_remote_bootloader_pending_until = 0;
    /* This only clears split-sync's queued/retry state; it does not call into
     * Bluetooth and is safe while this module mutex is held. */
    adv360_cancel_peripheral_bootloader_request();
}

static void adv360_remote_bootloader_poll(struct k_work *work)
{
    ARG_UNUSED(work);
    uint32_t dtr = 0;
    uint32_t baud_rate = 0;
    bool baud_ok = false;

    k_mutex_lock(&adv360_remote_bootloader_mutex, K_FOREVER);
    bool usb_connected = adv360_remote_bootloader_usb_connected;
    k_mutex_unlock(&adv360_remote_bootloader_mutex);
    if (!usb_connected) {
        return;
    }
    if (!device_is_ready(adv360_remote_cdc_dev)) {
        k_mutex_lock(&adv360_remote_bootloader_mutex, K_FOREVER);
        usb_connected = adv360_remote_bootloader_usb_connected;
        k_mutex_unlock(&adv360_remote_bootloader_mutex);
        if (usb_connected) {
            adv360_remote_bootloader_schedule(K_MSEC(ADV360_REMOTE_BOOTLOADER_POLL_MS));
        }
        return;
    }

    /* Only read and update the tracked baud rate while DTR is asserted.  Both
     * queries must succeed: if uart_line_ctrl_get(DTR) fails, dtr stays 0 and
     * dtr_ok is false, so the trigger path below is skipped even if the prior
     * baud was the trigger baud. */
    bool dtr_ok = (uart_line_ctrl_get(adv360_remote_cdc_dev, UART_LINE_CTRL_DTR, &dtr) == 0);
    if (dtr_ok && dtr) {
        baud_ok = (uart_line_ctrl_get(adv360_remote_cdc_dev, UART_LINE_CTRL_BAUD_RATE,
                                      &baud_rate) == 0);
    }

    int64_t now = k_uptime_get();

    k_mutex_lock(&adv360_remote_bootloader_mutex, K_FOREVER);
    if (!adv360_remote_bootloader_usb_connected) {
        k_mutex_unlock(&adv360_remote_bootloader_mutex);
        return;
    }

    if (dtr_ok && dtr) {
        if (baud_ok) {
            if (baud_rate != adv360_remote_bootloader_baud_rate) {
                adv360_remote_bootloader_baud_rate = baud_rate;
            }
            if (adv360_remote_bootloader_pending &&
                baud_rate != CONFIG_ADV360_REMOTE_BOOTLOADER_TRIGGER_BAUD) {
                adv360_remote_bootloader_pending = false;
                adv360_remote_bootloader_warned = false;
                adv360_remote_bootloader_pending_until = 0;
            }
        } else {
            adv360_remote_bootloader_baud_rate = 0;
        }
    }

    if (dtr_ok && !dtr &&
        adv360_remote_bootloader_baud_rate ==
            CONFIG_ADV360_REMOTE_BOOTLOADER_TRIGGER_BAUD) {
        adv360_remote_bootloader_baud_rate = 0;
        adv360_remote_bootloader_pending = true;
        adv360_remote_bootloader_warned = false;
        adv360_remote_bootloader_pending_until =
            now + ADV360_REMOTE_BOOTLOADER_PENDING_TIMEOUT_MS;
    }

    if (adv360_remote_bootloader_pending &&
        adv360_remote_bootloader_pending_until > 0 &&
        now >= adv360_remote_bootloader_pending_until) {
        adv360_remote_bootloader_pending = false;
        adv360_remote_bootloader_warned = false;
        adv360_remote_bootloader_pending_until = 0;
    }

    bool request_remote_bootloader =
        adv360_remote_bootloader_pending &&
        adv360_sync_have_peripheral_conn() && adv360_sync_status_handle() != 0;
    bool usb_not_hid = request_remote_bootloader &&
                       zmk_usb_get_conn_state() != ZMK_USB_CONN_HID;
    uint32_t request_token = 0;
    if (usb_not_hid) {
        adv360_remote_bootloader_reset_locked();
    } else if (request_remote_bootloader) {
        /* Reserve a split-sync request token while this module state is still
         * locked.  If USB disconnect/reset wins before the enqueue below, the
         * reset path cancels this token and the enqueue is rejected. */
        request_token = adv360_begin_peripheral_bootloader_request();
    }

    usb_connected = adv360_remote_bootloader_usb_connected;
    k_mutex_unlock(&adv360_remote_bootloader_mutex);

    if (request_token != 0) {
        /* The split-sync sender owns the potentially blocking Bluetooth work;
         * keep this module's mutex out of that path. */
        int trigger_err = adv360_request_peripheral_bootloader(request_token);
        k_mutex_lock(&adv360_remote_bootloader_mutex, K_FOREVER);
        if (adv360_remote_bootloader_pending) {
            if (trigger_err == 0) {
                adv360_remote_bootloader_pending = false;
                adv360_remote_bootloader_warned = false;
                adv360_remote_bootloader_pending_until = 0;
            } else if (!adv360_remote_bootloader_warned) {
                LOG_WRN("Remote bootloader request failed: %d", trigger_err);
                adv360_remote_bootloader_warned = true;
            }
        }
        usb_connected = adv360_remote_bootloader_usb_connected;
        k_mutex_unlock(&adv360_remote_bootloader_mutex);
    }

    if (usb_connected) {
        adv360_remote_bootloader_schedule(K_MSEC(ADV360_REMOTE_BOOTLOADER_POLL_MS));
    }
}

static int adv360_remote_bootloader_usb_listener(const zmk_event_t *eh)
{
    const struct zmk_usb_conn_state_changed *ev = as_zmk_usb_conn_state_changed(eh);
    if (ev == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    if (ev->conn_state == ZMK_USB_CONN_HID) {
        k_mutex_lock(&adv360_remote_bootloader_mutex, K_FOREVER);
        adv360_remote_bootloader_usb_connected = true;
        k_mutex_unlock(&adv360_remote_bootloader_mutex);
        adv360_remote_bootloader_schedule(K_MSEC(ADV360_REMOTE_BOOTLOADER_POLL_MS));
    } else if (ev->conn_state == ZMK_USB_CONN_NONE) {
        k_mutex_lock(&adv360_remote_bootloader_mutex, K_FOREVER);
        adv360_remote_bootloader_reset_locked();
        k_mutex_unlock(&adv360_remote_bootloader_mutex);
        k_work_cancel_delayable(&adv360_remote_bootloader_poll_work);
    }
    return ZMK_EV_EVENT_BUBBLE;
}

static int adv360_remote_bootloader_init(void)
{
    struct k_work_queue_config cfg = {
        .name = "adv360_remote_bl",
    };
    k_work_queue_init(&adv360_remote_bootloader_workq);
    k_work_queue_start(&adv360_remote_bootloader_workq,
                       adv360_remote_bootloader_workq_stack,
                       K_THREAD_STACK_SIZEOF(adv360_remote_bootloader_workq_stack),
                       ADV360_REMOTE_BOOTLOADER_WORKQ_PRIORITY, &cfg);
    adv360_remote_bootloader_workq_started = true;
    return 0;
}

SYS_INIT(adv360_remote_bootloader_init, APPLICATION, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);

ZMK_LISTENER(adv360_remote_bootloader, adv360_remote_bootloader_usb_listener);
ZMK_SUBSCRIPTION(adv360_remote_bootloader, zmk_usb_conn_state_changed);
#endif /* ADV360_IS_CENTRAL_BUILD */
