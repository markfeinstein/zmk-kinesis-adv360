/*
 * Shared utilities for Advantage 360 Pro behaviors.
 * Not part of the public module API.
 */
#pragma once

#include <stdbool.h>

/** Return "yes" or "no" for diagnostics output. */
#define adv360_yes_no(v) ((v) ? "yes" : "no")

/** Maximum typed-output buffer in bytes.
 *  Budget: version header with pinned upstream revisions (~330) + status,
 *  runtime HID/input counters, and consumer diagnostics (~850 worst case) +
 *  margin.  Callers that build text into a fixed-size buffer before passing it
 *  to adv360_type_text_async() should use this constant so the two stay in sync. */
#define ADV360_TYPE_BUF_MAX 1536

/**
 * Start typing text asynchronously from a dedicated low-priority thread.
 * Returns 0 on success, -EBUSY if a previous call is still in progress.
 * The text is copied internally; the caller does not need to keep the buffer alive.
 */
int adv360_type_text_async(const char *text);

/** Returns true if a type_text_async call is still in progress. */
bool adv360_type_text_is_busy(void);
