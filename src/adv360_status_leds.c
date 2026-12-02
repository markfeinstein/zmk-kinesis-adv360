/*
 * Kinesis-style Advantage 360 Pro status LEDs for upstream ZMK.
 * Private GATT split-sync code lives in adv360_split_sync.c.
 */

#define DT_DRV_COMPAT adv360_behavior_status_leds

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/led_strip.h>
#include <dt-bindings/zmk/hid_indicators.h>
#include <dt-bindings/zmk/modifiers.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <string.h>

#include <drivers/behavior.h>
#include <drivers/ext_power.h>

#include <zmk/activity.h>
#include <zmk/battery.h>
#include <zmk/behavior.h>
#include <zmk/ble.h>
#include <zmk/events/activity_state_changed.h>
#include <zmk/events/endpoint_changed.h>
#include <zmk/events/hid_indicators_changed.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/events/usb_conn_state_changed.h>
#include <zmk/hid.h>
#include <zmk/hid_indicators.h>
#include <zmk/keymap.h>
#include <zmk/rgb_underglow.h>
#include <zmk/usb.h>
#include <adv360/status_led_policy.h>

#include "adv360_build_role.h"

/* Peripheral-only split API (zmk_split_bt_peripheral_is_bonded/connected).
 * adv360_build_role.h must be included first: ADV360_IS_SPLIT_PERIPHERAL_BUILD
 * is used in the #if below, and an undefined macro there would evaluate to 0,
 * silently dropping this include on peripheral builds. */
#if ADV360_IS_SPLIT_PERIPHERAL_BUILD
#include <zmk/split/bluetooth/peripheral.h>
#endif

#include "adv360_split_sync.h"
#include "adv360_keytype_helper.h"
#include "adv360_status_render.h"
#include "adv360_zmk_compat.h"

/* Fixed render-only timing constants — not part of the split-sync protocol. */
/* 30 s: matches Kinesis stock LED timeout */
#define ADV360_STATUS_LEDS_PROFILE_TIMEOUT_SEC 30
/* 80 ms: suppresses burst writes on rapid layer rolls */
#define ADV360_STATUS_LEDS_LAYER_DEBOUNCE_MS   80
/* 40 ms: BLE round-trip buffer so both halves update together */
#define ADV360_STATUS_LEDS_LOCAL_SYNC_DELAY_MS 40
/* 100 ms: 10 Hz render rate; smooth but lightweight */
#define ADV360_STATUS_LEDS_INTERVAL_MS         100
/* 1000 ms: while the display is blanked (idle/sleep/USB-only policy) there is
 * nothing to animate, so the render tick slows to this cadence to let the SoC
 * stay in low-power idle longer.  Unblank transitions arrive via the activity/
 * USB/endpoint event listeners (k_work_reschedule(K_NO_WAIT)); the only timed
 * unblank is the startup-blank window, which the work handler accounts for by
 * clamping the next delay to startup_blank_until. */
#define ADV360_STATUS_LEDS_BLANK_INTERVAL_MS   1000
/* ZMK loads persisted underglow settings from main() after APPLICATION init.
 * Defer takeover so a saved underglow-on state cannot restart its timer after
 * this module has already turned it off. */
#define ADV360_STATUS_LEDS_TAKEOVER_DELAY_MS   1000
/* 1000 ms: the one-shot startup zmk_rgb_underglow_off() submits an async strip
 * clear that can land a tick or two later and overdraw the rendered frame.  The
 * dirty-frame skip would otherwise let that stale black clear persist (the next
 * tick renders an identical frame and skips the write), so force unconditional
 * strip writes for this long after underglow_off() runs. */
#define ADV360_STATUS_LEDS_FORCE_WRITE_MS      1000
/* 2000 ms: keep a low-rate heartbeat write even when the logical LED frame is
 * unchanged. WS2812 LEDs latch their last successfully received frame, so a
 * missed clear can otherwise leave a stale physical LED on while the firmware's
 * cached frame is already black and the dirty-frame skip suppresses retries. */
#define ADV360_STATUS_LEDS_REFRESH_MS          2000

/* Blink half-periods (one tick = ADV360_STATUS_LEDS_INTERVAL_MS = 100 ms). */
#define ADV360_BLINK_FAST_TICKS    3  /* 300 ms half-period / 600 ms cycle */
#define ADV360_BLINK_USB_TICKS     8  /* 800 ms half-period / 1600 ms cycle */
#define ADV360_BLINK_PREVIEW_TICKS 10 /* 1000 ms half-period / 2000 ms cycle */
#define ADV360_BLINK_SLOW_TICKS    12 /* 1200 ms half-period / 2400 ms cycle */

/* Maximum length for the common diagnostics suffix written by
 * adv360_status_append_common_report().  If the formatted string exceeds this
 * limit it will be silently truncated at runtime and a LOG_WRN will fire.
 *
 * If you add fields to adv360_status_append_common_report() and start seeing
 * the truncation warning, increase this value.  Update ADV360_COMMON_REPORT_MIN_LEN
 * below at the same time so the BUILD_ASSERT continues to catch accidental shrinkage.
 */
#define ADV360_COMMON_REPORT_MAX 224

/* Conservative minimum for adv360_status_append_common_report() at maximum
 * numeric widths and the longest sync-mode/policy strings, including a null
 * terminator and margin. When adding fields, increase this value and
 * ADV360_COMMON_REPORT_MAX together so the assertion stays meaningful. */
#define ADV360_COMMON_REPORT_MIN_LEN 165
BUILD_ASSERT(ADV360_COMMON_REPORT_MAX >= ADV360_COMMON_REPORT_MIN_LEN,
             "ADV360_COMMON_REPORT_MAX is too small for the common report at maximum field "
             "widths; increase it and ADV360_COMMON_REPORT_MIN_LEN together when adding fields");

/* Static diagnostic scratch storage keeps adv360_status_append_report() from
 * adding another large local buffer on top of adv360_version_behavior's report
 * generation path. */
#if ADV360_IS_CENTRAL_BUILD
static char adv360_common_report_buf[ADV360_COMMON_REPORT_MAX];
static K_MUTEX_DEFINE(adv360_common_report_mutex);
#endif

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);
#include "adv360_log_utils.h"

#if !DT_HAS_CHOSEN(zmk_underglow)
#error "ADV360_STATUS_LEDS requires chosen zmk,underglow"
#endif

#define STRIP_NODE DT_CHOSEN(zmk_underglow)
#define STRIP_NUM_PIXELS DT_PROP(STRIP_NODE, chain_length)
#define ADV360_HAVE_EXT_POWER_DT DT_HAS_COMPAT_STATUS_OKAY(zmk_ext_power_generic)

#if STRIP_NUM_PIXELS < 3
#error "ADV360_STATUS_LEDS expects at least three LEDs"
#endif

/* Advantage status display is three LEDs even if the chosen strip chains more. */
#define ADV360_STATUS_LED_COUNT 3

/* Fixed Kinesis-style status palette. Keep colors internal for now. */
#define ADV360_COLOR_MOD                  0xFFFFFF
#define ADV360_COLOR_SYNC_LOST            0xFF8C00
#define ADV360_COLOR_BLE_ALERT            0xFF0000
#define ADV360_COLOR_BATTERY_LOW          0xFF0000
#define ADV360_COLOR_BATTERY_MID          0xFFFF00
#define ADV360_COLOR_BATTERY_HIGH         0x00FF00
#define ADV360_COLOR_BATTERY_USB_POWERED  0x00FFFF
#define ADV360_COLOR_CAPS_WORD            0x00FFFF
#define ADV360_COLOR_DYNAMIC_MACRO_REC    0xFF0000
#define ADV360_COLOR_LOW_BATTERY_WARNING  0xFF0000
#define LED_RGB(hex) \
    ((struct led_rgb){ \
        .r = (uint8_t)(((hex) & 0xFF0000) >> 16), \
        .g = (uint8_t)(((hex) & 0x00FF00) >> 8), \
        .b = (uint8_t)(((hex) & 0x0000FF) >> 0), \
    })

static const struct device *const led_strip = DEVICE_DT_GET(STRIP_NODE);
#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_EXT_POWER) && ADV360_HAVE_EXT_POWER_DT
static const struct device *const ext_power =
    DEVICE_DT_GET(DT_INST(0, zmk_ext_power_generic));
#endif

static void status_work_handler(struct k_work *work);

static struct led_rgb pixels[STRIP_NUM_PIXELS];
/* Last frame actually pushed to the strip, used by the dirty-frame skip in
 * status_work_handler() to avoid re-flushing an unchanged frame every tick. */
static struct led_rgb last_sent_pixels[STRIP_NUM_PIXELS];
static bool           last_sent_pixels_valid;
static int64_t        force_write_until;
static int64_t        next_refresh_at;
static uint8_t current_brightness = CONFIG_ADV360_STATUS_LED_BRIGHTNESS;
static K_WORK_DELAYABLE_DEFINE(status_work, status_work_handler);

/* LED strip drivers can perform synchronous bus work. Keep status rendering off
 * Zephyr's global system workqueue so a slow or wedged strip backend cannot
 * stall unrelated keyboard, Bluetooth, or settings work. */
#define ADV360_STATUS_WORKQ_STACK_SIZE 2048
#define ADV360_STATUS_WORKQ_PRIORITY   10
static struct k_work_q adv360_status_workq;
static K_THREAD_STACK_DEFINE(adv360_status_workq_stack, ADV360_STATUS_WORKQ_STACK_SIZE);
static bool adv360_status_workq_started;

static int adv360_status_work_schedule(k_timeout_t delay)
{
    if (adv360_status_workq_started) {
        return k_work_schedule_for_queue(&adv360_status_workq, &status_work, delay);
    }
    return k_work_schedule(&status_work, delay);
}

static int adv360_status_work_reschedule(k_timeout_t delay)
{
    if (adv360_status_workq_started) {
        return k_work_reschedule_for_queue(&adv360_status_workq, &status_work, delay);
    }
    return k_work_reschedule(&status_work, delay);
}

static bool underglow_off_done;
static uint32_t tick_count;
static bool battery_mode;
static int64_t startup_blank_until;

#if ADV360_HAVE_PERIPHERAL_BATTERY_EVENT && ADV360_IS_CENTRAL_BUILD
static uint8_t adv360_peripheral_battery;
static bool adv360_peripheral_battery_known;
static int64_t adv360_peripheral_battery_at;
#endif

/* Caps Word state (central only; peripheral receives lock indicators via sync). */
#if ADV360_HAVE_CAPS_WORD_EVENT && ADV360_IS_CENTRAL_BUILD
static bool adv360_caps_word_active;
#endif

/* One-shot out-of-range layer warning guards: reset to false when the active
 * layer returns to the valid range so a subsequent OOR layer re-triggers the
 * warning.  Separate flags for the central and peripheral render paths. */
#if ADV360_IS_CENTRAL_BUILD
static bool warned_oor_layer_central;
static bool warned_oor_profile_central;
#else
static bool warned_oor_layer_peripheral;
#endif

/* Alias the canonical HID indicator bits so call sites read as plain English
 * rather than as raw ZMK indicator macro names. */
#define HID_NUMLOCK_BIT    HID_INDICATOR_NUM_LOCK
#define HID_CAPSLOCK_BIT   HID_INDICATOR_CAPS_LOCK
#define HID_SCROLLLOCK_BIT HID_INDICATOR_SCROLL_LOCK

/* Layer index that permanently shows the profile indicator (central only).
 * Configured via CONFIG_ADV360_STATUS_LEDS_PROFILE_LAYER; defaults to 3 to
 * match the Kinesis stock Mod layer position. */
#define ADV360_STATUS_LEDS_PROFILE_LAYER CONFIG_ADV360_STATUS_LEDS_PROFILE_LAYER

#define ADV360_LEFT_CAPS_SHIFT_LED 0
#define ADV360_LEFT_PROFILE_LED    1
#define ADV360_LEFT_LAYER_LED      2
#define ADV360_RIGHT_LAYER_LED     0
#define ADV360_RIGHT_SCROLL_LED    1
#define ADV360_RIGHT_NUM_LED       2

/* color tables */

#if ADV360_IS_CENTRAL_BUILD
static const struct led_rgb bt_colors[] = {
    LED_RGB(0xFFFFFF),
    LED_RGB(0x0000FF),
    LED_RGB(0xFF0000),
    LED_RGB(0x00FF00),
    LED_RGB(0xFFFF00)};
#endif

/* Layer 0–7 color mapping.  Layer 8 is an orange sentinel shared by any
 * out-of-range layer (9+); a LOG_WRN fires at runtime for layers beyond 8.
 * To add distinct colors for more layers, extend this table and update the
 * comment in Kconfig (ADV360_STATUS_LEDS_PROFILE_LAYER). */
static const struct led_rgb layer_colors[] = {
    LED_RGB(0x000000),
    LED_RGB(0xFFFFFF),
    LED_RGB(0x0000FF),
    LED_RGB(0x00FF00),
    LED_RGB(0xFF0000),
    LED_RGB(0xFF00FF),
    LED_RGB(0x00FFFF),
    LED_RGB(0xFFFF00),
    LED_RGB(0xFF6600)}; /* layer 8 / out-of-range sentinel: orange */

__weak bool adv360_dynamic_macro_is_recording(void) { return false; }

static bool blink(uint8_t period_ticks)
{
    __ASSERT_NO_MSG(period_ticks > 0);
    return ((tick_count / period_ticks) % 2) != 0;
}

/* Blink phase helpers: true for the lit or dark half of the cycle. */
static bool blink_on(uint8_t period_ticks)  { return  blink(period_ticks); }
static bool blink_off(uint8_t period_ticks) { return !blink(period_ticks); }

#if ADV360_IS_CENTRAL_BUILD
static int adv360_status_append_common_report(char *buf, size_t len)
{
    if (len == 0) {
        return 0;
    }
    const char *policy =
        IS_ENABLED(CONFIG_ADV360_STATUS_LEDS_POLICY_USB_ONLY)   ? "usb-only"   :
        IS_ENABLED(CONFIG_ADV360_STATUS_LEDS_POLICY_IDLE_SLEEP) ? "idle-sleep" :
        IS_ENABLED(CONFIG_ADV360_STATUS_LEDS_POLICY_SLEEP)      ? "sleep"      : "always";
    return snprintk(
        buf, len,
        " status-proto=%u rgb-takeover=%s sync-enabled=%s sync-mode=%s"
        " sync-timeout-sec=%d battery-warning=%s warning-level=%d"
        " led-policy=%s",
        ADV360_STATUS_PAYLOAD_VERSION,
        adv360_yes_no(IS_ENABLED(CONFIG_ADV360_STATUS_LEDS_TAKE_OVER_RGB)),
        adv360_yes_no(adv360_split_sync_enabled()),
        ADV360_PERIODIC_SYNC_ACTIVE ? "periodic-compat" : "event",
        ADV360_STATUS_LEDS_SYNC_TIMEOUT_SEC,
        adv360_yes_no(IS_ENABLED(CONFIG_ADV360_STATUS_LEDS_LOW_BATTERY_WARNING)),
#ifdef CONFIG_ADV360_STATUS_LEDS_LOW_BATTERY_WARNING_LEVEL
        CONFIG_ADV360_STATUS_LEDS_LOW_BATTERY_WARNING_LEVEL,
#else
        0,
#endif
        policy);
}
#endif /* ADV360_IS_CENTRAL_BUILD */

/* caps/shift LED color (central only) */
#if ADV360_IS_CENTRAL_BUILD
#if ADV360_HAVE_CAPS_WORD_EVENT
static bool adv360_caps_word_is_active(void);
#endif

static struct led_rgb caps_shift_led_color(void)
{
    bool caps  = zmk_hid_indicators_get_current_profile() & HID_CAPSLOCK_BIT;
    bool shift = zmk_hid_get_explicit_mods() & (MOD_LSFT | MOD_RSFT);
    if (caps || shift) {
        return LED_RGB(ADV360_COLOR_MOD);
    }
#if ADV360_HAVE_CAPS_WORD_EVENT
    if (adv360_caps_word_is_active()) {
        return LED_RGB(ADV360_COLOR_CAPS_WORD);
    }
#endif
    return LED_RGB(0x000000);
}
#endif /* ADV360_IS_CENTRAL_BUILD */

/* central rendering helpers */

#if ADV360_IS_CENTRAL_BUILD

static int last_profile = -1;
static int64_t profile_show_until;
static uint8_t displayed_layer;
static uint8_t pending_layer;
static int64_t pending_layer_since;
static K_MUTEX_DEFINE(adv360_central_state_mutex);
/*
 * Two-stage layer tracking (central only)
 *
 * Stage 1 — stable_display_layer(): debounces rapid layer changes so the
 * payload broadcast to the peripheral only updates once the active layer
 * has been stable for ADV360_STATUS_LEDS_LAYER_DEBOUNCE_MS.  This prevents
 * a burst of GATT writes when the user rolls through transient layers.
 *
 * Stage 2 — delayed_display_layer(): holds the *central's own* layer LED
 * at the previously displayed value for ADV360_STATUS_LEDS_LOCAL_SYNC_DELAY_MS
 * after a layer change is first seen.  This compensates for the BLE/GATT
 * round-trip so both halves' layer indicators change at approximately the
 * same instant, rather than the central updating immediately while the
 * peripheral lags.
 *
 * render_status() feeds the stable layer into delayed_display_layer() so the
 * two stages compose: the payload is debounced first, then the local render
 * is delayed to match the peripheral's visual update time.
 */
static uint8_t local_render_layer;
static bool    local_render_layer_init;
static uint8_t pending_render_layer;
static bool    pending_render_layer_valid;
static int64_t pending_render_at;

static uint8_t delayed_display_layer(uint8_t current)
{
    int64_t now = k_uptime_get();

    if (!local_render_layer_init) {
        local_render_layer      = current;
        local_render_layer_init = true;
        return local_render_layer;
    }

    if (current == local_render_layer) {
        pending_render_layer_valid = false;
        return local_render_layer;
    }

    if (!pending_render_layer_valid || current != pending_render_layer) {
        pending_render_layer       = current;
        pending_render_layer_valid = true;
        pending_render_at          = now + ADV360_STATUS_LEDS_LOCAL_SYNC_DELAY_MS;
    }

    if (pending_render_layer_valid && now >= pending_render_at) {
        local_render_layer         = pending_render_layer;
        pending_render_layer_valid = false;
    }

    return local_render_layer;
}

static uint8_t stable_display_layer(void)
{
    uint8_t current = zmk_keymap_highest_layer_active();
    int64_t now     = k_uptime_get();

    if (current == displayed_layer) {
        pending_layer = current;
        return displayed_layer;
    }

    /*
     * Layer 0 (base) is exempt from the debounce delay so that returning to the
     * base layer is shown on the very next render. Checking it before the
     * pending-layer comparison is what actually makes the return immediate:
     * deferring the exemption until current == pending_layer would cost one
     * extra render pass. Transient layers are still debounced to avoid
     * GATT-write bursts during rapid layer rolls.
     */
    if (current == 0) {
        pending_layer   = current;
        displayed_layer = current;
        return displayed_layer;
    }

    if (current != pending_layer) {
        pending_layer       = current;
        pending_layer_since = now;
        return displayed_layer;
    }

    if (now - pending_layer_since >= ADV360_STATUS_LEDS_LAYER_DEBOUNCE_MS) {
        displayed_layer = current;
    }

    return displayed_layer;
}

static bool update_and_check_profile_timer(uint8_t layer, int profile)
{
    if (last_profile < 0) {
        last_profile = profile;
    } else if (profile != last_profile) {
        last_profile       = profile;
        profile_show_until = k_uptime_get() +
            ((int64_t)ADV360_STATUS_LEDS_PROFILE_TIMEOUT_SEC * 1000);
    }
    return layer == ADV360_STATUS_LEDS_PROFILE_LAYER ||
           k_uptime_get() < profile_show_until;
}

#if ADV360_HAVE_PERIPHERAL_BATTERY_EVENT
struct adv360_peripheral_battery_snapshot {
    bool known;
    uint8_t battery;
    int64_t at;
};

static struct adv360_peripheral_battery_snapshot adv360_peripheral_battery_snapshot(void)
{
    k_mutex_lock(&adv360_central_state_mutex, K_FOREVER);
    struct adv360_peripheral_battery_snapshot snapshot = {
        .known   = adv360_peripheral_battery_known,
        .battery = adv360_peripheral_battery,
        .at      = adv360_peripheral_battery_at,
    };
    k_mutex_unlock(&adv360_central_state_mutex);
    return snapshot;
}
#endif

static bool adv360_battery_mode_active(void)
{
    k_mutex_lock(&adv360_central_state_mutex, K_FOREVER);
    bool active = battery_mode;
    k_mutex_unlock(&adv360_central_state_mutex);
    return active;
}

#if ADV360_HAVE_CAPS_WORD_EVENT
static bool adv360_caps_word_is_active(void)
{
    k_mutex_lock(&adv360_central_state_mutex, K_FOREVER);
    bool active = adv360_caps_word_active;
    k_mutex_unlock(&adv360_central_state_mutex);
    return active;
}
#endif

static struct adv360_status_payload adv360_current_payload_locked(void)
{
    int profile = zmk_ble_active_profile_index();
    if (profile < 0) {
        profile = 0;
    }
    uint8_t layer = stable_display_layer();

    uint8_t flags = 0;
    if (zmk_ble_active_profile_is_open()) {
        flags |= ADV360_STATUS_FLAG_PROFILE_OPEN;
    }
    if (zmk_ble_active_profile_is_connected()) {
        flags |= ADV360_STATUS_FLAG_PROFILE_CONNECTED;
    }
    if (zmk_usb_is_powered()) {
        flags |= ADV360_STATUS_FLAG_USB_POWERED;
    }
    if (update_and_check_profile_timer(layer, profile)) {
        flags |= ADV360_STATUS_FLAG_SHOW_PROFILE;
    }
    if (battery_mode) {
        flags |= ADV360_STATUS_FLAG_BATTERY_MODE;
    }
    if (adv360_dynamic_macro_is_recording()) {
        flags |= ADV360_STATUS_FLAG_DYNAMIC_MACRO_RECORDING;
    }

    return (struct adv360_status_payload){
        .version    = ADV360_STATUS_PAYLOAD_VERSION,
        .seq        = 0, /* filled in by adv360_maybe_sync_payload */
        .layer      = layer,
        .profile    = (uint8_t)profile,
        .flags      = flags,
        .brightness = current_brightness,
        .indicators = zmk_hid_indicators_get_current_profile(),
        .battery    = zmk_battery_state_of_charge()};
}

/* Non-static: declared in adv360_split_sync.h and called from
 * adv360_split_sync.c (adv360_request_peripheral_bootloader) to build the
 * status payload; also used internally by the version report and rendering. */
struct adv360_status_payload adv360_current_payload(void)
{
    k_mutex_lock(&adv360_central_state_mutex, K_FOREVER);
    struct adv360_status_payload payload = adv360_current_payload_locked();
    k_mutex_unlock(&adv360_central_state_mutex);
    return payload;
}

int adv360_status_append_report(char *buf, size_t len)
{
    if (len == 0) {
        return 0;
    }
    struct adv360_status_payload payload = adv360_current_payload();
    int64_t now             = k_uptime_get();
    int64_t next_resend     = adv360_sync_next_resend_at();
    int64_t next_resend_ms  = next_resend > now ? next_resend - now : 0;
    k_mutex_lock(&adv360_common_report_mutex, K_FOREVER);
    char *common = adv360_common_report_buf;
    common[0] = '\0';
    {
        int n = adv360_status_append_common_report(common, ADV360_COMMON_REPORT_MAX);
        if (n < 0 || (size_t)n >= ADV360_COMMON_REPORT_MAX) {
            LOG_WRN("Adv360 common status report truncated; increase ADV360_COMMON_REPORT_MAX");
        }
    }

    int64_t periph_bat_age  = -1;
    int     periph_battery   = -1;
    bool    periph_bat_known = false;
#if ADV360_HAVE_PERIPHERAL_BATTERY_EVENT
    struct adv360_peripheral_battery_snapshot periph = adv360_peripheral_battery_snapshot();
    if (periph.known) {
        periph_bat_age   = now - periph.at;
        periph_battery   = periph.battery;
        periph_bat_known = true;
    }
#endif

    int written = snprintk(
        buf, len,
        " status-role=central layer=%u profile=%u profile-open=%s"
        " profile-connected=%s usb=%s battery=%u brightness=%u"
        " periph-conn=%s status-sync-handle=%s status-sync-ready=%s"
        " status-write-in-flight=%s next-resync-ms=%lld sync-resend-sec=%d"
        " discovery-settle-ms=%d discovery-gate-poll-ms=%d"
        " caps-word-support=%s host-native-batteries=%s"
        " periph-battery-support=%s periph-battery-fetching=%s"
        " periph-battery-known=%s periph-battery=%d periph-battery-age-ms=%lld%s",
        payload.layer, payload.profile,
        adv360_yes_no(payload.flags & ADV360_STATUS_FLAG_PROFILE_OPEN),
        adv360_yes_no(payload.flags & ADV360_STATUS_FLAG_PROFILE_CONNECTED),
        adv360_yes_no(payload.flags & ADV360_STATUS_FLAG_USB_POWERED),
        payload.battery, payload.brightness,
        adv360_yes_no(adv360_sync_have_peripheral_conn()),
        adv360_yes_no(adv360_sync_status_handle() != 0),
        adv360_yes_no(adv360_sync_is_ready()),
        adv360_yes_no(adv360_sync_write_in_flight()),
        (long long)next_resend_ms,
        ADV360_STATUS_LEDS_SYNC_RESEND_SEC,
#ifdef CONFIG_ADV360_PRIVATE_SPLIT_SYNC_SETTLE_MS
        CONFIG_ADV360_PRIVATE_SPLIT_SYNC_SETTLE_MS,
#else
        0,
#endif
        ADV360_PRIVATE_SPLIT_SYNC_GATE_POLL_MS,
        adv360_yes_no(ADV360_HAVE_CAPS_WORD_EVENT),
        adv360_yes_no(IS_ENABLED(CONFIG_ADV360_NATIVE_HOST_BATTERIES)),
        adv360_yes_no(ADV360_HAVE_PERIPHERAL_BATTERY_EVENT),
        adv360_yes_no(IS_ENABLED(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING)),
        adv360_yes_no(periph_bat_known),
        periph_battery,
        (long long)periph_bat_age,
        common);
    k_mutex_unlock(&adv360_common_report_mutex);
    return written;
}

#endif /* ADV360_IS_CENTRAL_BUILD */


void adv360_trigger_render(void)
{
    if (IS_ENABLED(CONFIG_ADV360_STATUS_LEDS_TAKE_OVER_RGB)) {
        adv360_status_work_reschedule(K_NO_WAIT);
    }
}

uint8_t adv360_status_leds_get_brightness(void) { return current_brightness; }

int adv360_status_leds_set_brightness(uint8_t value)
{
    value = CLAMP(value, 1, 100);
#if ADV360_IS_CENTRAL_BUILD
    k_mutex_lock(&adv360_central_state_mutex, K_FOREVER);
    if (value == current_brightness) {
        k_mutex_unlock(&adv360_central_state_mutex);
        return 0;
    }
    current_brightness = value;
    struct adv360_status_payload payload = adv360_current_payload_locked();
    k_mutex_unlock(&adv360_central_state_mutex);
    adv360_maybe_sync_payload(payload);
#else
    if (value == current_brightness) {
        return 0;
    }
    current_brightness = value;
#endif
    adv360_status_work_reschedule(K_NO_WAIT);
    return 0;
}

void adv360_status_leds_load_brightness(uint8_t value)
{
#if ADV360_IS_CENTRAL_BUILD
    k_mutex_lock(&adv360_central_state_mutex, K_FOREVER);
    current_brightness = CLAMP(value, 1, 100);
    k_mutex_unlock(&adv360_central_state_mutex);
#else
    current_brightness = CLAMP(value, 1, 100);
#endif
}

/* pixel helpers */

static void set_pixel(int index, struct led_rgb color)
{
    if (index >= 0 && index < STRIP_NUM_PIXELS) {
        pixels[index] = color;
    }
}

static void set_all_pixels(struct led_rgb color)
{
    for (int i = 0; i < STRIP_NUM_PIXELS; i++) {
        pixels[i] = color;
    }
}

static void clear_pixels(void) { set_all_pixels(LED_RGB(0x000000)); }

/* Compare the freshly-rendered frame against the last one pushed to the strip,
 * field-by-field so any per-pixel scratch/padding byte the led_strip driver may
 * use for its own bookkeeping is ignored. */
static bool pixels_match_last_sent(void)
{
    for (int i = 0; i < STRIP_NUM_PIXELS; i++) {
        if (pixels[i].r != last_sent_pixels[i].r ||
            pixels[i].g != last_sent_pixels[i].g ||
            pixels[i].b != last_sent_pixels[i].b) {
            return false;
        }
    }
    return true;
}

/* battery display (&advst hold) */

static struct led_rgb battery_color_for_soc(uint8_t soc)
{
    if (soc < 30) {
        return LED_RGB(ADV360_COLOR_BATTERY_LOW);
    }
    if (soc < 70) {
        return LED_RGB(ADV360_COLOR_BATTERY_MID);
    }
    return LED_RGB(ADV360_COLOR_BATTERY_HIGH);
}

/* Maps battery deciles to LED counts; see adv360_status_render.h. */

static struct led_rgb layer_status_color(uint8_t layer_color, bool dynamic_macro_recording)
{
    if (dynamic_macro_recording && blink_on(ADV360_BLINK_FAST_TICKS)) {
        return LED_RGB(ADV360_COLOR_DYNAMIC_MACRO_REC);
    }
    return layer_colors[layer_color];
}

static uint8_t layer_color_index_for_layer(uint8_t layer, bool *warned_oor_layer)
{
    if (layer >= ARRAY_SIZE(layer_colors)) {
        if (!*warned_oor_layer) {
            LOG_WRN("Layer %u has no colour mapping (max %zu); using fallback colour",
                    layer, ARRAY_SIZE(layer_colors) - 1);
            *warned_oor_layer = true;
        }
        return (uint8_t)(ARRAY_SIZE(layer_colors) - 1);
    }

    *warned_oor_layer = false;
    return layer;
}

/* Render helper: light `lit` solid LEDs then optionally one blinking preview
 * LED if soc is in the upper half of its decile (soc % 10 >= 5) and there is
 * a pixel slot available. */
static void render_battery_leds(uint8_t soc)
{
    uint8_t lit = adv360_battery_led_count_for_soc(soc);
    struct led_rgb color = battery_color_for_soc(soc);
    bool upper_half = (soc % 10 >= 5);
    /* Preview LED uses the next SoC's color in case a band boundary is crossed
     * (e.g. 29% previews a yellow LED, not red, because the next decile is in
     * the yellow band).  At deciles where all three status LEDs are already lit
     * the preview slot is unavailable and show_preview is false. */
    uint8_t preview_soc = adv360_battery_preview_soc(soc);
    struct led_rgb preview_color = battery_color_for_soc(preview_soc);
    uint8_t preview_idx = lit; /* LED index of the blinking preview */
    bool show_preview = upper_half && preview_idx < ADV360_STATUS_LED_COUNT;

    /* Critically low (0–9 %): fast-blink the single red LED to distinguish
     * from 10–19 % (which also shows one steady red LED).  Pixels are already
     * cleared by the caller; returning early leaves them black.
     * blink_off: true during the dark half-period → skip rendering → LED stays off. */
    if (soc < 10 && blink_off(ADV360_BLINK_FAST_TICKS)) {
        return;
    }

    for (int i = 0; i < lit && i < ADV360_STATUS_LED_COUNT; i++) {
        set_pixel(i, color);
    }
    if (show_preview && blink_on(ADV360_BLINK_PREVIEW_TICKS)) {
        set_pixel(preview_idx, preview_color);
    }
}

static void render_battery_status(void)
{
    uint8_t soc = zmk_battery_state_of_charge();

    clear_pixels();

#if IS_ENABLED(CONFIG_ADV360_STATUS_LEDS_BATTERY_SHOW_PERIPHERAL) && \
    ADV360_IS_CENTRAL_BUILD && \
    ADV360_HAVE_PERIPHERAL_BATTERY_EVENT
    /* Dual-half summary: local battery on LED 0, peripheral on LED 2. */
    struct adv360_peripheral_battery_snapshot periph = adv360_peripheral_battery_snapshot();
    if (periph.known && adv360_sync_have_peripheral_conn()) {
        uint8_t p_soc = periph.battery;
        struct led_rgb color = battery_color_for_soc(soc);
        struct led_rgb peri_color = battery_color_for_soc(p_soc);

        bool upper_half   = (soc   % 10 >= 5);
        bool p_upper_half = (p_soc % 10 >= 5);
        uint8_t preview_soc   = adv360_battery_preview_soc(soc);
        uint8_t p_preview_soc = adv360_battery_preview_soc(p_soc);

        /* Critically low (< 10 %): fast-blink each half's LED based on that half's
         * own SoC.  blink_off(ADV360_BLINK_FAST_TICKS) is true during the dark
         * half-period; the pixel stays at the cleared black from above.  Each half's
         * pixel is suppressed only when that half is critically low — a critically-low
         * local battery no longer prevents the peripheral pixel from rendering, and
         * vice versa. */
        if (!(soc < 10 && blink_off(ADV360_BLINK_FAST_TICKS))) {
            set_pixel(0, (upper_half && blink_on(ADV360_BLINK_PREVIEW_TICKS))
                             ? battery_color_for_soc(preview_soc)
                             : color);
        }
        if (!(p_soc < 10 && blink_off(ADV360_BLINK_FAST_TICKS))) {
            set_pixel(2, (p_upper_half && blink_on(ADV360_BLINK_PREVIEW_TICKS))
                             ? battery_color_for_soc(p_preview_soc)
                             : peri_color);
        }

        if (zmk_usb_is_powered() && blink_on(ADV360_BLINK_USB_TICKS)) {
            set_pixel(1, LED_RGB(ADV360_COLOR_BATTERY_USB_POWERED));
        }
        return;
    }
#endif

    render_battery_leds(soc);
    if (zmk_usb_is_powered() && blink_on(ADV360_BLINK_USB_TICKS)) {
        set_pixel(2, LED_RGB(ADV360_COLOR_BATTERY_USB_POWERED));
    }
}

/* low-battery warning overlay */

static void maybe_apply_low_battery_warning(void)
{
#if IS_ENABLED(CONFIG_ADV360_STATUS_LEDS_LOW_BATTERY_WARNING)

    if (zmk_usb_is_powered()) {
        return;
    }

    uint8_t soc = zmk_battery_state_of_charge();

    /* Skip while the battery display view (&advst) is active: that view
     * already shows the level in colour, so a warning overlay is redundant. */
#if ADV360_IS_CENTRAL_BUILD
    if (adv360_battery_mode_active()) {
        return;
    }
    if (adv360_dynamic_macro_is_recording()) {
        return;
    }
#else
    {
        struct adv360_status_payload remote = {0};
        if (adv360_sync_snapshot_remote_payload(&remote) &&
            (remote.flags & (ADV360_STATUS_FLAG_BATTERY_MODE |
                             ADV360_STATUS_FLAG_DYNAMIC_MACRO_RECORDING))) {
            return;
        }
    }
#endif

    if (soc > CONFIG_ADV360_STATUS_LEDS_LOW_BATTERY_WARNING_LEVEL) {
        return;
    }
    if (blink_on(ADV360_BLINK_PREVIEW_TICKS)) {
        set_all_pixels(LED_RGB(ADV360_COLOR_LOW_BATTERY_WARNING));
    }

#endif /* LOW_BATTERY_WARNING */
}

/* brightness scaling */

static void apply_brightness(void)
{
    uint8_t brightness = CLAMP(current_brightness, 1, 100);
    /* Perceptual-ish curve: squaring makes 50% visibly dim while keeping
     * 100% at full output. */
    uint16_t scale = (uint16_t)MAX(1U, ((uint16_t)brightness * brightness) / 100U);
    for (int i = 0; i < STRIP_NUM_PIXELS; i++) {
        pixels[i].r = (uint8_t)(((uint16_t)pixels[i].r * scale) / 100);
        pixels[i].g = (uint8_t)(((uint16_t)pixels[i].g * scale) / 100);
        pixels[i].b = (uint8_t)(((uint16_t)pixels[i].b * scale) / 100);
    }
}

/* blanking policy */

static bool status_leds_should_blank_at(int64_t now_ms)
{
    /* Guard against CONFIG_ADV360_STATUS_LEDS_STARTUP_BLANK_MS=0: when the
     * blank period is zero, startup_blank_until equals now + 0 which may be 0
     * at early init.  The > 0 check prevents t=0 from being treated as
     * still-inside a blank window. */
    if (startup_blank_until > 0 && now_ms < startup_blank_until) {
        return true;
    }
    if (IS_ENABLED(CONFIG_ADV360_STATUS_LEDS_POLICY_USB_ONLY) && !zmk_usb_is_powered()) {
        return true;
    }
    enum zmk_activity_state activity = zmk_activity_get_state();
    if ((IS_ENABLED(CONFIG_ADV360_STATUS_LEDS_POLICY_SLEEP) ||
         IS_ENABLED(CONFIG_ADV360_STATUS_LEDS_POLICY_IDLE_SLEEP)) &&
        activity == ZMK_ACTIVITY_SLEEP) {
        return true;
    }
    if (IS_ENABLED(CONFIG_ADV360_STATUS_LEDS_POLICY_IDLE_SLEEP) &&
        activity == ZMK_ACTIVITY_IDLE) {
        return true;
    }
    return false;
}

/* main render */

static void render_status(void)
{
    clear_pixels();

#if ADV360_IS_CENTRAL_BUILD
    struct adv360_status_payload payload = adv360_current_payload();
    adv360_maybe_sync_payload(payload);

    /* The right half sees the new layer state after a small BLE/GATT delay.
     * Delay only the central half's mirrored layer LED so both layer
     * indicators change together; local-only indicators stay prompt. */
    uint8_t delayed_layer = delayed_display_layer(payload.layer);

    if (payload.flags & ADV360_STATUS_FLAG_BATTERY_MODE) {
        render_battery_status();
        return;
    }

    uint8_t layer_color = layer_color_index_for_layer(delayed_layer,
                                                       &warned_oor_layer_central);

    /* LED 0: Caps Lock / Shift / Caps Word */
    set_pixel(ADV360_LEFT_CAPS_SHIFT_LED, caps_shift_led_color());

    /* LED 1: BLE profile / status */
    bool profile_blink_off = false;
    if (payload.flags & ADV360_STATUS_FLAG_PROFILE_OPEN) {
        /* Discoverable: fast blink - off during dark phase */
        profile_blink_off = blink_off(ADV360_BLINK_FAST_TICKS);
    } else if (!(payload.flags & ADV360_STATUS_FLAG_PROFILE_CONNECTED) &&
               !(payload.flags & ADV360_STATUS_FLAG_USB_POWERED)) {
        /* Paired but not connected: slow blink */
        profile_blink_off = blink_off(ADV360_BLINK_SLOW_TICKS);
    }
    if (payload.profile >= ARRAY_SIZE(bt_colors)) {
        if (!warned_oor_profile_central) {
            LOG_WRN("Active profile %u has no colour mapping (max %zu); using fallback colour",
                    payload.profile, ARRAY_SIZE(bt_colors) - 1);
            warned_oor_profile_central = true;
        }
    } else {
        warned_oor_profile_central = false;
    }
    set_pixel(ADV360_LEFT_PROFILE_LED,
              ((payload.flags & ADV360_STATUS_FLAG_SHOW_PROFILE) && !profile_blink_off)
                  ? ((payload.profile < ARRAY_SIZE(bt_colors))
                         ? bt_colors[payload.profile]
                         : LED_RGB(0xFF00FF))
                  : LED_RGB(0x000000));

    /* LED 2: active layer. Macro recording is shown beside its key on the
     * right half through the standard global-behavior transport. */
    set_pixel(ADV360_LEFT_LAYER_LED, layer_status_color(layer_color, false));

#else /* peripheral */

    bool bt_alert = !zmk_split_bt_peripheral_is_bonded() ||
                    !zmk_split_bt_peripheral_is_connected();

    struct adv360_status_payload rp = {0};
    bool remote_fresh = adv360_sync_snapshot_remote_payload(&rp);

    if (remote_fresh) {

        if (rp.flags & ADV360_STATUS_FLAG_BATTERY_MODE) {
            render_battery_status();
            return;
        }

#if IS_ENABLED(CONFIG_ADV360_STATUS_LEDS_SHOW_PERIPHERAL_LAYER)
        uint8_t layer_color = layer_color_index_for_layer(rp.layer,
                                                          &warned_oor_layer_peripheral);
#else
        uint8_t layer_color = 0;
#endif

        /* LED 0: optional active layer display, overridden by the single
         * blinking red dynamic macro recording indicator even when ordinary
         * peripheral layer indication is disabled. */
        bool dyn_mac_rec = (rp.flags & ADV360_STATUS_FLAG_DYNAMIC_MACRO_RECORDING) != 0;
        set_pixel(ADV360_RIGHT_LAYER_LED, layer_status_color(layer_color, dyn_mac_rec));

#if IS_ENABLED(CONFIG_ADV360_STATUS_LEDS_SHOW_HOST_LOCKS)
        if (adv360_status_should_render_host_locks(remote_fresh,
                                                   (rp.flags & ADV360_STATUS_FLAG_BATTERY_MODE) != 0)) {
            /* LED 1: Scroll Lock */
            set_pixel(ADV360_RIGHT_SCROLL_LED,
                      (rp.indicators & HID_SCROLLLOCK_BIT) ? LED_RGB(ADV360_COLOR_MOD)
                                                           : LED_RGB(0x000000));

            /* LED 2: Num Lock */
            set_pixel(ADV360_RIGHT_NUM_LED,
                      (rp.indicators & HID_NUMLOCK_BIT) ? LED_RGB(ADV360_COLOR_MOD)
                                                        : LED_RGB(0x000000));
        }
#endif

    } else if (adv360_dynamic_macro_is_recording()) {
        set_pixel(ADV360_RIGHT_LAYER_LED, layer_status_color(0, true));

    } else {
        /* Sync lost or never received: show the BLE alert (red), steady
         * stale-sync amber on the layer LED, or blank until the first payload
         * arrives. (Brightness is handled separately and retains its last
         * value; see the sync handling above.) */
        if (bt_alert) {
            set_all_pixels(LED_RGB(ADV360_COLOR_BLE_ALERT));
        } else if (ADV360_PERIODIC_SYNC_ACTIVE && adv360_sync_have_remote_payload()) {
            /* Sync stale: steady amber on the layer LED. */
            set_pixel(ADV360_RIGHT_LAYER_LED,
                      LED_RGB(ADV360_COLOR_SYNC_LOST));
        } else {
            clear_pixels();
        }
    }

#endif /* ADV360_IS_CENTRAL_BUILD */
}

static void status_work_handler(struct k_work *work)
{
    ARG_UNUSED(work);
    if (!device_is_ready(led_strip)) {
        LOG_WRN_ONCE("Adv360 LED strip is not ready yet; retrying");
        adv360_status_work_schedule(K_MSEC(500)); /* 500 ms: retry until strip is ready */
        return;
    }

    tick_count++;

    if (IS_ENABLED(CONFIG_ADV360_STATUS_LEDS_TAKE_OVER_RGB) &&
        !underglow_off_done &&
        k_uptime_get() >= startup_blank_until) {
        /* startup_blank_until (not CONFIG_...STARTUP_BLANK_MS directly) ensures
         * this check and status_leds_should_blank() share the same time origin. */
        underglow_off_done = true;
        /* zmk_rgb_underglow_off() immediately disables ext power and submits
         * async work that clears the strip, so the rail is re-enabled just
         * below; that async clear can briefly overdraw this tick's render. It
         * also persists upstream underglow state as off. */
        (void)zmk_rgb_underglow_off();
        /* Force strip writes for a short window so the async clear above (which
         * may land a tick or two later) cannot be "stuck" on the strip by the
         * dirty-frame skip in the render flush below. */
        force_write_until = k_uptime_get() + ADV360_STATUS_LEDS_FORCE_WRITE_MS;
#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_EXT_POWER) && ADV360_HAVE_EXT_POWER_DT
        if (device_is_ready(ext_power)) {
            (void)ext_power_enable(ext_power);
        }
#endif
    }

#if ADV360_IS_SPLIT_PERIPHERAL_BUILD
    /* Sync brightness from the central payload before rendering so that
     * apply_brightness() always uses the current central-set value, even on
     * ticks where the display is blanked.  Keeping this out of render_status()
     * separates state-sync from pixel rendering. */
    /* Retain the last received brightness rather than reverting to the
     * compile-time default when sync goes stale.  A brief BLE reconnection
     * would otherwise cause a visible brightness change on every disconnect. */
    struct adv360_status_payload remote = {0};
    if (adv360_sync_snapshot_remote_payload(&remote)) {
        current_brightness = remote.brightness;
    }
#endif

    int64_t now_ms = k_uptime_get();
    bool blanked = status_leds_should_blank_at(now_ms);
    if (blanked) {
        clear_pixels();
    } else {
        render_status();
        maybe_apply_low_battery_warning();
    }
    apply_brightness();

    /* Dirty-frame skip: WS2812-style strips latch their state, so re-pushing an
     * identical frame just burns SPI/CPU.  Skip the update when the post-
     * brightness frame matches the last one sent, except during the forced-write
     * window after the startup underglow-off clear. */
    bool force_write = !last_sent_pixels_valid ||
                       (force_write_until > 0 && now_ms < force_write_until) ||
                       (next_refresh_at > 0 && now_ms >= next_refresh_at);
    if (force_write || !pixels_match_last_sent()) {
        int err = led_strip_update_rgb(led_strip, pixels, STRIP_NUM_PIXELS);
        if (err) {
            LOG_WRN_ONCE("Failed to update Adv360 status LEDs: %d", err);
            last_sent_pixels_valid = false; /* retry on the next tick */
        } else {
            memcpy(last_sent_pixels, pixels, sizeof(pixels));
            last_sent_pixels_valid = true;
            next_refresh_at = now_ms + ADV360_STATUS_LEDS_REFRESH_MS;
        }
    }

    /* While blanked nothing animates, so slow the tick to save power; the one
     * timed unblank (the startup-blank window) is handled by clamping the delay
     * to its remaining time so the display un-blanks on schedule. */
    int64_t next_delay_ms = ADV360_STATUS_LEDS_INTERVAL_MS;
    if (blanked) {
        next_delay_ms = ADV360_STATUS_LEDS_BLANK_INTERVAL_MS;
        if (startup_blank_until > 0) {
            int64_t until_unblank = startup_blank_until - now_ms;
            if (until_unblank > 0 && until_unblank < next_delay_ms) {
                next_delay_ms = until_unblank;
            }
        }
    }
    adv360_status_work_schedule(K_MSEC(next_delay_ms));
}

/* behaviors */

/* &advst (battery/status display) */

static int adv360_status_behavior_pressed(struct zmk_behavior_binding *binding,
                                          struct zmk_behavior_binding_event event)
{
    ARG_UNUSED(binding);
    ARG_UNUSED(event);
    if (!IS_ENABLED(CONFIG_ADV360_STATUS_LEDS_TAKE_OVER_RGB)) {
        return ZMK_BEHAVIOR_OPAQUE;
    }
    /* BEHAVIOR_LOCALITY_GLOBAL ensures this handler runs on the central half
     * even when &advst is bound on a peripheral key, so battery_mode is only
     * ever read by the central render path.  The peripheral deduces battery
     * mode from the sync payload flags (ADV360_STATUS_FLAG_BATTERY_MODE)
     * rather than from this local variable. */
#if ADV360_IS_CENTRAL_BUILD
    k_mutex_lock(&adv360_central_state_mutex, K_FOREVER);
    battery_mode = true;
    struct adv360_status_payload payload = adv360_current_payload_locked();
    k_mutex_unlock(&adv360_central_state_mutex);
    adv360_maybe_sync_payload(payload);
#else
    battery_mode = true;
#endif
    adv360_status_work_reschedule(K_NO_WAIT);
    return ZMK_BEHAVIOR_OPAQUE;
}

static int adv360_status_behavior_released(struct zmk_behavior_binding *binding,
                                           struct zmk_behavior_binding_event event)
{
    ARG_UNUSED(binding);
    ARG_UNUSED(event);
    if (!IS_ENABLED(CONFIG_ADV360_STATUS_LEDS_TAKE_OVER_RGB)) {
        return ZMK_BEHAVIOR_OPAQUE;
    }
    /* See battery_mode comment in adv360_status_behavior_pressed above. */
#if ADV360_IS_CENTRAL_BUILD
    k_mutex_lock(&adv360_central_state_mutex, K_FOREVER);
    battery_mode = false;
    struct adv360_status_payload payload = adv360_current_payload_locked();
    k_mutex_unlock(&adv360_central_state_mutex);
    adv360_maybe_sync_payload(payload);
#else
    battery_mode = false;
#endif
    adv360_status_work_reschedule(K_NO_WAIT);
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api adv360_status_behavior_driver_api = {
    .binding_pressed  = adv360_status_behavior_pressed,
    .binding_released = adv360_status_behavior_released,
    .locality         = BEHAVIOR_LOCALITY_GLOBAL,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .get_parameter_metadata = zmk_behavior_get_empty_param_metadata,
#endif
};

#define ADV360_STATUS_BEHAVIOR_DEFINE(n) \
    BEHAVIOR_DT_INST_DEFINE(n, NULL, NULL, NULL, NULL, POST_KERNEL, \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, \
                            &adv360_status_behavior_driver_api);

DT_INST_FOREACH_STATUS_OKAY(ADV360_STATUS_BEHAVIOR_DEFINE)

/* event listeners */

/* peripheral battery (central only) */

#if ADV360_HAVE_PERIPHERAL_BATTERY_EVENT && ADV360_IS_CENTRAL_BUILD
static int adv360_peripheral_battery_listener(const zmk_event_t *eh)
{
    const struct zmk_peripheral_battery_state_changed *ev =
        as_zmk_peripheral_battery_state_changed(eh);
    if (ev == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }
    k_mutex_lock(&adv360_central_state_mutex, K_FOREVER);
    adv360_peripheral_battery       = ev->state_of_charge;
    adv360_peripheral_battery_at    = k_uptime_get();
    adv360_peripheral_battery_known = true;
    bool reschedule = battery_mode;
    k_mutex_unlock(&adv360_central_state_mutex);
    if (reschedule) {
        adv360_status_work_reschedule(K_NO_WAIT);
    }
    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(adv360_peripheral_battery, adv360_peripheral_battery_listener);
ZMK_SUBSCRIPTION(adv360_peripheral_battery, zmk_peripheral_battery_state_changed);
#endif

/* Caps Word (central only) */

#if ADV360_HAVE_CAPS_WORD_EVENT && ADV360_IS_CENTRAL_BUILD
static int adv360_caps_word_listener(const zmk_event_t *eh)
{
    const struct zmk_caps_word_state_changed *ev = as_zmk_caps_word_state_changed(eh);
    if (ev == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }
    k_mutex_lock(&adv360_central_state_mutex, K_FOREVER);
    adv360_caps_word_active = ev->active;
    k_mutex_unlock(&adv360_central_state_mutex);
    if (IS_ENABLED(CONFIG_ADV360_STATUS_LEDS_TAKE_OVER_RGB)) {
        adv360_status_work_reschedule(K_NO_WAIT);
    }
    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(adv360_caps_word, adv360_caps_word_listener);
ZMK_SUBSCRIPTION(adv360_caps_word, zmk_caps_word_state_changed);
#endif

static int adv360_status_leds_event_listener(const zmk_event_t *eh)
{
    ARG_UNUSED(eh);
    if (IS_ENABLED(CONFIG_ADV360_STATUS_LEDS_TAKE_OVER_RGB)) {
        adv360_status_work_reschedule(K_NO_WAIT);
    }
    return ZMK_EV_EVENT_BUBBLE;
}

/* module init */

static int adv360_status_leds_init(void)
{
    if (!IS_ENABLED(CONFIG_ADV360_STATUS_LEDS_TAKE_OVER_RGB)) {
        return 0;
    }

    /* Power the shared Advantage 360 LED rail only when this module owns status
     * rendering. When takeover is disabled, upstream RGB underglow manages ext
     * power itself. */
#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_EXT_POWER) && ADV360_HAVE_EXT_POWER_DT
    if (device_is_ready(ext_power)) {
        int ext_err = ext_power_enable(ext_power);
        if (ext_err < 0) {
            LOG_WRN("Adv360 EXT_POWER enable failed: %d; status LEDs may be dark", ext_err);
        }
    } else {
        LOG_WRN("Adv360 EXT_POWER device not ready; relying on default init");
    }
#endif

    struct k_work_queue_config cfg = {
        .name = "adv360_status",
    };
    k_work_queue_init(&adv360_status_workq);
    k_work_queue_start(&adv360_status_workq, adv360_status_workq_stack,
                       K_THREAD_STACK_SIZEOF(adv360_status_workq_stack),
                       ADV360_STATUS_WORKQ_PRIORITY, &cfg);
    adv360_status_workq_started = true;

    startup_blank_until = k_uptime_get() + CONFIG_ADV360_STATUS_LEDS_STARTUP_BLANK_MS;

    adv360_status_work_schedule(K_MSEC(ADV360_STATUS_LEDS_TAKEOVER_DELAY_MS));

    return 0;
}

ZMK_LISTENER(adv360_status_leds, adv360_status_leds_event_listener);
ZMK_SUBSCRIPTION(adv360_status_leds, zmk_activity_state_changed);
ZMK_SUBSCRIPTION(adv360_status_leds, zmk_usb_conn_state_changed);

#if ADV360_IS_CENTRAL_BUILD
ZMK_SUBSCRIPTION(adv360_status_leds, zmk_endpoint_changed);
ZMK_SUBSCRIPTION(adv360_status_leds, zmk_hid_indicators_changed);
ZMK_SUBSCRIPTION(adv360_status_leds, zmk_layer_state_changed);
#endif

/* See ADV360_STATUS_LEDS_INIT_PRIORITY in adv360_split_sync.h for ordering
 * rationale relative to adv360_brightness_init. */
SYS_INIT(adv360_status_leds_init, APPLICATION, ADV360_STATUS_LEDS_INIT_PRIORITY);
