/* SPDX-License-Identifier: MIT */

#include <assert.h>
#include <stdio.h>

#include <adv360/status_led_policy.h>

int main(void) {
    assert(adv360_status_should_render_host_locks(true, false));
    assert(!adv360_status_should_render_host_locks(false, false));
    assert(!adv360_status_should_render_host_locks(true, true));
    puts("status_led_policy_test: pass");
    return 0;
}
