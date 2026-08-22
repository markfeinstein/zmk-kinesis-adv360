/* SPDX-License-Identifier: MIT */

#include <zephyr/logging/log.h>
#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

static int adv360_position_diagnostics_listener(const zmk_event_t *eh)
{
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);

    LOG_INF("adv360 position=%u pressed=%u", ev->position, ev->state);
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(adv360_position_diagnostics, adv360_position_diagnostics_listener);
ZMK_SUBSCRIPTION(adv360_position_diagnostics, zmk_position_state_changed);
