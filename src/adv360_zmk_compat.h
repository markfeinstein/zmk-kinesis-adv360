#ifndef ADV360_ZMK_COMPAT_H
#define ADV360_ZMK_COMPAT_H

#include <zephyr/sys/util.h>

/* Optional peripheral battery event (guards feature that may not exist in
 * every ZMK revision).  Supported ZMK releases currently declare the
 * peripheral event in battery_state_changed.h; keep the more-specific probe
 * first in case upstream splits the header later. */
#if __has_include(<zmk/events/peripheral_battery_state_changed.h>)
#define ADV360_HAVE_PERIPHERAL_BATTERY_EVENT 1
#include <zmk/events/peripheral_battery_state_changed.h>
#elif __has_include(<zmk/events/battery_state_changed.h>)
#include <zmk/events/battery_state_changed.h>
/* Supported ZMK revisions declare the peripheral event in this combined
 * header.  The generated as_zmk_peripheral_battery_state_changed() helper is a
 * function, not a preprocessor macro, so do not guard it with defined(). */
#define ADV360_HAVE_PERIPHERAL_BATTERY_EVENT 1
#else
#define ADV360_HAVE_PERIPHERAL_BATTERY_EVENT 0
#endif

/* Optional Caps Word event (also varies across ZMK revisions). */
#if __has_include(<zmk/events/caps_word_state_changed.h>)
#define ADV360_HAVE_CAPS_WORD_EVENT 1
#include <zmk/events/caps_word_state_changed.h>
#else
#define ADV360_HAVE_CAPS_WORD_EVENT 0
#endif

/* Both tested ZMK revisions expose the selected split transport object with
 * external linkage, but do not declare it in a public header. Keep this
 * compatibility boundary isolated so future ZMK updates need one obvious
 * revalidation.
 * Do not install another transport status callback: ZMK central owns the
 * transport's single callback slot. */
#if IS_ENABLED(CONFIG_ADV360_PRIVATE_SPLIT_SYNC) && \
    IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
#if !__has_include(<zmk/split/transport/central.h>)
#error "ADV360_PRIVATE_SPLIT_SYNC requires ZMK split transport status support"
#endif
#include <zmk/split/transport/central.h>
#define ADV360_HAVE_SPLIT_TRANSPORT_STATUS 1
extern const struct zmk_split_transport_central *active_transport;

static inline bool adv360_zmk_split_transport_all_connected(void)
{
    const struct zmk_split_transport_central *transport =
        __atomic_load_n(&active_transport, __ATOMIC_ACQUIRE);
    if (transport == NULL || transport->api == NULL || transport->api->get_status == NULL) {
        return false;
    }

    struct zmk_split_transport_status status = transport->api->get_status();
    return status.available && status.enabled &&
           status.connections == ZMK_SPLIT_TRANSPORT_CONNECTIONS_STATUS_ALL_CONNECTED;
}
#else
#define ADV360_HAVE_SPLIT_TRANSPORT_STATUS 0
static inline bool adv360_zmk_split_transport_all_connected(void) { return true; }
#endif

#endif /* ADV360_ZMK_COMPAT_H */
