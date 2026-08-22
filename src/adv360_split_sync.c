/*
 * Advantage 360 Pro private GATT split-sync module.
 *
 * Handles the central-side GATT client (service discovery and status
 * characteristic writes to the peripheral) and the peripheral-side GATT
 * server (status characteristic write handler, BT_GATT_SERVICE_DEFINE).
 *
 * This file is intentionally free of LED rendering logic.  Communication with
 * adv360_status_leds.c uses the callbacks declared at the bottom of
 * adv360_split_sync.h.
 *
 * Wire protocol: see docs/internal/payload-protocol.md.
 */

#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/reboot.h>
#include <stdint.h>
#include <string.h>
#if IS_ENABLED(CONFIG_RETENTION_BOOT_MODE)
#include <zephyr/retention/bootmode.h>
#endif

#include "adv360_build_role.h"
#include "adv360_zmk_compat.h"

#if ADV360_IS_SPLIT_PERIPHERAL_BUILD
#include <zmk/split/bluetooth/peripheral.h>
#endif

#include "adv360_split_sync.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

/* Compare payload content; version and seq are transport metadata, not state. */
static bool __maybe_unused adv360_payload_content_equal(struct adv360_status_payload a,
                                                         struct adv360_status_payload b)
{
    return a.layer == b.layer && a.profile == b.profile && a.flags == b.flags &&
           a.brightness == b.brightness && a.indicators == b.indicators &&
           a.battery == b.battery;
}
/* Private GATT UUID base, kept outside ZMK's built-in split-service range. */

#define ADV360_STATUS_UUID(num) \
    BT_UUID_128_ENCODE(num, 0x41c7, 0x4f4f, 0xa1c2, 0x5a3605ad0001)
#define ADV360_STATUS_SERVICE_UUID ADV360_STATUS_UUID(0x00000000)
#define ADV360_STATUS_CHAR_UUID    ADV360_STATUS_UUID(0x00000001)

static struct bt_uuid_128 adv360_status_service_uuid =
    BT_UUID_INIT_128(ADV360_STATUS_SERVICE_UUID);
static struct bt_uuid_128 adv360_status_char_uuid =
    BT_UUID_INIT_128(ADV360_STATUS_CHAR_UUID);

bool adv360_split_sync_enabled(void)
{
    return ADV360_SPLIT_SYNC_ACTIVE;
}

#if ADV360_IS_CENTRAL_BUILD

static void adv360_status_start_discovery(struct k_work *work);
static void adv360_payload_send_thread_fn(void *p1, void *p2, void *p3);
static void adv360_payload_retry_work_handler(struct k_work *work);

#define ADV360_PAYLOAD_SEND_STACK_SIZE      2048
#define ADV360_PAYLOAD_SEND_THREAD_PRIORITY 10
#define ADV360_BOOTLOADER_SEND_RETRY_MS     100
#define ADV360_BOOTLOADER_SEND_TIMEOUT_MS   10000
#define ADV360_STATUS_SEND_BACKOFF_INITIAL_MS 250
#define ADV360_STATUS_SEND_BACKOFF_MAX_MS     2000
#define ADV360_GATT_WRITE_COMPLETION_POLL_MS  250
#define ADV360_GATT_WRITE_COMPLETION_TIMEOUT_MS 10000

/* Dedicated work queue for GATT service discovery.
 *
 * bt_gatt_discover() only returns -ENOMEM (non-blocking) when called from the
 * BT RX thread; from any other thread it BLOCKS until an ATT request/TX buffer
 * frees up.  Running adv360_discover_work on the system workqueue therefore
 * lets a momentary buffer shortage during reconnect/security-setup stall the
 * system workqueue -- and because Zephyr frees those TX buffers from the system
 * workqueue itself (tx_complete_work), that stall can become a self-deadlock
 * that freezes key handling.  Confining discovery to a private queue keeps any
 * such blocking on this thread, never the system workqueue. */
#define ADV360_DISCOVER_WORKQ_STACK_SIZE 2048
#define ADV360_DISCOVER_WORKQ_PRIORITY   10

enum adv360_private_discovery_state {
    ADV360_DISCOVERY_DISCONNECTED,
    ADV360_DISCOVERY_WAITING_GATES,
    ADV360_DISCOVERY_SETTLING,
    ADV360_DISCOVERY_SERVICE,
    ADV360_DISCOVERY_CHARACTERISTIC,
    ADV360_DISCOVERY_READY,
    ADV360_DISCOVERY_UNAVAILABLE,
};

/* adv360_conn_mutex protects connection lifetime plus generation/readiness
 * state. It is never held across Bluetooth API calls. */
static K_MUTEX_DEFINE(adv360_conn_mutex);
static K_MUTEX_DEFINE(adv360_discover_params_mutex);
/* Protects pending/in-flight outbound payload state; never held across
 * Bluetooth calls. */
static K_MUTEX_DEFINE(adv360_payload_send_mutex);
static atomic_ptr_t adv360_peripheral_conn;     /* struct bt_conn * */
static atomic_t     adv360_status_value_handle; /* published only when discovery terminates */
static atomic_t     adv360_write_in_flight;
static atomic_t     adv360_active_write_token;
static atomic_t     adv360_completed_write_token;
static enum adv360_private_discovery_state adv360_discovery_state;
static uint16_t adv360_candidate_status_handle;
static uint32_t adv360_conn_generation;
static uint32_t adv360_active_discovery_generation;
static int64_t  adv360_gates_ready_at_ms;
static struct bt_gatt_discover_params adv360_discover_params;
static K_WORK_DELAYABLE_DEFINE(adv360_discover_work, adv360_status_start_discovery);
static K_WORK_DELAYABLE_DEFINE(adv360_payload_retry_work,
                               adv360_payload_retry_work_handler);
static struct k_work_q adv360_discover_workq;
static K_THREAD_STACK_DEFINE(adv360_discover_workq_stack, ADV360_DISCOVER_WORKQ_STACK_SIZE);
K_SEM_DEFINE(adv360_payload_send_sem, 0, 1);
K_SEM_DEFINE(adv360_gatt_write_complete_sem, 0, 1);
K_THREAD_DEFINE(adv360_payload_send_thread, ADV360_PAYLOAD_SEND_STACK_SIZE,
                adv360_payload_send_thread_fn, NULL, NULL, NULL,
                ADV360_PAYLOAD_SEND_THREAD_PRIORITY, 0, 0);

/* Zero-initialisation sets last_sent_payload.version to 0, which is never
 * equal to ADV360_STATUS_PAYLOAD_VERSION, so have_prev in
 * adv360_maybe_sync_payload() is false until the first successful send.
 * Zeroing again on disconnect resets the sentinel for the next connection. */
static struct adv360_status_payload last_sent_payload;
static struct adv360_status_payload pending_status_payload;
static struct adv360_status_payload pending_bootloader_payload;
static struct adv360_status_payload in_flight_status_payload;
static struct k_spinlock adv360_last_payload_spinlock;
static bool                         pending_status_payload_valid;
static bool                         pending_bootloader_payload_valid;
static bool                         in_flight_status_payload_valid;
static uint32_t                     pending_status_generation;
static uint32_t                     in_flight_status_generation;
static uint32_t                     bootloader_request_token;
static uint32_t                     pending_bootloader_token;
static uint8_t                      next_payload_seq;
static uint32_t                     next_write_token;
static int64_t                      next_sync_resend_at_ms;
static int64_t                      pending_bootloader_until_ms;
static int64_t                      status_retry_not_before_ms;
static uint32_t                     status_retry_delay_ms;

static struct bt_conn *adv360_peripheral_conn_ref(uint16_t *handle,
                                                   uint32_t *generation,
                                                   enum adv360_private_discovery_state *state)
{
    k_mutex_lock(&adv360_conn_mutex, K_FOREVER);
    struct bt_conn *conn = (struct bt_conn *)atomic_ptr_get(&adv360_peripheral_conn);
    if (conn != NULL) {
        bt_conn_ref(conn);
    }
    if (handle != NULL) {
        *handle = (uint16_t)atomic_get(&adv360_status_value_handle);
    }
    if (generation != NULL) {
        *generation = adv360_conn_generation;
    }
    if (state != NULL) {
        *state = adv360_discovery_state;
    }
    k_mutex_unlock(&adv360_conn_mutex);
    return conn;
}

static bool adv360_connection_generation_is_current(struct bt_conn *conn, uint32_t generation)
{
    k_mutex_lock(&adv360_conn_mutex, K_FOREVER);
    bool current = atomic_ptr_get(&adv360_peripheral_conn) == (atomic_ptr_val_t)conn &&
                   adv360_conn_generation == generation;
    k_mutex_unlock(&adv360_conn_mutex);
    return current;
}

bool adv360_sync_have_peripheral_conn(void)
{
    return atomic_ptr_get(&adv360_peripheral_conn) != NULL;
}

uint16_t adv360_sync_status_handle(void)
{
    return (uint16_t)atomic_get(&adv360_status_value_handle);
}

static bool adv360_sync_ready_generation(uint32_t *generation)
{
    k_mutex_lock(&adv360_conn_mutex, K_FOREVER);
    bool ready = adv360_discovery_state == ADV360_DISCOVERY_READY &&
                 atomic_ptr_get(&adv360_peripheral_conn) != NULL &&
                 atomic_get(&adv360_status_value_handle) != 0;
    if (generation != NULL) {
        *generation = adv360_conn_generation;
    }
    k_mutex_unlock(&adv360_conn_mutex);
    return ready;
}

bool adv360_sync_is_ready(void)
{
    return adv360_sync_ready_generation(NULL);
}

bool adv360_sync_write_in_flight(void)
{
    return atomic_get(&adv360_write_in_flight) != 0;
}

int64_t adv360_sync_next_resend_at(void)
{
    k_spinlock_key_t lk = k_spin_lock(&adv360_last_payload_spinlock);
    int64_t val = next_sync_resend_at_ms;
    k_spin_unlock(&adv360_last_payload_spinlock, lk);
    return val;
}

/* Peripheral-only APIs are inert in the central build. */
bool                         adv360_sync_have_remote_payload(void)    { return false; }
bool                         adv360_sync_snapshot_remote_payload(struct adv360_status_payload *payload)
{
    if (payload != NULL) {
        *payload = (struct adv360_status_payload){0};
    }
    return false;
}

/* GATT discovery */

/* All discovery starts on the private queue. schedule_for_queue() preserves an
 * earlier pending deadline, so repeated send/reconnect signals cannot postpone
 * gate evaluation by continually pushing the work into the future. */
static void adv360_schedule_discovery_evaluation(k_timeout_t delay)
{
    if (!adv360_split_sync_enabled() ||
        atomic_ptr_get(&adv360_peripheral_conn) == NULL ||
        adv360_sync_is_ready()) {
        return;
    }
    k_work_schedule_for_queue(&adv360_discover_workq, &adv360_discover_work, delay);
}

/* Zephyr invokes this local-TX completion callback from a workqueue and also
 * destroys pending TX metadata on disconnect. Keep it strictly nonblocking;
 * the dedicated sender thread performs all state updates and follow-up work. */
static void adv360_gatt_write_complete(struct bt_conn *conn, void *user_data)
{
    ARG_UNUSED(conn);
    atomic_val_t token = (atomic_val_t)(uintptr_t)user_data;
    if (token != 0 && atomic_get(&adv360_active_write_token) == token) {
        atomic_set(&adv360_completed_write_token, token);
        k_sem_give(&adv360_gatt_write_complete_sem);
    }
}

static int adv360_status_send_to_peripheral(struct adv360_status_payload payload,
                                               uint32_t expected_generation)
{
    if (!adv360_split_sync_enabled()) {
        return -ENOTSUP;
    }

    uint16_t handle = 0;
    uint32_t generation = 0;
    enum adv360_private_discovery_state state = ADV360_DISCOVERY_DISCONNECTED;
    struct bt_conn *conn = adv360_peripheral_conn_ref(&handle, &generation, &state);
    if ((expected_generation != 0 && generation != expected_generation) ||
        conn == NULL || handle == 0 || state != ADV360_DISCOVERY_READY) {
        if (conn != NULL) {
            bt_conn_unref(conn);
        }
        adv360_schedule_discovery_evaluation(
            K_MSEC(ADV360_PRIVATE_SPLIT_SYNC_GATE_POLL_MS));
        return -EAGAIN;
    }

    if (bt_conn_get_security(conn) < BT_SECURITY_L2) {
        ADV360_STATUS_DBG("Adv360 status sync deferred until split link is encrypted");
        bt_conn_unref(conn);
        adv360_schedule_discovery_evaluation(
            K_MSEC(ADV360_PRIVATE_SPLIT_SYNC_GATE_POLL_MS));
        return -EAGAIN;
    }

    /* One dedicated sender plus the completion wait below permits at most one
     * module-owned write command in Zephyr at a time. Completion tokens make a
     * late callback from an old generation inert instead of satisfying a newer
     * write's wait. A zero return means queued, not remotely acknowledged. */
    uint32_t write_token = ++next_write_token;
    if (write_token == 0) {
        write_token = ++next_write_token;
    }
    while (k_sem_take(&adv360_gatt_write_complete_sem, K_NO_WAIT) == 0) {
    }
    atomic_set(&adv360_completed_write_token, 0);
    atomic_set(&adv360_active_write_token, (atomic_val_t)write_token);
    atomic_set(&adv360_write_in_flight, 1);
    int err = bt_gatt_write_without_response_cb(
        conn, handle, &payload, sizeof(payload), false, adv360_gatt_write_complete,
        (void *)(uintptr_t)write_token);
    if (err == 0) {
        int64_t deadline = k_uptime_get() + ADV360_GATT_WRITE_COMPLETION_TIMEOUT_MS;
        while ((uint32_t)atomic_get(&adv360_completed_write_token) != write_token) {
            if (!adv360_connection_generation_is_current(conn, generation)) {
                err = -ENOTCONN;
                break;
            }
            if (k_sem_take(&adv360_gatt_write_complete_sem,
                           K_MSEC(ADV360_GATT_WRITE_COMPLETION_POLL_MS)) != 0 &&
                k_uptime_get() >= deadline &&
                (uint32_t)atomic_get(&adv360_completed_write_token) != write_token) {
                err = -ETIMEDOUT;
                break;
            }
        }
    }
    (void)atomic_cas(&adv360_active_write_token, (atomic_val_t)write_token, 0);
    atomic_set(&adv360_write_in_flight, 0);

    bool current = adv360_connection_generation_is_current(conn, generation);
    if (err == -ETIMEDOUT && current) {
        k_mutex_lock(&adv360_conn_mutex, K_FOREVER);
        if (atomic_ptr_get(&adv360_peripheral_conn) == (atomic_ptr_val_t)conn &&
            adv360_conn_generation == generation) {
            atomic_set(&adv360_status_value_handle, 0);
            adv360_candidate_status_handle = 0;
            adv360_discovery_state = ADV360_DISCOVERY_UNAVAILABLE;
        }
        k_mutex_unlock(&adv360_conn_mutex);
        LOG_ERR("Adv360 private split sync disabled until reconnect: TX completion timeout");
    }
    bt_conn_unref(conn);
    if (err < 0) {
        ADV360_STATUS_DBG("Adv360 status sync TX submission failed: %d", err);
        return err;
    }
    if (!current) {
        return -ENOTCONN;
    }

    ADV360_STATUS_DBG(
        "Adv360 status sync TX completed seq=%u layer=%u profile=%u "
        "flags=0x%02x brightness=%u indicators=0x%02x battery=%u",
        payload.seq, payload.layer, payload.profile, payload.flags,
        payload.brightness, payload.indicators, payload.battery);
    return 0;
}

enum adv360_pending_payload_kind {
    ADV360_PENDING_PAYLOAD_STATUS,
    ADV360_PENDING_PAYLOAD_BOOTLOADER,
};

struct adv360_pending_payload {
    enum adv360_pending_payload_kind kind;
    struct adv360_status_payload payload;
    uint32_t connection_generation;
    uint32_t bootloader_token;
    int64_t bootloader_until_ms;
};

/* Compare, reconcile, assign a sequence, and reserve the one pending status
 * slot in one transaction. This prevents concurrent render/event callers from
 * both accepting the same state or crossing a reconnect generation. */
static bool adv360_reserve_status_payload(struct adv360_status_payload payload,
                                           uint32_t generation)
{
    k_mutex_lock(&adv360_conn_mutex, K_FOREVER);
    if (adv360_conn_generation != generation ||
        adv360_discovery_state != ADV360_DISCOVERY_READY ||
        atomic_ptr_get(&adv360_peripheral_conn) == NULL) {
        k_mutex_unlock(&adv360_conn_mutex);
        return false;
    }
    k_mutex_lock(&adv360_payload_send_mutex, K_FOREVER);

    /* Snapshot completion state inside the same connection/payload transaction
     * used for reconciliation. Otherwise a write can complete between an
     * external snapshot and this lock, causing a reverted state to be dropped. */
    k_spinlock_key_t lk = k_spin_lock(&adv360_last_payload_spinlock);
    struct adv360_status_payload last_completed = last_sent_payload;
    int64_t resend_at = next_sync_resend_at_ms;
    k_spin_unlock(&adv360_last_payload_spinlock, lk);
    bool have_last = last_completed.version == ADV360_STATUS_PAYLOAD_VERSION;
#if ADV360_PERIODIC_SYNC_ACTIVE
    bool force_resend = have_last && k_uptime_get() >= resend_at;
#else
    bool force_resend = false;
    ARG_UNUSED(resend_at);
#endif

    if (pending_status_payload_valid && pending_status_generation != generation) {
        pending_status_payload_valid = false;
    }
    bool pending_current = pending_status_payload_valid &&
                           pending_status_generation == generation;
    bool in_flight_current = in_flight_status_payload_valid &&
                             in_flight_status_generation == generation;
    bool outstanding = pending_current || in_flight_current;
    bool cancel_retry = false;
    struct adv360_status_payload latest =
        pending_current ? pending_status_payload :
        in_flight_current ? in_flight_status_payload : last_completed;

    bool current = (outstanding || have_last) &&
                   adv360_payload_content_equal(payload, latest);
    if (current && force_resend && !outstanding) {
        current = false;
    }

    if (!current && pending_current) {
        struct adv360_status_payload fallback =
            in_flight_current ? in_flight_status_payload : last_completed;
        if ((in_flight_current || have_last) &&
            adv360_payload_content_equal(payload, fallback)) {
            pending_status_payload_valid = false;
            status_retry_not_before_ms = 0;
            status_retry_delay_ms = 0;
            cancel_retry = true;
            current = true;
        }
    }

    if (current) {
        k_mutex_unlock(&adv360_payload_send_mutex);
        k_mutex_unlock(&adv360_conn_mutex);
        if (cancel_retry) {
            (void)k_work_cancel_delayable(&adv360_payload_retry_work);
        }
        return false;
    }

    if (pending_current && !adv360_payload_content_equal(payload, pending_status_payload)) {
        status_retry_not_before_ms = 0;
        status_retry_delay_ms = 0;
        cancel_retry = true;
    }

    lk = k_spin_lock(&adv360_last_payload_spinlock);
    payload.seq = (force_resend && !outstanding && have_last &&
                   adv360_payload_content_equal(payload, last_completed))
                      ? last_completed.seq
                      : ++next_payload_seq;
    k_spin_unlock(&adv360_last_payload_spinlock, lk);

    pending_status_payload = payload;
    pending_status_generation = generation;
    pending_status_payload_valid = true;
    k_mutex_unlock(&adv360_payload_send_mutex);
    k_mutex_unlock(&adv360_conn_mutex);
    if (cancel_retry) {
        (void)k_work_cancel_delayable(&adv360_payload_retry_work);
    }
    k_sem_give(&adv360_payload_send_sem);
    return true;
}

static void adv360_payload_retry_work_handler(struct k_work *work)
{
    ARG_UNUSED(work);
    k_sem_give(&adv360_payload_send_sem);
}

static void adv360_enqueue_bootloader_payload(struct adv360_status_payload payload,
                                               uint32_t token,
                                               int64_t deadline_ms)
{
    k_mutex_lock(&adv360_payload_send_mutex, K_FOREVER);
    if (token == bootloader_request_token) {
        pending_bootloader_payload       = payload;
        pending_bootloader_until_ms      = deadline_ms;
        pending_bootloader_token         = token;
        pending_bootloader_payload_valid = true;
    }
    k_mutex_unlock(&adv360_payload_send_mutex);
    k_sem_give(&adv360_payload_send_sem);
}

uint32_t adv360_begin_peripheral_bootloader_request(void)
{
    k_mutex_lock(&adv360_payload_send_mutex, K_FOREVER);
    uint32_t token = ++bootloader_request_token;
    if (token == 0) {
        token = ++bootloader_request_token;
    }
    k_mutex_unlock(&adv360_payload_send_mutex);
    return token;
}

void adv360_cancel_peripheral_bootloader_request(void)
{
    k_mutex_lock(&adv360_payload_send_mutex, K_FOREVER);
    bootloader_request_token++;
    if (bootloader_request_token == 0) {
        bootloader_request_token++;
    }
    pending_bootloader_payload_valid = false;
    pending_bootloader_until_ms = 0;
    k_mutex_unlock(&adv360_payload_send_mutex);
}

static bool adv360_bootloader_token_is_current(uint32_t token)
{
    k_mutex_lock(&adv360_payload_send_mutex, K_FOREVER);
    bool current = token == bootloader_request_token;
    k_mutex_unlock(&adv360_payload_send_mutex);
    return current;
}

static void adv360_requeue_bootloader_payload(struct adv360_status_payload payload,
                                               uint32_t token,
                                               int64_t deadline_ms)
{
    if (k_uptime_get() >= deadline_ms) {
        return;
    }
    k_mutex_lock(&adv360_payload_send_mutex, K_FOREVER);
    if (token == bootloader_request_token) {
        pending_bootloader_payload       = payload;
        pending_bootloader_until_ms      = deadline_ms;
        pending_bootloader_token         = token;
        pending_bootloader_payload_valid = true;
    }
    k_mutex_unlock(&adv360_payload_send_mutex);
}

static bool adv360_take_pending_payload(struct adv360_pending_payload *next)
{
    bool have_payload = false;
    int64_t now = k_uptime_get();

    k_mutex_lock(&adv360_conn_mutex, K_FOREVER);
    uint32_t current_generation = adv360_conn_generation;
    k_mutex_lock(&adv360_payload_send_mutex, K_FOREVER);
    if (pending_bootloader_payload_valid && now >= pending_bootloader_until_ms) {
        pending_bootloader_payload_valid = false;
    }

    if (pending_bootloader_payload_valid) {
        next->kind                = ADV360_PENDING_PAYLOAD_BOOTLOADER;
        next->payload             = pending_bootloader_payload;
        next->connection_generation = 0; /* bootloader requests may survive reconnect */
        next->bootloader_token    = pending_bootloader_token;
        next->bootloader_until_ms = pending_bootloader_until_ms;
        pending_bootloader_payload_valid = false;
        have_payload = true;
    } else if (pending_status_payload_valid) {
        if (pending_status_generation != current_generation) {
            pending_status_payload_valid = false;
        } else if (now >= status_retry_not_before_ms) {
            next->kind                = ADV360_PENDING_PAYLOAD_STATUS;
            next->payload             = pending_status_payload;
            next->connection_generation = pending_status_generation;
            next->bootloader_token    = 0;
            next->bootloader_until_ms = 0;
            pending_status_payload_valid = false;
            in_flight_status_payload = next->payload;
            in_flight_status_generation = next->connection_generation;
            in_flight_status_payload_valid = true;
            have_payload = true;
        }
    }
    k_mutex_unlock(&adv360_payload_send_mutex);
    k_mutex_unlock(&adv360_conn_mutex);
    return have_payload;
}

static void adv360_finish_status_payload(struct adv360_status_payload payload,
                                          uint32_t generation, int err)
{
    bool schedule_retry = false;
    bool wake_sender = false;
    uint32_t retry_delay_ms = 0;

    /* Keep generation validation, queue reconciliation, and successful-state
     * publication atomic with respect to connect/disconnect transitions. */
    k_mutex_lock(&adv360_conn_mutex, K_FOREVER);
    bool generation_current = generation == adv360_conn_generation &&
                              atomic_ptr_get(&adv360_peripheral_conn) != NULL;
    k_mutex_lock(&adv360_payload_send_mutex, K_FOREVER);
    if (in_flight_status_payload_valid && in_flight_status_generation == generation) {
        in_flight_status_payload_valid = false;
    }

    bool newer_pending = pending_status_payload_valid &&
                         (pending_status_generation != generation ||
                          !adv360_payload_content_equal(pending_status_payload, payload));
    if (err == 0 || err == -EAGAIN || err == -ETIMEDOUT ||
        !generation_current || newer_pending) {
        status_retry_not_before_ms = 0;
        status_retry_delay_ms = 0;
        wake_sender = pending_status_payload_valid;
    } else {
        if (!pending_status_payload_valid) {
            pending_status_payload = payload;
            pending_status_generation = generation;
            pending_status_payload_valid = true;
        }
        status_retry_delay_ms = status_retry_delay_ms == 0
                                    ? ADV360_STATUS_SEND_BACKOFF_INITIAL_MS
                                    : MIN(status_retry_delay_ms * 2,
                                          ADV360_STATUS_SEND_BACKOFF_MAX_MS);
        retry_delay_ms = status_retry_delay_ms;
        status_retry_not_before_ms = k_uptime_get() + retry_delay_ms;
        schedule_retry = true;
    }

    if (err == 0 && generation_current) {
        k_spinlock_key_t lk = k_spin_lock(&adv360_last_payload_spinlock);
        last_sent_payload = payload;
#if ADV360_PERIODIC_SYNC_ACTIVE
        next_sync_resend_at_ms =
            k_uptime_get() + ((int64_t)ADV360_STATUS_LEDS_SYNC_RESEND_SEC * 1000);
#else
        next_sync_resend_at_ms = 0;
#endif
        k_spin_unlock(&adv360_last_payload_spinlock, lk);
    }
    k_mutex_unlock(&adv360_payload_send_mutex);
    k_mutex_unlock(&adv360_conn_mutex);

    if (schedule_retry) {
        (void)k_work_reschedule(&adv360_payload_retry_work, K_MSEC(retry_delay_ms));
    } else {
        (void)k_work_cancel_delayable(&adv360_payload_retry_work);
        if (wake_sender) {
            k_sem_give(&adv360_payload_send_sem);
        }
    }
}

static void adv360_payload_send_thread_fn(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1);
    ARG_UNUSED(p2);
    ARG_UNUSED(p3);

    while (true) {
        k_sem_take(&adv360_payload_send_sem, K_FOREVER);

        struct adv360_pending_payload next;
        while (adv360_take_pending_payload(&next)) {
            if (next.kind == ADV360_PENDING_PAYLOAD_BOOTLOADER &&
                !adv360_bootloader_token_is_current(next.bootloader_token)) {
                continue;
            }

            int err = adv360_status_send_to_peripheral(next.payload,
                                                        next.connection_generation);
            if (next.kind == ADV360_PENDING_PAYLOAD_STATUS) {
                adv360_finish_status_payload(next.payload, next.connection_generation, err);
                continue;
            }

            if (err != 0 && err != -ETIMEDOUT &&
                k_uptime_get() < next.bootloader_until_ms) {
                adv360_requeue_bootloader_payload(next.payload,
                                                  next.bootloader_token,
                                                  next.bootloader_until_ms);
                if (err == -EAGAIN) {
                    /* Discovery-ready will wake the sender. Do not poll a
                     * not-yet-ready link and compete with discovery. */
                    break;
                }
                k_msleep(ADV360_BOOTLOADER_SEND_RETRY_MS);
            }
        }
    }
}

int adv360_request_peripheral_bootloader(uint32_t token)
{
    if (!adv360_bootloader_token_is_current(token)) {
        return -ECANCELED;
    }

#if IS_ENABLED(CONFIG_ADV360_STATUS_LEDS)
    /* Start from the current status payload so the bootloader command uses the
     * normal wire format and preserves the latest diagnostic fields in logs.
     * The peripheral treats BOOTLOADER_REQUEST as a command and reboots instead
     * of applying the accompanying status fields to its LED state. */
    struct adv360_status_payload payload = adv360_current_payload();
#else
    /* Status LEDs are disabled; send a minimal payload carrying only the
     * bootloader-request flag so no link dependency on adv360_status_leds.c. */
    struct adv360_status_payload payload = {
        .version = ADV360_STATUS_PAYLOAD_VERSION,
    };
#endif
    payload.flags |= ADV360_STATUS_FLAG_BOOTLOADER_REQUEST;
    {
        k_spinlock_key_t lk = k_spin_lock(&adv360_last_payload_spinlock);
        payload.seq = ++next_payload_seq;
        k_spin_unlock(&adv360_last_payload_spinlock, lk);
    }
    LOG_INF("Queueing peripheral bootloader request over Adv360 split sync");
    adv360_enqueue_bootloader_payload(
        payload, token, k_uptime_get() + ADV360_BOOTLOADER_SEND_TIMEOUT_MS);
    return adv360_bootloader_token_is_current(token) ? 0 : -ECANCELED;
}

void adv360_maybe_sync_payload(struct adv360_status_payload payload)
{
    uint32_t generation = 0;
    if (!adv360_split_sync_enabled() || !adv360_sync_ready_generation(&generation)) {
        return;
    }

    (void)adv360_reserve_status_payload(payload, generation);
}

/* discovery callbacks */

static uint32_t adv360_discovery_generation_snapshot(void)
{
    k_mutex_lock(&adv360_discover_params_mutex, K_FOREVER);
    uint32_t generation = adv360_active_discovery_generation;
    k_mutex_unlock(&adv360_discover_params_mutex);
    return generation;
}

static uint32_t adv360_finish_discovery_params(struct bt_gatt_discover_params *params)
{
    k_mutex_lock(&adv360_discover_params_mutex, K_FOREVER);
    uint32_t generation = adv360_active_discovery_generation;
    if (params == &adv360_discover_params) {
        (void)memset(params, 0, sizeof(*params));
        adv360_active_discovery_generation = 0;
    }
    k_mutex_unlock(&adv360_discover_params_mutex);
    return generation;
}

static void adv360_mark_discovery_unavailable(struct bt_conn *conn, uint32_t generation,
                                                const char *reason)
{
    bool current = false;
    k_mutex_lock(&adv360_conn_mutex, K_FOREVER);
    if (atomic_ptr_get(&adv360_peripheral_conn) == (atomic_ptr_val_t)conn &&
        adv360_conn_generation == generation) {
        atomic_set(&adv360_status_value_handle, 0);
        adv360_candidate_status_handle = 0;
        adv360_discovery_state = ADV360_DISCOVERY_UNAVAILABLE;
        current = true;
    }
    k_mutex_unlock(&adv360_conn_mutex);
    if (current) {
        LOG_WRN("Adv360 private split sync unavailable for this connection: %s", reason);
    }
}

static void adv360_mark_discovery_for_retry(struct bt_conn *conn, uint32_t generation)
{
    k_mutex_lock(&adv360_conn_mutex, K_FOREVER);
    if (atomic_ptr_get(&adv360_peripheral_conn) == (atomic_ptr_val_t)conn &&
        adv360_conn_generation == generation) {
        atomic_set(&adv360_status_value_handle, 0);
        adv360_candidate_status_handle = 0;
        adv360_gates_ready_at_ms = 0;
        adv360_discovery_state = ADV360_DISCOVERY_WAITING_GATES;
    }
    k_mutex_unlock(&adv360_conn_mutex);
    adv360_schedule_discovery_evaluation(K_MSEC(ADV360_PRIVATE_SPLIT_SYNC_RETRY_MS));
}

static uint8_t adv360_status_chrc_discovery(struct bt_conn *conn,
                                             const struct bt_gatt_attr *attr,
                                             struct bt_gatt_discover_params *params)
{
    uint32_t generation = adv360_discovery_generation_snapshot();
    if (!attr) {
        generation = adv360_finish_discovery_params(params);
        bool ready = false;
        uint16_t published_handle = 0;

        k_mutex_lock(&adv360_conn_mutex, K_FOREVER);
        if (atomic_ptr_get(&adv360_peripheral_conn) == (atomic_ptr_val_t)conn &&
            adv360_conn_generation == generation &&
            adv360_discovery_state == ADV360_DISCOVERY_CHARACTERISTIC &&
            adv360_candidate_status_handle != 0) {
            published_handle = adv360_candidate_status_handle;
            atomic_set(&adv360_status_value_handle, published_handle);
            adv360_discovery_state = ADV360_DISCOVERY_READY;
            ready = true;
        }
        k_mutex_unlock(&adv360_conn_mutex);

        if (!ready) {
            adv360_mark_discovery_unavailable(conn, generation,
                                               "status characteristic not found");
            return BT_GATT_ITER_STOP;
        }

        LOG_INF("Adv360 private split sync ready: handle %u", published_handle);
        k_mutex_lock(&adv360_payload_send_mutex, K_FOREVER);
        status_retry_not_before_ms = 0;
        status_retry_delay_ms = 0;
        k_mutex_unlock(&adv360_payload_send_mutex);
        (void)k_work_cancel_delayable(&adv360_payload_retry_work);
#if IS_ENABLED(CONFIG_ADV360_STATUS_LEDS)
        adv360_trigger_render();
#endif
        /* Wake a deferred bootloader/status payload now that the private
         * transaction gate is ready. */
        k_sem_give(&adv360_payload_send_sem);
        return BT_GATT_ITER_STOP;
    }

    struct bt_gatt_chrc *chrc = attr->user_data;
    if (chrc && bt_uuid_cmp(chrc->uuid, &adv360_status_char_uuid.uuid) == 0) {
        k_mutex_lock(&adv360_conn_mutex, K_FOREVER);
        if (atomic_ptr_get(&adv360_peripheral_conn) == (atomic_ptr_val_t)conn &&
            adv360_conn_generation == generation &&
            adv360_discovery_state == ADV360_DISCOVERY_CHARACTERISTIC) {
            /* Do not publish a writable handle until the terminal callback. */
            adv360_candidate_status_handle = chrc->value_handle;
        }
        k_mutex_unlock(&adv360_conn_mutex);
    }
    return BT_GATT_ITER_CONTINUE;
}

static uint8_t adv360_status_service_discovery(struct bt_conn *conn,
                                                const struct bt_gatt_attr *attr,
                                                struct bt_gatt_discover_params *params)
{
    uint32_t generation = adv360_discovery_generation_snapshot();
    if (!attr) {
        generation = adv360_finish_discovery_params(params);
        adv360_mark_discovery_unavailable(conn, generation, "service not found");
        return BT_GATT_ITER_STOP;
    }

    struct bt_gatt_service_val *svc = attr->user_data;
    if (svc && bt_uuid_cmp(svc->uuid, &adv360_status_service_uuid.uuid) == 0) {
        k_mutex_lock(&adv360_conn_mutex, K_FOREVER);
        bool current = atomic_ptr_get(&adv360_peripheral_conn) == (atomic_ptr_val_t)conn &&
                       adv360_conn_generation == generation &&
                       adv360_discovery_state == ADV360_DISCOVERY_SERVICE;
        if (current) {
            adv360_discovery_state = ADV360_DISCOVERY_CHARACTERISTIC;
        }
        k_mutex_unlock(&adv360_conn_mutex);
        if (!current) {
            generation = adv360_finish_discovery_params(params);
            adv360_mark_discovery_for_retry(conn, generation);
            return BT_GATT_ITER_STOP;
        }

        ADV360_STATUS_DBG("Found Adv360 private split-sync service");
        k_mutex_lock(&adv360_discover_params_mutex, K_FOREVER);
        params->uuid = NULL;
        params->func = adv360_status_chrc_discovery;
        params->start_handle = attr->handle + 1;
        params->end_handle = svc->end_handle;
        params->type = BT_GATT_DISCOVER_CHARACTERISTIC;
        k_mutex_unlock(&adv360_discover_params_mutex);

        int err = bt_gatt_discover(conn, params);
        if (err) {
            ADV360_STATUS_DBG("Adv360 private characteristic discovery failed: %d", err);
            generation = adv360_finish_discovery_params(params);
            adv360_mark_discovery_for_retry(conn, generation);
        }
        return BT_GATT_ITER_STOP;
    }
    return BT_GATT_ITER_CONTINUE;
}

static void adv360_status_start_discovery(struct k_work *work)
{
    ARG_UNUSED(work);
    uint32_t generation = 0;
    enum adv360_private_discovery_state state = ADV360_DISCOVERY_DISCONNECTED;
    struct bt_conn *disc_conn = adv360_peripheral_conn_ref(NULL, &generation, &state);
    if (disc_conn == NULL || state == ADV360_DISCOVERY_READY ||
        state == ADV360_DISCOVERY_UNAVAILABLE || state == ADV360_DISCOVERY_SERVICE ||
        state == ADV360_DISCOVERY_CHARACTERISTIC) {
        if (disc_conn != NULL) {
            bt_conn_unref(disc_conn);
        }
        return;
    }

    bool gates_ready = adv360_zmk_split_transport_all_connected() &&
                       bt_conn_get_security(disc_conn) >= BT_SECURITY_L2;
    int64_t now = k_uptime_get();
    int64_t remaining_ms = CONFIG_ADV360_PRIVATE_SPLIT_SYNC_SETTLE_MS;

    k_mutex_lock(&adv360_conn_mutex, K_FOREVER);
    bool current = atomic_ptr_get(&adv360_peripheral_conn) == (atomic_ptr_val_t)disc_conn &&
                   adv360_conn_generation == generation;
    if (current && !gates_ready) {
        adv360_gates_ready_at_ms = 0;
        adv360_discovery_state = ADV360_DISCOVERY_WAITING_GATES;
    } else if (current) {
        if (adv360_gates_ready_at_ms == 0) {
            adv360_gates_ready_at_ms = now;
        }
        remaining_ms = CONFIG_ADV360_PRIVATE_SPLIT_SYNC_SETTLE_MS -
                       (now - adv360_gates_ready_at_ms);
        adv360_discovery_state = remaining_ms > 0 ? ADV360_DISCOVERY_SETTLING
                                                  : ADV360_DISCOVERY_SERVICE;
        adv360_candidate_status_handle = 0;
        atomic_set(&adv360_status_value_handle, 0);
    }
    k_mutex_unlock(&adv360_conn_mutex);

    if (!current || !gates_ready) {
        bt_conn_unref(disc_conn);
        if (current) {
            adv360_schedule_discovery_evaluation(
                K_MSEC(ADV360_PRIVATE_SPLIT_SYNC_GATE_POLL_MS));
        }
        return;
    }
    if (remaining_ms > 0) {
        bt_conn_unref(disc_conn);
        adv360_schedule_discovery_evaluation(K_MSEC(remaining_ms));
        return;
    }

    k_mutex_lock(&adv360_discover_params_mutex, K_FOREVER);
    bool discovery_busy = adv360_discover_params.func != NULL;
    if (!discovery_busy) {
        adv360_discover_params.uuid = &adv360_status_service_uuid.uuid;
        adv360_discover_params.func = adv360_status_service_discovery;
        adv360_discover_params.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
        adv360_discover_params.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
        adv360_discover_params.type = BT_GATT_DISCOVER_PRIMARY;
        adv360_active_discovery_generation = generation;
    }
    k_mutex_unlock(&adv360_discover_params_mutex);

    if (discovery_busy) {
        k_mutex_lock(&adv360_conn_mutex, K_FOREVER);
        if (atomic_ptr_get(&adv360_peripheral_conn) == (atomic_ptr_val_t)disc_conn &&
            adv360_conn_generation == generation) {
            adv360_discovery_state = ADV360_DISCOVERY_SETTLING;
        }
        k_mutex_unlock(&adv360_conn_mutex);
        bt_conn_unref(disc_conn);
        adv360_schedule_discovery_evaluation(K_MSEC(ADV360_PRIVATE_SPLIT_SYNC_RETRY_MS));
        return;
    }

    /* Runs on the private discovery queue, never the system workqueue. */
    int err = bt_gatt_discover(disc_conn, &adv360_discover_params);
    if (err) {
        ADV360_STATUS_DBG("Adv360 private service discovery failed: %d", err);
        generation = adv360_finish_discovery_params(&adv360_discover_params);
        adv360_mark_discovery_for_retry(disc_conn, generation);
    }
    bt_conn_unref(disc_conn);
}

/* connection callbacks */

static void adv360_status_connected(struct bt_conn *conn, uint8_t err)
{
    if (!adv360_split_sync_enabled() || err) {
        return;
    }
    struct bt_conn_info info;
    if (bt_conn_get_info(conn, &info) != 0 || info.type != BT_CONN_TYPE_LE ||
        info.role != BT_CONN_ROLE_CENTRAL) {
        return;
    }

    k_mutex_lock(&adv360_conn_mutex, K_FOREVER);
    if (atomic_ptr_get(&adv360_peripheral_conn) != NULL) {
        k_mutex_unlock(&adv360_conn_mutex);
        return;
    }
    adv360_conn_generation++;
    if (adv360_conn_generation == 0) {
        adv360_conn_generation++;
    }
    atomic_ptr_set(&adv360_peripheral_conn, bt_conn_ref(conn));
    atomic_set(&adv360_status_value_handle, 0);
    adv360_candidate_status_handle = 0;
    adv360_gates_ready_at_ms = 0;
    adv360_discovery_state = ADV360_DISCOVERY_WAITING_GATES;
    k_mutex_unlock(&adv360_conn_mutex);

    k_spinlock_key_t lk = k_spin_lock(&adv360_last_payload_spinlock);
    last_sent_payload = (struct adv360_status_payload){0};
    next_sync_resend_at_ms = 0;
    k_spin_unlock(&adv360_last_payload_spinlock, lk);

    k_mutex_lock(&adv360_payload_send_mutex, K_FOREVER);
    pending_status_payload_valid = false;
    status_retry_not_before_ms = 0;
    status_retry_delay_ms = 0;
    k_mutex_unlock(&adv360_payload_send_mutex);
    (void)k_work_cancel_delayable(&adv360_payload_retry_work);

    /* Poll readiness on the private queue; raw connection callback ordering is
     * not treated as proof that ZMK discovery or encryption has completed. */
    adv360_schedule_discovery_evaluation(
        K_MSEC(ADV360_PRIVATE_SPLIT_SYNC_GATE_POLL_MS));
}

static void adv360_status_disconnected(struct bt_conn *conn, uint8_t reason)
{
    ARG_UNUSED(reason);

    k_mutex_lock(&adv360_conn_mutex, K_FOREVER);
    struct bt_conn *saved = (struct bt_conn *)atomic_ptr_get(&adv360_peripheral_conn);
    if (saved == conn) {
        atomic_ptr_set(&adv360_peripheral_conn, NULL);
        atomic_set(&adv360_status_value_handle, 0);
        adv360_candidate_status_handle = 0;
        adv360_gates_ready_at_ms = 0;
        adv360_discovery_state = ADV360_DISCOVERY_DISCONNECTED;
        adv360_conn_generation++;
        if (adv360_conn_generation == 0) {
            adv360_conn_generation++;
        }
        k_mutex_unlock(&adv360_conn_mutex);

        k_spinlock_key_t lk = k_spin_lock(&adv360_last_payload_spinlock);
        last_sent_payload = (struct adv360_status_payload){0};
        next_sync_resend_at_ms = 0;
        k_spin_unlock(&adv360_last_payload_spinlock, lk);

        k_mutex_lock(&adv360_payload_send_mutex, K_FOREVER);
        pending_status_payload_valid = false;
        status_retry_not_before_ms = 0;
        status_retry_delay_ms = 0;
        k_mutex_unlock(&adv360_payload_send_mutex);
        (void)k_work_cancel_delayable(&adv360_payload_retry_work);

        /* Do not clear active discovery parameters: Zephyr retains their
         * address until terminal completion. Generation checks make any late
         * callback inert. */
        k_work_cancel_delayable(&adv360_discover_work);
        k_mutex_lock(&adv360_discover_params_mutex, K_FOREVER);
        if (adv360_discover_params.func == NULL) {
            (void)memset(&adv360_discover_params, 0, sizeof(adv360_discover_params));
            adv360_active_discovery_generation = 0;
        }
        k_mutex_unlock(&adv360_discover_params_mutex);
        bt_conn_unref(saved);
    } else {
        k_mutex_unlock(&adv360_conn_mutex);
    }
}

static void adv360_status_security_changed(struct bt_conn *conn, bt_security_t level,
                                           enum bt_security_err err)
{
    ARG_UNUSED(level);
    ARG_UNUSED(err);
    k_mutex_lock(&adv360_conn_mutex, K_FOREVER);
    bool current = atomic_ptr_get(&adv360_peripheral_conn) == (atomic_ptr_val_t)conn;
    k_mutex_unlock(&adv360_conn_mutex);
    if (current) {
        adv360_schedule_discovery_evaluation(K_NO_WAIT);
    }
}

BT_CONN_CB_DEFINE(adv360_status_conn_callbacks) = {
    .connected = adv360_status_connected,
    .disconnected = adv360_status_disconnected,
    .security_changed = adv360_status_security_changed,
};

/* Start the dedicated GATT-discovery work queue before any split connection can
 * schedule adv360_discover_work onto it.  Runtime-guarded (like the status-LED
 * init) so non-sync central builds skip the extra thread entirely; those builds
 * never schedule discovery, so the queue is simply left unstarted. */
static int adv360_split_sync_central_init(void)
{
    if (!adv360_split_sync_enabled()) {
        return 0;
    }

    struct k_work_queue_config cfg = {
        .name = "adv360_discover",
    };
    k_work_queue_init(&adv360_discover_workq);
    k_work_queue_start(&adv360_discover_workq, adv360_discover_workq_stack,
                       K_THREAD_STACK_SIZEOF(adv360_discover_workq_stack),
                       ADV360_DISCOVER_WORKQ_PRIORITY, &cfg);
    return 0;
}

SYS_INIT(adv360_split_sync_central_init, APPLICATION, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);

#else /* ADV360_IS_SPLIT_PERIPHERAL_BUILD */

static struct adv360_status_payload remote_payload;
static bool                         have_remote_payload;
static int64_t                      remote_payload_received_at;
static struct bt_conn              *remote_payload_conn;
static K_MUTEX_DEFINE(adv360_remote_payload_mutex);

#if IS_ENABLED(CONFIG_ADV360_REMOTE_BOOTLOADER_TRIGGER)
static bool adv360_write_is_from_split_central(struct bt_conn *conn)
{
    struct bt_conn_info info;

    if (conn == NULL || bt_conn_get_info(conn, &info) != 0 || info.type != BT_CONN_TYPE_LE ||
        info.role != BT_CONN_ROLE_PERIPHERAL) {
        return false;
    }

    return bt_conn_get_security(conn) >= BT_SECURITY_L2 &&
           zmk_split_bt_peripheral_is_connected() &&
           zmk_split_bt_peripheral_is_bonded();
}
#endif

/* stubs of central-only APIs (peripheral build; never active here) */
bool     adv360_sync_have_peripheral_conn(void) { return false; }
uint16_t adv360_sync_status_handle(void)        { return 0;     }
int64_t  adv360_sync_next_resend_at(void)       { return 0;     }
bool     adv360_sync_is_ready(void)             { return false; }
bool     adv360_sync_write_in_flight(void)      { return false; }


uint32_t adv360_begin_peripheral_bootloader_request(void)
{
    return 0;
}

int adv360_request_peripheral_bootloader(uint32_t token)
{
    ARG_UNUSED(token);
    return -ENOTSUP;
}

void adv360_cancel_peripheral_bootloader_request(void)
{
}

void adv360_maybe_sync_payload(struct adv360_status_payload payload)
{
    ARG_UNUSED(payload);
}

bool adv360_sync_have_remote_payload(void)
{
    k_mutex_lock(&adv360_remote_payload_mutex, K_FOREVER);
    bool result = have_remote_payload;
    k_mutex_unlock(&adv360_remote_payload_mutex);
    return result;
}

bool adv360_sync_snapshot_remote_payload(struct adv360_status_payload *payload)
{
    k_mutex_lock(&adv360_remote_payload_mutex, K_FOREVER);
    bool fresh = false;
    if (have_remote_payload) {
#if ADV360_PERIODIC_SYNC_ACTIVE
        int64_t age = k_uptime_get() - remote_payload_received_at;
        fresh = age < ((int64_t)ADV360_STATUS_LEDS_SYNC_TIMEOUT_SEC * 1000);
#else
        /* The payload is bound to the exact bt_conn that delivered it. Its
         * disconnect callback clears this state, so a second global split-state
         * gate can only create false stale transitions during callback ordering. */
        fresh = remote_payload_conn != NULL;
#endif
    }
    if (payload != NULL) {
        *payload = remote_payload;
    }
    k_mutex_unlock(&adv360_remote_payload_mutex);
    return fresh;
}

static void adv360_remote_status_disconnected(struct bt_conn *conn, uint8_t reason)
{
    ARG_UNUSED(reason);
    bool changed = false;
    k_mutex_lock(&adv360_remote_payload_mutex, K_FOREVER);
    if (remote_payload_conn == conn) {
        remote_payload_conn = NULL;
        have_remote_payload = false;
        remote_payload = (struct adv360_status_payload){0};
        remote_payload_received_at = 0;
        changed = true;
    }
    k_mutex_unlock(&adv360_remote_payload_mutex);
#if IS_ENABLED(CONFIG_ADV360_STATUS_LEDS)
    if (changed) {
        adv360_trigger_render();
    }
#else
    ARG_UNUSED(changed);
#endif
}

BT_CONN_CB_DEFINE(adv360_remote_status_conn_callbacks) = {
    .disconnected = adv360_remote_status_disconnected,
};

#if IS_ENABLED(CONFIG_ADV360_REMOTE_BOOTLOADER_TRIGGER)
/* bootloader entry */

/* Use delayable work so the 250 ms grace period is spent off the system
 * workqueue, leaving BLE/GATT free to process ACKs before the reboot. */
static void adv360_enter_bootloader_work_handler(struct k_work *work)
{
    ARG_UNUSED(work);
#if IS_ENABLED(CONFIG_RETENTION_BOOT_MODE)
    int err = bootmode_set(BOOT_MODE_TYPE_BOOTLOADER);
    if (err < 0) {
        LOG_ERR("Failed to set bootloader mode: %d", err);
        return;
    }
#else
    /* Without CONFIG_RETENTION_BOOT_MODE the firmware cannot tell the
     * bootloader to stay in DFU mode, so a warm reboot would restart the
     * application rather than entering the UF2 bootloader.  Return without
     * rebooting so the user gets a clear log message instead of a confusing
     * reset.  Enable CONFIG_RETENTION_BOOT_MODE in the peripheral .conf to
     * make the remote bootloader trigger work correctly. */
    LOG_ERR("ADV360_REMOTE_BOOTLOADER_TRIGGER: CONFIG_RETENTION_BOOT_MODE is not enabled; "
            "cannot enter the UF2 bootloader.  Enable CONFIG_RETENTION_BOOT_MODE in the "
            "peripheral .conf and reflash.");
    return;
#endif
    sys_reboot(SYS_REBOOT_WARM);
}

static K_WORK_DELAYABLE_DEFINE(adv360_enter_bootloader_work,
                               adv360_enter_bootloader_work_handler);
#endif


static ssize_t adv360_status_write(struct bt_conn *conn,
                                   const struct bt_gatt_attr *attr,
                                   const void *buf, uint16_t len,
                                   uint16_t offset, uint8_t flags)
{
    ARG_UNUSED(attr);
#if !IS_ENABLED(CONFIG_ADV360_REMOTE_BOOTLOADER_TRIGGER)
    ARG_UNUSED(conn);
#endif

    /* This characteristic is a single-frame command/status channel.  Zephyr
     * write callbacks must not perform side effects during ATT prepare-write
     * authorization, and this handler updates status state or schedules a
     * bootloader reboot once it accepts a payload.  Reject long/reliable write
     * phases explicitly so side effects only happen for ordinary writes/write
     * commands carrying a complete payload. */
    if ((flags & (BT_GATT_WRITE_FLAG_PREPARE | BT_GATT_WRITE_FLAG_EXECUTE)) != 0) {
        return BT_GATT_ERR(BT_ATT_ERR_NOT_SUPPORTED);
    }

    if (offset != 0) {
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
    }
    if (len < ADV360_STATUS_PAYLOAD_MIN_LEN) {
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
    }

    /* Length-extensible decode: accept any payload >= V2 length, copy at
     * most sizeof(local) bytes, ignore trailing future fields. */
    struct adv360_status_payload incoming = {0};
    size_t copy = MIN((size_t)len, sizeof(incoming));
    memcpy(&incoming, buf, copy);

    if (incoming.version != ADV360_STATUS_PAYLOAD_VERSION) {
        ADV360_STATUS_DBG(
            "Adv360 status sync ignored: unsupported payload version=%u expected=%u len=%u",
            incoming.version, ADV360_STATUS_PAYLOAD_VERSION, len);
        return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
    }

#if IS_ENABLED(CONFIG_ADV360_REMOTE_BOOTLOADER_TRIGGER)
    if ((incoming.flags & ADV360_STATUS_FLAG_BOOTLOADER_REQUEST) != 0) {
        if (!adv360_write_is_from_split_central(conn)) {
            LOG_WRN("Rejected Adv360 remote bootloader request from unauthenticated split link");
            return BT_GATT_ERR(BT_ATT_ERR_AUTHENTICATION);
        }
        LOG_INF("Received Adv360 remote bootloader request");
        k_work_schedule(&adv360_enter_bootloader_work, K_MSEC(250)); /* 250 ms BLE ACK grace */
        return len;
    }
#endif

    k_mutex_lock(&adv360_remote_payload_mutex, K_FOREVER);
#if IS_ENABLED(CONFIG_ADV360_STATUS_LEDS)
    bool changed = !have_remote_payload ||
                   !adv360_payload_content_equal(incoming, remote_payload);
#endif
    remote_payload             = incoming;
    have_remote_payload        = true;
    remote_payload_received_at = k_uptime_get();
    remote_payload_conn        = conn;
    k_mutex_unlock(&adv360_remote_payload_mutex);

    ADV360_STATUS_DBG(
        "Adv360 status sync received seq=%u layer=%u profile=%u "
        "flags=0x%02x brightness=%u indicators=0x%02x battery=%u",
        incoming.seq, incoming.layer, incoming.profile,
        incoming.flags, incoming.brightness,
        incoming.indicators, incoming.battery);

#if IS_ENABLED(CONFIG_ADV360_STATUS_LEDS)
    if (changed && IS_ENABLED(CONFIG_ADV360_STATUS_LEDS_TAKE_OVER_RGB)) {
        adv360_trigger_render();
    }
#endif
    return len;
}

#if ADV360_SPLIT_SYNC_ACTIVE
BT_GATT_SERVICE_DEFINE(
    adv360_status_svc,
    BT_GATT_PRIMARY_SERVICE(&adv360_status_service_uuid),
    BT_GATT_CHARACTERISTIC(
        &adv360_status_char_uuid.uuid,
        BT_GATT_CHRC_WRITE | BT_GATT_CHRC_WRITE_WITHOUT_RESP,
        BT_GATT_PERM_WRITE_ENCRYPT, NULL, adv360_status_write, NULL));
#endif

#endif /* ADV360_IS_CENTRAL_BUILD */
