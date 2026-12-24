/*
 * sat179 copy of jesvi's redwood_usb_stubs.c, extended for this tree: the USB console's commands (hakios.usb.c) that
 * reach drivers of the Galaxy S9 this kernel does not have, the S9-only helpers the console calls on the way back,
 * the USB network / mux functions that are not built here (usb_ecm / usb_mux are optional; without them these are
 * no-ops), and the Exynos glue that is not built here. The SM8250 glue (hakios.usb_sm8250.c) is NOT stubbed.
 * Answers go through hakios_tl so the host on the USB stream sees them (printf does not reach loader_log here).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include "hakios.usb_glue.h"

extern void hakios_tl(const char *format, ...) __printflike(1, 2);

#define NOT_HERE(name) hakios_tl("usb> %s: not on this phone\n", name)

/* ---- the S9's console commands ---- */
void redwood_abox_console(__unused const char *a) { NOT_HERE("abox"); }
void redwood_bt_console(__unused const char *a) { NOT_HERE("bt"); }
void redwood_cs47l93_console(__unused const char *a) { NOT_HERE("codec"); }
void redwood_ssp_console(__unused const char *a) { NOT_HERE("shub"); }
void redwood_sta_console_scan(void) { NOT_HERE("wifi scan"); }
void redwood_wifi_report(__unused bool first) { NOT_HERE("wifi"); }
void redwood_net_console_ip(void) { NOT_HERE("wifi ip"); }
void redwood_net_console_ping(__unused const char *a) { NOT_HERE("wifi ping"); }
void redwood_net_console_dns(__unused const char *a) { NOT_HERE("wifi dns"); }
void redwood_net_console_tcp(__unused const char *a) { NOT_HERE("wifi tcp"); }
void redwood_net_console_stat(void) { NOT_HERE("wifi stat"); }
void redwood_net_console_names(__unused const char *a) { NOT_HERE("wifi names"); }
void redwood_input_console_touch(__unused const char *a) { NOT_HERE("touch"); }
void redwood_input_console_button(__unused const char *a) { NOT_HERE("button"); }
void redwood_ufs_summary(__unused const char *when, __unused int how) { }
void redwood_exynos_cpufreq_touch(void) { }
int redwood_panel_brightness(__unused int level) { return ENODEV; }
/* LMI: the USB console shot source is the framebuffer driver's current composition buffer (MiniIOMobileFramebuffer.cpp). */
extern int hakios_lmi_fb_current_frame(uintptr_t *base, uint32_t *width, uint32_t *height, uint32_t *rowbytes, unsigned *index);
int redwood_fb_scanned(uintptr_t *b, uint32_t *w, uint32_t *h, uint32_t *r, unsigned *i) { return hakios_lmi_fb_current_frame(b, w, h, r, i); }
const char *redwood_exynos_camera_shot(__unused uint32_t n, __unused int p) { return "no camera driver on this phone"; }
const char *redwood_exynos_iris_shot(__unused uint32_t n) { return "no iris camera on this phone"; }
/* the USB-C switch: the MUIC's firmware leaves D+/D- on the AP's USB (UEFI's fastboot works with no MUIC driver) */
void redwood_max77705_usb_close(void) { }
void redwood_max77705_usb_console(__unused const char *a) { NOT_HERE("usb muic"); }

/* ---- the S9's swipe helper (hakios.usb.c still compiles the console command; nothing is posted here) ---- */
void redwood_touch_post(__unused uint32_t type, __unused uint32_t finger, __unused uint32_t x, __unused uint32_t y) { }

/* ---- the S9-only stops and the data-volume save the console's "return" names ---- */
void redwood_var_save_on_return(void) { }
void redwood_adreno_stop(void) { }
void redwood_wifi_stop(void) { }
void redwood_adsp_stop(void) { }

/* ---- the USB network and mux functions: not built on this port (do not pass usb_ecm=1 / usb_mux=1) ---- */
void redwood_usbnet_link(__unused bool up) { }
void redwood_usbnet_rx(__unused const uint8_t *frame, __unused size_t length) { }
size_t redwood_usbnet_tx_take(__unused uint8_t *buf, __unused size_t cap) { return 0; }
void redwood_usbmux_link(__unused bool up) { }
bool redwood_usbmux_rx(__unused const uint8_t *buf, __unused size_t len) { return false; }
size_t redwood_usbmux_tx(__unused uint8_t *buf, __unused size_t cap) { return 0; }

/* ---- the Exynos 990 glue is not built here: usb_gadget_soc=exynos990 finds no glue ---- */
const struct redwood_usb_glue *redwood_usb_glue_exynos990(void) { return NULL; }
