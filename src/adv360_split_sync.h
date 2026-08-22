/*
 * Module-internal shared header for adv360_status_leds.c,
 * adv360_split_sync.c, and adv360_brightness_behavior.c.
 *
 * Wire protocol: see docs/internal/payload-protocol.md.
 * Include ZMK / Zephyr headers before this file.
 */
#pragma once

#include <zephyr/sys/util.h>
#include <errno.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* adv360_keytype_helper.h is intentionally NOT included here.  Headers that
 * need adv360_yes_no or the typing helpers should include it directly so that
 * the dependency is explicit at each call-site. */

#if IS_ENABLED(CONFIG_ADV360_STATUS_LEDS_DEBUG)
#define ADV360_STATUS_DBG(...) LOG_INF(__VA_ARGS__)
#else
#define ADV360_STATUS_DBG(...) LOG_DBG(__VA_ARGS__)
#endif

/* Wire protocol definitions. Compatibility rules live in docs/internal/payload-protocol.md. */

/* IS_ENABLED() expands to the integer constant 0 or 1, so the resulting
 * expression is safe in preprocessor #if directives and runtime if() calls. */
#define ADV360_SPLIT_SYNC_ACTIVE IS_ENABLED(CONFIG_ADV360_PRIVATE_SPLIT_SYNC)
#define ADV360_PERIODIC_SYNC_ACTIVE \
    IS_ENABLED(CONFIG_ADV360_STATUS_LEDS_SYNC_PERIODIC_COMPAT)

#define ADV360_STATUS_PAYLOAD_VERSION 2

struct adv360_status_payload {
    uint8_t version;
    uint8_t seq;
    uint8_t layer;
    uint8_t profile;
    uint8_t flags;
    uint8_t brightness;
    uint8_t indicators;
    uint8_t battery;
} __packed;

/* Minimum accepted length for the v2 status payload.  Receivers copy at most
 * sizeof(incoming) bytes from the wire and silently ignore any trailing bytes,
 * so same-version senders can append fields without breaking older receivers.
 * Receivers still reject different version bytes because a version bump means a
 * structural break that requires reflashing both halves together. */
#define ADV360_STATUS_PAYLOAD_V2_MIN_LEN 8u
#define ADV360_STATUS_PAYLOAD_MIN_LEN    ADV360_STATUS_PAYLOAD_V2_MIN_LEN

BUILD_ASSERT(sizeof(struct adv360_status_payload) >= ADV360_STATUS_PAYLOAD_V2_MIN_LEN,
             "adv360_status_payload shorter than the v2 wire-format minimum");

/* Status payload flag bits. */
/** Active BT profile is discoverable/open for pairing. */
#define ADV360_STATUS_FLAG_PROFILE_OPEN      BIT(0)
/** Active BT profile is connected to a host. */
#define ADV360_STATUS_FLAG_PROFILE_CONNECTED BIT(1)
/** The sending half currently sees USB VBUS. */
#define ADV360_STATUS_FLAG_USB_POWERED       BIT(2)
/** Receiver should render the BLE profile color now. */
#define ADV360_STATUS_FLAG_SHOW_PROFILE      BIT(3)
/** &advst is held; receiver should render battery level. */
#define ADV360_STATUS_FLAG_BATTERY_MODE      BIT(4)
/** A dynamic macro is currently recording; the right-half layer LED should blink red. */
#define ADV360_STATUS_FLAG_DYNAMIC_MACRO_RECORDING BIT(5)
/* BIT(6) is reserved for future use.  BIT(7) is kept as a command-only bit that
 * never drives visual rendering, keeping status-display flags in bits 0–6. */
/** Private command bit: receiver should reboot into the UF2 bootloader. */
#define ADV360_STATUS_FLAG_BOOTLOADER_REQUEST BIT(7)

/* Periodic resend/timeout values exist only in opt-in compatibility mode.
 * Event-only mode keeps the latest remote payload valid while the normal split
 * link remains connected and clears it on disconnect. */
#if ADV360_PERIODIC_SYNC_ACTIVE
#define ADV360_STATUS_LEDS_SYNC_RESEND_SEC CONFIG_ADV360_STATUS_LEDS_SYNC_RESEND_SEC
#define ADV360_STATUS_LEDS_SYNC_TIMEOUT_SEC CONFIG_ADV360_STATUS_LEDS_SYNC_TIMEOUT_SEC
BUILD_ASSERT(CONFIG_ADV360_STATUS_LEDS_SYNC_TIMEOUT_SEC >=
                 CONFIG_ADV360_STATUS_LEDS_SYNC_RESEND_SEC + 5,
             "ADV360_STATUS_LEDS_SYNC_TIMEOUT_SEC must be at least "
             "ADV360_STATUS_LEDS_SYNC_RESEND_SEC + 5 seconds");
#else
#define ADV360_STATUS_LEDS_SYNC_RESEND_SEC 0
#define ADV360_STATUS_LEDS_SYNC_TIMEOUT_SEC 0
#endif

/* Gate polling is intentionally lightweight; private discovery starts only
 * after the built-in split transport and encryption gates stay ready for the
 * configured settle period. */
#define ADV360_PRIVATE_SPLIT_SYNC_GATE_POLL_MS 250
#define ADV360_PRIVATE_SPLIT_SYNC_RETRY_MS     2000

/* brightness must init before status LEDs so persisted value is loaded first */
#define ADV360_BRIGHTNESS_INIT_PRIORITY  98
#define ADV360_STATUS_LEDS_INIT_PRIORITY 99

/* Functions exported by adv360_split_sync.c. Local status rendering remains
 * linkable with private sync disabled through the inert inline stubs below. */
#if ADV360_SPLIT_SYNC_ACTIVE
bool adv360_split_sync_enabled(void);
void adv360_maybe_sync_payload(struct adv360_status_payload payload);
uint32_t adv360_begin_peripheral_bootloader_request(void);
int  adv360_request_peripheral_bootloader(uint32_t token);
void adv360_cancel_peripheral_bootloader_request(void);

bool     adv360_sync_have_peripheral_conn(void);
uint16_t adv360_sync_status_handle(void);
int64_t  adv360_sync_next_resend_at(void);
bool     adv360_sync_is_ready(void);
bool     adv360_sync_write_in_flight(void);

bool adv360_sync_have_remote_payload(void);
/* Snapshot the current remote payload and report whether it is still usable,
 * both read under one lock. */
bool adv360_sync_snapshot_remote_payload(struct adv360_status_payload *payload);
#else
static inline bool adv360_split_sync_enabled(void) { return false; }
static inline void adv360_maybe_sync_payload(struct adv360_status_payload payload)
{
    ARG_UNUSED(payload);
}
static inline uint32_t adv360_begin_peripheral_bootloader_request(void) { return 0; }
static inline int adv360_request_peripheral_bootloader(uint32_t token)
{
    ARG_UNUSED(token);
    return -ENOTSUP;
}
static inline void adv360_cancel_peripheral_bootloader_request(void) {}
static inline bool adv360_sync_have_peripheral_conn(void) { return false; }
static inline uint16_t adv360_sync_status_handle(void) { return 0; }
static inline int64_t adv360_sync_next_resend_at(void) { return 0; }
static inline bool adv360_sync_is_ready(void) { return false; }
static inline bool adv360_sync_write_in_flight(void) { return false; }
static inline bool adv360_sync_have_remote_payload(void) { return false; }
static inline bool adv360_sync_snapshot_remote_payload(struct adv360_status_payload *payload)
{
    if (payload != NULL) {
        *payload = (struct adv360_status_payload){0};
    }
    return false;
}
#endif

/* callbacks from adv360_split_sync.c into adv360_status_leds.c.
 * Only declared when STATUS_LEDS is enabled; adv360_split_sync.c guards all
 * call sites with IS_ENABLED checks or #if STATUS_LEDS blocks. */
#if IS_ENABLED(CONFIG_ADV360_STATUS_LEDS)
struct adv360_status_payload adv360_current_payload(void);
void adv360_trigger_render(void);
#endif

/* brightness accessors — only defined in adv360_status_leds.c when STATUS_LEDS
 * is enabled; guard to match the pattern used for adv360_current_payload() and
 * adv360_trigger_render() directly above. */
#if IS_ENABLED(CONFIG_ADV360_STATUS_LEDS)
/** Return the current brightness (1–100). */
uint8_t adv360_status_leds_get_brightness(void);
/** Update brightness, trigger split sync and LED re-render. */
int     adv360_status_leds_set_brightness(uint8_t value);
/** Set brightness from persisted settings (no sync, no re-render). */
void    adv360_status_leds_load_brightness(uint8_t value);
#endif
