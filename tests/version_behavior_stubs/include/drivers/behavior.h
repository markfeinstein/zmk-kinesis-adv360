/* SPDX-License-Identifier: MIT */
#pragma once
#include <adv360_version_behavior_common.h>

#ifdef ADV360_VERSION_BEHAVIOR_TEST
__weak bool adv360_type_text_is_busy(void) { return false; }
__weak int adv360_type_text_async(const char *text) {
    ARG_UNUSED(text);
    return 0;
}
#endif
