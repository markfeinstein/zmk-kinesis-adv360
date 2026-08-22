/*
 * Shared character-to-HID-keycode lookup for Advantage 360 Pro report-typing
 * behaviors.
 *
 * adv360_type_text_async() types characters from a dedicated low-priority
 * thread, one character at a time with a small delay between each.  Using a
 * dedicated thread (rather than the system workqueue) means that blocking
 * inside zmk_endpoint_send_report() — which takes a semaphore on the USB HID
 * path — does not stall any other work in the system.
 */

#include <stdint.h>
#include <string.h>
#include <stdbool.h>

/* Include kernel headers before ZMK key macros to avoid the nrf52840.h / 'Q'
 * macro collision described in earlier revisions of this file. */
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>

#include <zmk/events/keycode_state_changed.h>

#include <dt-bindings/zmk/keys.h>
#include <dt-bindings/zmk/modifiers.h>

#include "adv360_keytype_helper.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#include "adv360_log_utils.h"

/* Milliseconds to wait between each character.  Must be long enough for the
 * host to register press+release; 20 ms is conservative but reliable. */
#define ADV360_TYPE_INTER_KEY_MS 20

/*
 * Keycode lookup (US QWERTY assumption — see comment in adv360_keytype_helper.h).
 */
static uint32_t adv360_keycode_for_char(char ch)
{
    if (ch >= 'a' && ch <= 'z') {
        return A + (uint32_t)(ch - 'a');
    }
    if (ch >= 'A' && ch <= 'Z') {
        return LS((A + (uint32_t)(ch - 'A')));
    }
    switch (ch) {
    case ' ':  return SPACE;
    case '\n': return ENTER;
    case '\r': return ENTER;
    case '\t': return TAB;
    case '0':  return N0;
    case '1':  return N1;
    case '2':  return N2;
    case '3':  return N3;
    case '4':  return N4;
    case '5':  return N5;
    case '6':  return N6;
    case '7':  return N7;
    case '8':  return N8;
    case '9':  return N9;
    case '-':  return MINUS;
    case '_':  return UNDER;
    case '=':  return EQUAL;
    case '+':  return PLUS;
    case ';':  return SEMI;
    case ':':  return COLON;
    case ',':  return COMMA;
    case '.':  return DOT;
    case '/':  return FSLH;
    case '\\': return BSLH;
    case '(':  return LPAR;
    case ')':  return RPAR;
    case '[':  return LBKT;
    case ']':  return RBKT;
    case '{':  return LBRC;
    case '}':  return RBRC;
    case '@':  return AT;
    case '#':  return HASH;
    case '%':  return PRCNT;
    case '*':  return ASTRK;
    case '!':  return LS(N1);
    case '$':  return LS(N4);
    case '^':  return LS(N6);
    case '&':  return LS(N7);
    case '~':  return LS(GRAVE);
    case '`':  return GRAVE;
    case '\'': return SQT;
    case '"':  return LS(SQT);
    case '<':  return LS(COMMA);
    case '>':  return LS(DOT);
    case '|':  return LS(BSLH);
    case '?':  return LS(FSLH);
    default:
        LOG_WRN_ONCE("adv360_type_text: unmapped char 0x%02x in report, substituting '?'",
                     (uint8_t)ch);
        return LS(FSLH);
    }
}

/* ---- dedicated typing thread ---- */

/* 3072 bytes: Zephyr minimum (1024) + ZMK keycode event stack depth (~1024)
 * + margin for adv360_keycode_for_char and future additions. */
#define ADV360_TYPE_STACK_SIZE 3072

/* Ensure the stack is large enough to handle the ZMK event structure even if
 * it grows in future ZMK revisions.  zmk_keycode_state_changed is the primary
 * payload type for the events raised by this thread. */
BUILD_ASSERT(ADV360_TYPE_STACK_SIZE > (sizeof(struct zmk_keycode_state_changed) + 2048),
             "ADV360_TYPE_STACK_SIZE may be too small for ZMK event dispatch");

/* Lower than cooperative threads but higher than idle; preemptible so the BLE
 * and system work threads can run between characters. */
#define ADV360_TYPE_THREAD_PRIORITY 10

/* ADV360_TYPE_BUF_MAX is declared in adv360_keytype_helper.h so callers can
 * size their report buffers consistently. */
static char         adv360_type_buf[ADV360_TYPE_BUF_MAX];
static atomic_t     adv360_type_busy;
static struct k_sem adv360_type_sem;

static void adv360_type_thread_fn(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1);
    ARG_UNUSED(p2);
    ARG_UNUSED(p3);

    while (true) {
        /* Block until adv360_type_text_async() signals us. */
        k_sem_take(&adv360_type_sem, K_FOREVER);

        size_t len = strlen(adv360_type_buf);
        for (size_t i = 0; i < len; i++) {
            int64_t now = k_uptime_get();
            uint32_t keycode = adv360_keycode_for_char(adv360_type_buf[i]);

            raise_zmk_keycode_state_changed_from_encoded(keycode, true,  now);
            /* now+1: k_uptime_get() has 1 ms resolution on nRF52840; calling
             * it again for the release might return the same value.  The +1
             * guarantees the release timestamp is strictly later than the
             * press so the ZMK event system always sees a valid press→release. */
            raise_zmk_keycode_state_changed_from_encoded(keycode, false, now + 1);

            k_msleep(ADV360_TYPE_INTER_KEY_MS);
        }

        atomic_clear_bit(&adv360_type_busy, 0);
    }
}

K_THREAD_STACK_DEFINE(adv360_type_stack, ADV360_TYPE_STACK_SIZE);
static struct k_thread adv360_type_thread;

static int adv360_keytype_helper_init(void)
{
    k_sem_init(&adv360_type_sem, 0, 1);
    k_thread_create(&adv360_type_thread,
                    adv360_type_stack,
                    K_THREAD_STACK_SIZEOF(adv360_type_stack),
                    adv360_type_thread_fn,
                    NULL, NULL, NULL,
                    ADV360_TYPE_THREAD_PRIORITY, 0, K_NO_WAIT);
    k_thread_name_set(&adv360_type_thread, "adv360_type");
    return 0;
}

SYS_INIT(adv360_keytype_helper_init, APPLICATION, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);

bool adv360_type_text_is_busy(void)
{
    return (bool)atomic_test_bit(&adv360_type_busy, 0);
}

int adv360_type_text_async(const char *text)
{
    if (text == NULL) {
        LOG_WRN("adv360_type_text_async: NULL text pointer; ignoring");
        return -EINVAL;
    }

    /* atomic_test_and_set_bit atomically checks-and-sets the busy flag in a
     * single operation, closing the window between the separate test and set
     * that existed when using atomic_test_bit + atomic_set_bit.  Safe on
     * single-core Zephyr targets but also correct under SMP. */
    if (atomic_test_and_set_bit(&adv360_type_busy, 0)) {
        LOG_WRN("adv360_type_text_async: still typing; ignoring");
        return -EBUSY;
    }

    size_t len = strlen(text);
    if (len == 0) {
        /* Nothing to type: clear the busy flag without signalling the typing
         * thread.  The thread must NOT be woken for an empty string — it waits
         * on k_sem_take(K_FOREVER) and there is no work for it to do. */
        atomic_clear_bit(&adv360_type_busy, 0);
        return 0;
    }
    if (len >= ADV360_TYPE_BUF_MAX) {
        len = ADV360_TYPE_BUF_MAX - 1;
        LOG_WRN("adv360_type_text_async: truncating to %zu chars", len);
    }

    memcpy(adv360_type_buf, text, len);
    adv360_type_buf[len] = '\0';
    /* k_sem_give() provides a full memory barrier so the memcpy is visible to
     * the typing thread before it wakes.  Do not remove the semaphore barrier. */

    k_sem_give(&adv360_type_sem);
    return 0;
}
