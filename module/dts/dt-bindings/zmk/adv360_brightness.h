/* SPDX-License-Identifier: MIT */
#pragma once

/**
 * Named parameter values for adv360,behavior-brightness bindings.
 *
 * Include from your keymap:
 *   #include <dt-bindings/zmk/adv360_brightness.h>
 *
 * Usage examples:
 *   &advbrt ADV360_BRT_DOWN         // step brightness down
 *   &advbrt ADV360_BRT_UP           // step brightness up
 *   &advbrt ADV360_BRT_SET(25)      // set brightness to 25%
 *
 * ADV360_BRT_SET(pct) accepts 1-100. Passing 0 is not valid; it is
 * clamped to 1 and a one-time LOG_WRN is emitted at runtime.
 */
#define ADV360_BRT_DOWN    0
#define ADV360_BRT_UP      1
#define ADV360_BRT_SET(pct) ((pct) + 2)
