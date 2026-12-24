/*
 * sat179 copy of jesvi's redwood_usb_glue.h, the contract between hakios.usb.c (the device-neutral DesignWare DWC3
 * device-mode + CDC-ACM driver) and the SoC glue: where the controller is, and how its clocks, power and PHY are
 * brought up. The struct keeps its redwood_usb_glue name; the SM8250 implementation is hakios.usb_sm8250.c.
 */
#ifndef _HAKIOS_USB_GLUE_H_
#define _HAKIOS_USB_GLUE_H_

#include <stdbool.h>
#include <stdint.h>

#define USB_GLUE_CLK    0x1u    /* usb_gadget_clk=1: open the controller's clocks where the boot left them shut */
#define USB_GLUE_LDO    0x2u    /* usb_gadget_ldo=1: the PHY's supplies into Android's USB mode */

typedef int (*usb_glue_say_t)(const char *format, ...);

struct redwood_usb_glue {
	const char      *name;
	uint64_t        dwc3_pa;        /* the DWC3's registers (its global ones at +0xc100) */
	uint32_t        dwc3_size;
	/* step 1: read what the boot left and say it; true when the DWC3's registers can be read without a bus hang */
	bool            (*look)(usb_glue_say_t say, uint32_t flags);
	/* step 2: power, clocks, the PHY up in device mode (high speed; the SuperSpeed lanes held idle); 0 or an errno */
	int             (*phy_on)(usb_glue_say_t say, uint32_t flags);
	/* a line of the PHY's state (the D+/D- line state, VBUS as the link sees it), for the log while enumerating */
	void            (*phy_state)(char *out, unsigned size);
	/* the way back to the loader: the PHY into reset and isolated again (the link already stopped) */
	void            (*phy_off)(void);
	/*
	 * x1slte: DWC3 settings a SoC wants after the core's soft reset (0 for none): GUSB2PHYCFG bits set and cleared
	 * (the UTMI width), GFLADJ's mask and value, GUSB3PIPECTL bits set; keep_guctl leaves GUCTL's REFCLKPER alone.
	 */
	uint32_t        gusb2_set, gusb2_clear, gfladj_mask, gfladj_value, gusb3_set;
	bool            keep_guctl;
};

/* SM8250 (K30 Pro / lmi): hakios.usb_sm8250.c (I2). Selected by usb_gadget_soc=sm8250, the default. */
const struct redwood_usb_glue *redwood_usb_glue_sm8250(void);

/* The Exynos 990 counterpart is not built on this port: hakios.usb_stubs.c returns NULL for it. */
const struct redwood_usb_glue *redwood_usb_glue_exynos990(void);

#endif /* _HAKIOS_USB_GLUE_H_ */
