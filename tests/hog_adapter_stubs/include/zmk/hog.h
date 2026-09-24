#include <adv360_hog_adapter_common.h>
int zmk_hog_send_keyboard_report(struct zmk_hid_keyboard_report_body *body);
int zmk_hog_send_consumer_report(struct zmk_hid_consumer_report_body *body);
int zmk_hog_delivery_stats_snapshot(struct zmk_hog_delivery_stats *out);
int zmk_hog_send_mouse_report(struct zmk_hid_mouse_report_body *body);
