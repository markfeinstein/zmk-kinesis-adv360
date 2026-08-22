/* Internal pure helpers for Advantage 360 status rendering. */
#pragma once

#include <zephyr/sys/util.h>
#include <stdint.h>

#define ADV360_BATTERY_LED_COUNT_BUCKETS 10

static const uint8_t adv360_battery_led_counts[ADV360_BATTERY_LED_COUNT_BUCKETS] = {
    1, 1, 2, 1, 2, 3, 3, 1, 2, 3,
};

static inline uint8_t adv360_battery_decile(uint8_t soc)
{
    return (uint8_t)CLAMP(soc / 10, 0, ADV360_BATTERY_LED_COUNT_BUCKETS - 1);
}

static inline uint8_t adv360_battery_led_count_for_soc(uint8_t soc)
{
    return adv360_battery_led_counts[adv360_battery_decile(soc)];
}

static inline uint8_t adv360_battery_preview_soc(uint8_t soc)
{
    return (uint8_t)MIN((uint32_t)soc + 10, 100);
}
