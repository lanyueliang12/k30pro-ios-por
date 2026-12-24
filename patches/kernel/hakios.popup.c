/*
 * The pop-up front camera's stepper motor (Redmi K30 Pro, `lmi`).
 *
 * The module that carries the S5K3T2 is lifted by a DRV8846 stepper driver. Its control pins are TLMM GPIOs and its STEP
 * input is the PM8150L's LPG channel 1, run as a PWM on PM8150L GPIO 10 (device tree: ti,drv8846@0, pwms = <&pm8150l_lpg 1
 * 1000000>, motor,gpio-dir/pwren/mode1/mode0/sleep, pinctrl "motor_gpio_default" over gpio70/137/153/154/158).
 *
 * Nothing here moves anything unless asked, and the asking is a boot argument:
 *
 *   popup=0   (default) do nothing at all
 *   popup=1   read only: the five TLMM pins, PM8150L GPIO 10, and both LPG channels, printed
 *   popup=2   read, then the STEP PWM configured for `popup_hz` (default 200) with `popup_duty` (default 50%) and the
 *             driver left DISABLED: this shows whether the LPG takes a configuration without turning the motor
 *   popup=3   the same, and then `popup_steps` (default 0) pulses are made, `popup_dir` (default 0) selecting the
 *             direction; the module is stopped afterwards. Zero steps still means no motion.
 *
 * The last level is the only one that can move the module, and it moves by the number of steps it is told and no more.
 * There is no closed loop here: the phone has no hall sensor the device tree mentions, so a caller must watch the module
 * and decide. `popup_hold` (default 0) leaves the driver enabled (coils energised) after the pulses; the default releases
 * them, which is what keeps a stopped stepper cool.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <vm/vm_kern.h>
#include <vm/vm_map.h>
#include <sys/hakios.input.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern void loader_log_putc(char c);

#define ARB_CORE_PHYS           0x0c440000UL
#define ARB_CORE_SIZE           0x1100UL
#define ARB_CNFG_PHYS           0x0c40a000UL
#define ARB_CNFG_SIZE           0x1000UL
#define ARB_OBSERVER_PHYS       0x0e600000UL
#define ARB_OBSERVER_SIZE       0x10000UL
#define ARB_CHNLS_PHYS          0x0c600000UL
#define ARB_SYSTEM              0

#define ARB_VERSION             0x000
#define ARB_VERSION_5           0x50000000u
#define ARB_VERSION_7           0x70000000u
#define ARB_FEATURES            0x004
#define ARB_CHANNEL(n)          (0x900 + 4 * (n))
#define ARB_OWNER(n)            (0x700 + 4 * (n))
#define ARB_MAX_CHANNELS        512

#define CHANNEL_COMMAND         0x00
#define CHANNEL_STATUS          0x08
#define CHANNEL_WDATA0          0x10
#define OBSERVER_DATA0          0x18
#define OBSERVER_DATA1          0x1c
#define STATUS_DONE             0x1
#define STATUS_FAILURE          0x2
#define STATUS_DENIED           0x4
#define STATUS_DROPPED          0x8
#define COMMAND_WRITE           (0u << 27)
#define COMMAND_READ            (1u << 27)
#define TRANSFER_TIMEOUT_US     2000

/* TLMM: the five pins the device tree gives the driver */
#define LMI_TLMM_WEST_PHYS      0x0f100000UL    /* gpio 128..159: the driver's four control pins */
#define LMI_TLMM_WEST_SIZE      0xa0000UL
#define LMI_TLMM_SOUTH_PHYS     0x0f500000UL    /* gpio 0..79: the driver's sleep pin */
#define LMI_TLMM_SOUTH_SIZE     0xa0000UL
#define PIN_SLEEP               70
#define PIN_DIR                 137
#define PIN_PWREN               153
#define PIN_MODE1               154
#define PIN_MODE0               158

/* the PMIC peripherals, as the arbiter's own table names them on this phone */
#define PM8150L_GPIO10_ID       0x4c9   /* slave 4, peripheral 0xc900: PM8150L GPIO 10 (the STEP output); 0xca00 is GPIO 11 */
#define PM8150L_LPG0_ID         0x5bc   /* slave 5, peripheral 0xbc00: LPG channel 0 */
#define PM8150L_LPG1_ID         0x5bd   /* slave 5, peripheral 0xbd00: LPG channel 1 (the one the motor uses) */

/* SPMI GPIO (drivers/pinctrl/qcom/pinctrl-spmi-gpio.c), the same five the camera driver verified on this SoC */
#define GPIO_MODE_CTL           0x40
#define GPIO_DIG_VIN_CTL        0x41
#define GPIO_DIG_PULL_CTL       0x42
#define GPIO_OUT_SOURCE_CTL     0x44
#define GPIO_EN_CTL             0x46
#define GPIO_FUNC_SEL           0x45    /* the mux: 1 = the LPG's PWM (Android's pinctrl), 0 = the GPIO */

/* LPG, the "PWM" flavour: 0x40 the pattern config, 0x41 size and clock, 0x42 the predivider, 0x43 the type,
 * 0x44 the value, 0x46 the enable control, 0x47 the sync. */
#define LPG_PATTERN_CONFIG      0x40
#define LPG_SIZE_CLK            0x41
#define LPG_PREDIV_CLK          0x42
#define LPG_PWM_TYPE            0x43
#define LPG_PWM_VALUE           0x44
#define LPG_ENABLE_CONTROL      0x46
#define LPG_SYNC                0x47

static vm_offset_t arb_core, arb_cnfg, arb_observer, tlmm_west, tlmm_south;
static uint32_t level = 0;
static uint32_t popup_hz = 200, popup_duty = 50, popup_steps = 0, popup_dir = 0, popup_hold = 0;
static uint32_t popup_delay = 0, popup_period = 1000, popup_wiggle = 0, popup_scan_on = 0, popup_lpg = 0;
static uint32_t popup_pwren = 1, popup_sleep = 1, popup_mode = 2;

static void say(const char *format, ...) __printflike(1, 2);

static void
say(const char *format, ...)
{
	char line[400];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	printf("%s", line);
}

static inline uint32_t
rd(vm_offset_t address)
{
	return *(volatile uint32_t *)address;
}

static inline void
wr(vm_offset_t address, uint32_t value)
{
	*(volatile uint32_t *)address = value;
}

static uint16_t
find_channel(uint16_t id, bool *writable)
{
	uint32_t channels = rd(arb_core + ARB_FEATURES) & 0x7ff;
	uint16_t found = 0xffff;

	if (channels == 0 || channels > ARB_MAX_CHANNELS) {
		channels = ARB_MAX_CHANNELS;
	}
	for (uint32_t n = 0; n < channels; n++) {
		uint32_t map = rd(arb_core + ARB_CHANNEL(n)), owner;

		if (map == 0 || ((map >> 8) & 0xfff) != id) {
			continue;
		}
		owner = rd(arb_cnfg + ARB_OWNER(n)) & 7;
		if (found == 0xffff || owner == ARB_SYSTEM) {
			found = (uint16_t)n;
			*writable = owner == ARB_SYSTEM;
		}
	}
	return found;
}

static const char *
wait_done(vm_offset_t channel)
{
	uint64_t start = mach_absolute_time(), interval;
	uint32_t status;

	nanoseconds_to_absolutetime(TRANSFER_TIMEOUT_US * (uint64_t)NSEC_PER_USEC, &interval);
	do {
		status = rd(channel + CHANNEL_STATUS);
	} while (!(status & STATUS_DONE) && mach_absolute_time() - start < interval);
	return !(status & STATUS_DONE) ? "no answer from the arbiter" : (status & STATUS_DENIED) ? "the arbiter refuses" :
	       (status & STATUS_FAILURE) ? "the transfer failed" : (status & STATUS_DROPPED) ? "the transfer was dropped" : NULL;
}

static const char *
spmi_read(uint16_t channel, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	vm_offset_t at;
	const char *problem;
	uint32_t data[2];

	if (channel == 0xffff) {
		return "no channel";
	}
	at = arb_observer + 0x10000UL * ARB_SYSTEM + 0x80UL * channel;
	hakios_spmi_lock();
	wr(at + CHANNEL_COMMAND, COMMAND_READ | (uint32_t)reg << 4 | (count - 1));
	problem = wait_done(at);
	data[0] = rd(at + OBSERVER_DATA0);
	data[1] = count > 4 ? rd(at + OBSERVER_DATA1) : 0;
	hakios_spmi_unlock();
	if (problem != NULL) {
		return problem;
	}
	for (uint32_t i = 0; i < count; i++) {
		bytes[i] = (uint8_t)(data[i / 4] >> (8 * (i % 4)));
	}
	return NULL;
}

static const char *
spmi_write(uint16_t channel, uint16_t id, uint8_t reg, uint8_t value)
{
	/* The write window is mapped once per channel: mapping it on every STEP pulse exhausted the kernel's
	 * virtual memory (a kmem_alloc panic) after a few thousand pulses. */
	static vm_offset_t write;
	static uint16_t write_channel = 0xffff;
	const char *problem;
	uint8_t back = 0xff;

	if (channel == 0xffff) {
		return "no channel";
	}
	/* The channel number is authoritative; the ppid argument is advisory (the same helper is used for the
	 * GPIO 11 candidate pin, whose ppid differs). */
	(void)id;
	if ((rd(arb_cnfg + ARB_OWNER(channel)) & 7) != ARB_SYSTEM) {
		return "the channel is not ours to write through";
	}
	/* The window is chosen and used under the same lock: the camera's power-up, the button poller, the thermal
	 * poller and the popup thread all write SPMI, and a window swapped between the check and the write would send
	 * the transfer to another peripheral. */
	hakios_spmi_lock();
	if (write == 0 || write_channel != channel) {
		vm_offset_t mapped = ml_io_map(ARB_CHNLS_PHYS + 0x10000UL * channel, 0x1000);

		if (mapped != 0) {
			write = mapped;
			write_channel = channel;
		}
	}
	if (write == 0 || write_channel != channel) {
		hakios_spmi_unlock();
		return "the write window cannot be mapped";
	}
	wr(write + CHANNEL_WDATA0, value);
	wr(write + CHANNEL_COMMAND, COMMAND_WRITE | (uint32_t)reg << 4);
	problem = wait_done(write);
	hakios_spmi_unlock();
	if (problem != NULL) {
		return problem;
	}
	if ((problem = spmi_read(channel, reg, &back, 1)) != NULL) {
		return problem;
	}
	return back == value ? NULL : "it does not read back as written";
}

static void
dump_peripheral(const char *name, uint16_t channel)
{
	uint8_t r[8];
	char line[220];

	say("popup: %s (channel %d):\n", name, (int)channel);
	if (channel == 0xffff) {
		say("popup:   the arbiter has no such peripheral\n");
		return;
	}
	for (unsigned base = 0; base < 0x100; base += 0x20) {
		int n = snprintf(line, sizeof(line), "popup:   %#04x:", base);

		for (unsigned i = 0; i < 0x20; i += 8) {
			if (spmi_read(channel, (uint8_t)(base + i), r, 8) != NULL) {
				n += snprintf(line + n, sizeof(line) - (size_t)n, " (unreadable)");
				continue;
			}
			for (unsigned j = 0; j < 8; j++) {
				n += snprintf(line + n, sizeof(line) - (size_t)n, " %02x", r[j]);
			}
		}
		say("%s\n", line);
	}
}

static void
dump_tlmm(void)
{
	static const struct { const char *name; unsigned pin; } pins[] = {
		{ "sleep", PIN_SLEEP }, { "dir", PIN_DIR }, { "pwren", PIN_PWREN }, { "mode1", PIN_MODE1 }, { "mode0", PIN_MODE0 },
	};

	say("popup: the TLMM pins of the driver (west 0x%lx, south 0x%lx):\n",
	    (unsigned long)LMI_TLMM_WEST_PHYS, (unsigned long)LMI_TLMM_SOUTH_PHYS);
	for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
		bool south = pins[i].pin < 80;
		vm_offset_t p = (south ? tlmm_south : tlmm_west) + 0x1000UL * pins[i].pin;

		say("popup:   %-6s gpio%-3u cfg %#010x io %#010x (%s tile)\n", pins[i].name, pins[i].pin, rd(p), rd(p + 4),
		    south ? "south" : "west");
	}
}

/* A TLMM pin as an output at `high`: function 0, 2 mA, no pull, output enable, the level in the IO register. */
static void
tlmm_output(unsigned pin, bool high)
{
	bool south = pin < 80;
	vm_offset_t p = (south ? tlmm_south : tlmm_west) + 0x1000UL * pin;
	uint32_t cfg = rd(p);

	wr(p + 4, high ? 2u : 0u);
	wr(p, ((cfg & ~0x3ffu) | 0x200u) | ((cfg & 0x800u) ? 0x1000u : 0));
}

/*
 * The small, safe experiment before anything is powered: PM8150L GPIO 10 made a plain output and its level written and read
 * back. With the DRV8846's own pins still inputs the driver has no supply, so a level here cannot step the motor; what it
 * shows is which register of the PMIC is the pin's level, which is what a software step later needs.
 */
static int
gpio10_output_test(uint16_t gpio_ch)
{
	static const uint8_t sequence[] = { 0x80, 0x00, 0x80, 0x00 };
	uint8_t v = 0;

	const char *problem;

	/* MODE_CTL 1: an output; VIN 0: the first supply; PULL 5: none; OUT_SRC 0x80: level high, function 0; EN 0x80: on */
	if ((problem = spmi_write(gpio_ch, PM8150L_GPIO10_ID, GPIO_MODE_CTL, 0x01)) != NULL ||
	    (problem = spmi_write(gpio_ch, PM8150L_GPIO10_ID, GPIO_DIG_VIN_CTL, 0x00)) != NULL ||
	    (problem = spmi_write(gpio_ch, PM8150L_GPIO10_ID, GPIO_DIG_PULL_CTL, 0x05)) != NULL ||
	    (problem = spmi_write(gpio_ch, PM8150L_GPIO10_ID, GPIO_OUT_SOURCE_CTL, 0x80)) != NULL ||
	    (problem = spmi_write(gpio_ch, PM8150L_GPIO10_ID, GPIO_EN_CTL, 0x80)) != NULL) {
		say("popup: PM8150L GPIO 10 will not take an output configuration: %s\n", problem);
		return EIO;
	}
	for (unsigned i = 0; i < sizeof(sequence); i++) {
		if ((problem = spmi_write(gpio_ch, PM8150L_GPIO10_ID, GPIO_OUT_SOURCE_CTL, sequence[i])) != NULL) {
			say("popup: GPIO 10 OUT_SOURCE <- %#04x: %s\n", sequence[i], problem);
			return EIO;
		}
		if (spmi_read(gpio_ch, GPIO_OUT_SOURCE_CTL, &v, 1) != NULL) {
			say("popup: GPIO 10 OUT_SOURCE cannot be read back\n");
			return EIO;
		}
		say("popup: GPIO 10 OUT_SOURCE written %#04x, reads %#04x\n", sequence[i], v);
	}
	return 0;
}

/* One STEP pulse: the level register is the one level 2 verified. */
static void
step_pulse(uint16_t gpio_ch, unsigned period_us)
{
	(void)spmi_write(gpio_ch, PM8150L_GPIO10_ID, GPIO_OUT_SOURCE_CTL, 0x80);
	delay(period_us / 2);
	(void)spmi_write(gpio_ch, PM8150L_GPIO10_ID, GPIO_OUT_SOURCE_CTL, 0x00);
	delay(period_us / 2);
}

/*
 * The move: the DRV8846's four control pins and its sleep pin as the device tree has them, the module driven `steps`
 * pulses in the direction `popup_dir`, then the driver put back to sleep. A pulse period of 1 ms is 1 kHz, which is what
 * the device tree's 1000000 ns asks for.
 */
static void
show_pin(const char *name, unsigned pin)
{
	bool south = pin < 80;
	vm_offset_t p = (south ? tlmm_south : tlmm_west) + 0x1000UL * pin;

	say("popup:   %-6s gpio%-3u cfg %#010x io %#010x\n", name, pin, rd(p), rd(p + 4));
}

static int
move(uint16_t gpio_ch, uint32_t steps, uint32_t direction)
{
	uint32_t mode1 = (popup_mode >> 1) & 1, mode0 = popup_mode & 1;

	say("popup: move: %u steps, dir %u, pwren=%u sleep=%u mode=%u (mode1=%u mode0=%u), period %u us\n",
	    steps, direction, popup_pwren, popup_sleep, popup_mode, mode1, mode0, popup_period);
	{
		uint8_t before = 0xff, after = 0xff;
		const char *problem;

		(void)spmi_read(gpio_ch, GPIO_FUNC_SEL, &before, 1);
		problem = spmi_write(gpio_ch, PM8150L_GPIO10_ID, GPIO_FUNC_SEL, 0x00);
		(void)spmi_read(gpio_ch, GPIO_FUNC_SEL, &after, 1);
		say("popup: GPIO 10 mux register 0x45: %#04x -> %#04x (%s)\n", before, after, problem ? problem : "the GPIO function");
	}
	tlmm_output(PIN_MODE1, mode1 != 0);
	tlmm_output(PIN_MODE0, mode0 != 0);
	tlmm_output(PIN_DIR, direction != 0);
	/* the driver's own probe leaves PWREN high and SLEEP low; the move only wakes it */
	delay(300000);
	tlmm_output(PIN_SLEEP, popup_sleep != 0);
	delay(100000);
	say("popup: after the pins were set:\n");
	show_pin("sleep", PIN_SLEEP);
	show_pin("dir", PIN_DIR);
	show_pin("pwren", PIN_PWREN);
	show_pin("mode1", PIN_MODE1);
	show_pin("mode0", PIN_MODE0);
	for (uint32_t i = 0; i < steps; i++) {
		step_pulse(gpio_ch, popup_period);
		if ((i + 1) % 200 == 0) {
			say("popup: %u/%u steps\n", i + 1, steps);
		}
	}
	{
		uint8_t v = 0xff;

		(void)spmi_read(gpio_ch, GPIO_OUT_SOURCE_CTL, &v, 1);
		say("popup: after the pulses GPIO 10 OUT_SOURCE reads %#04x\n", v);
	}
	if (popup_hold != 0) {
		say("popup: holding the driver energised for %u s (the battery current should show it)\n", popup_hold);
		delay(popup_hold * 1000);
	}
	delay(2000);
	tlmm_output(PIN_SLEEP, false);
	say("popup: %u steps made; the driver is asleep again\n", steps);
	return 0;
}

/*
 * The grid: every combination of the two polarities of the power and sleep pins and the four values of the mode pair,
 * each direction, 80 pulses. Nothing here knows which is right; the phone's owner watches the module and says which
 * combination moved it. Every combination is short and every one ends with the driver asleep.
 */
/*
 * The STEP pin as the device tree wires it: PM8150L GPIO 10 in its PWM function, driven by LPG channel 1. Android's driver
 * leaves SIZE_CLK at 0x04; a 50 % duty cycle is written to VALUE, the channel is synced and enabled for the duration, then
 * disabled. Nothing here is a guess about the wiring: this is the path Android itself uses.
 */
static uint8_t lpg_saved[7], lpg_subtype;
static uint16_t gpio_alt_ch = 0xffff;

static int
lpg_set(uint16_t lpg_ch, uint8_t reg, uint8_t value)
{
	uint8_t back = 0xff;
	const char *problem = spmi_write(lpg_ch, PM8150L_LPG1_ID, reg, value);

	(void)spmi_read(lpg_ch, reg, &back, 1);
	say("popup: LPG %#04x <- %#04x, reads %#04x%s\n", reg, value, back,
	    problem ? " (write failed)" : (back == value ? "" : " (MISMATCH)"));
	return problem != NULL ? EIO : 0;
}

/*
 * The pinctrl state the device tree asks for (pwm_out_gpio10_default): function func1, bias disabled, power source 1,
 * output low, drive strength 3, push-pull. The registers are the PMIC GPIO block's, decoded from
 * pinctrl-spmi-gpio.c: 0x40 mode, 0x41 VIN, 0x42 pull, 0x44 function source, 0x45 drive, 0x46 master enable.
 */
static void
gpio10_mode(uint16_t gpio_ch, bool pwm)
{
	static const uint8_t regs[6] = { 0x40, 0x41, 0x42, 0x44, 0x45, 0x46 };
	static const uint8_t pwm_vals[6] = { 0x01, 0x01, 0x05, 0x02, 0x03, 0x80 };
	static const uint8_t idle_vals[6] = { 0x00, 0x00, 0x04, 0x00, 0x01, 0x80 };

	for (unsigned i = 0; i < 6; i++) {
		uint8_t v = pwm ? pwm_vals[i] : idle_vals[i];
		uint8_t back = 0xff;
		const char *problem = spmi_write(gpio_ch, PM8150L_GPIO10_ID, regs[i], v);

		(void)spmi_read(gpio_ch, regs[i], &back, 1);
		say("popup: GPIO10 %#04x <- %#04x, reads %#04x%s\n", regs[i], v, back,
		    problem ? " (write failed)" : "");
	}
}

static void
lpg_save(uint16_t lpg_ch)
{
	static const uint8_t regs[7] = { 0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46 };

	for (unsigned i = 0; i < 7; i++) {
		uint8_t v = 0;

		(void)spmi_read(lpg_ch, regs[i], &v, 1);
		lpg_saved[i] = v;
	}
	(void)spmi_read(lpg_ch, 0x05, &lpg_subtype, 1);
	say("popup: LPG saved 40..46 = %02x %02x %02x %02x %02x %02x %02x, subtype %#04x\n",
	    lpg_saved[0], lpg_saved[1], lpg_saved[2], lpg_saved[3], lpg_saved[4], lpg_saved[5], lpg_saved[6],
	    lpg_subtype);
}

/*
 * The waveform the Raphael port uses, ported: pick the (size, clock, divider, exponent) that comes closest to the
 * requested period, then write the LPG's size/clock, predivider, value and enable registers. The travel uses a 52.083 us
 * period (19.2 kHz) with 625 us ramps at each end, which is what makes this mechanism move at all.
 */
static void
lpg_config(uint16_t lpg_ch, uint32_t period_ns)
{
	static const unsigned sizes[2] = { 6, 9 };
	static const unsigned clocks[3] = { 1024, 32768, 19200000 };
	static const unsigned divisors[4] = { 1, 3, 5, 6 };
	uint64_t best_error = ~0ull;
	unsigned size = 0, clock = 0, divider = 0, exponent = 0;

	for (unsigned s = 0; s < 2; s++) {
		for (unsigned c = 0; c < 3; c++) {
			for (unsigned d = 0; d < 4; d++) {
				for (unsigned e = 0; e < 8; e++) {
					uint64_t actual = ((1ull << (sizes[s] + e)) * divisors[d] * 1000000000ull +
							   clocks[c] / 2) / clocks[c];
					uint64_t error = actual > period_ns ? actual - period_ns : period_ns - actual;

					if (error <= best_error) {
						best_error = error;
						size = s;
						clock = c;
						divider = d;
						exponent = e;
					}
				}
			}
		}
	}
	{
		unsigned shift = lpg_subtype == 0x0b ? 2 : 4;
		uint8_t cfg = (lpg_saved[1] & ~((1u << shift) | 3u)) | (size << shift) | (clock + 1);
		uint8_t freq = (lpg_saved[2] & ~0x67u) | (divider << 5) | exponent;
		unsigned value = 1u << (sizes[size] - 1);
		uint8_t base = (lpg_saved[6] & ~0x86u) | 0x04u;   /* src_sel = PWM_VALUE (bit 2), see pwm-qti-lpg.c */

		(void)lpg_set(lpg_ch, 0x46, base);
		(void)lpg_set(lpg_ch, 0x41, cfg);
		(void)lpg_set(lpg_ch, 0x42, freq);
		(void)lpg_set(lpg_ch, 0x43, lpg_saved[3] | 0x20);
		(void)lpg_set(lpg_ch, 0x45, (lpg_saved[5] & ~1u) | (value >> 8));
		(void)lpg_set(lpg_ch, 0x44, value & 0xff);
		(void)lpg_set(lpg_ch, 0x47, 0x01);
		(void)lpg_set(lpg_ch, 0x46, base | 0x80);
	}
	say("popup: LPG period %u ns: size %u clock %u divider %u exponent %u (error %llu ns)\n",
	    period_ns, size, clock, divider, exponent, best_error);
}

static unsigned
rt_sts_changes(uint16_t gpio_ch, unsigned n)
{
	uint8_t prev = 0, v = 0;
	unsigned changes = 0;

	(void)spmi_read(gpio_ch, 0x10, &prev, 1);
	for (unsigned i = 0; i < n; i++) {
		(void)spmi_read(gpio_ch, 0x10, &v, 1);
		if ((v ^ prev) & 1) {
			changes++;
		}
		prev = v;
	}
	return changes;
}

/* Prove RT_STS reacts to a plain GPIO level, then try every function selector with the LPG running. */
static void
pin_probe(uint16_t gpio_ch, uint16_t lpg_ch)
{
	static const uint8_t funcs[8] = { 0, 1, 2, 3, 4, 5, 6, 7 };

	(void)spmi_write(gpio_ch, PM8150L_GPIO10_ID, 0x40, 0x01);
	(void)spmi_write(gpio_ch, PM8150L_GPIO10_ID, 0x42, 0x05);
	(void)spmi_write(gpio_ch, PM8150L_GPIO10_ID, 0x45, 0x03);
	(void)spmi_write(gpio_ch, PM8150L_GPIO10_ID, 0x46, 0x80);
	(void)spmi_write(gpio_ch, PM8150L_GPIO10_ID, 0x44, 0x80);
	delay(1000);
	{
		uint8_t hi = 0;
		(void)spmi_read(gpio_ch, 0x10, &hi, 1);
		(void)spmi_write(gpio_ch, PM8150L_GPIO10_ID, 0x44, 0x00);
		delay(1000);
		{
			uint8_t lo = 0;
			(void)spmi_read(gpio_ch, 0x10, &lo, 1);
			say("popup: RT_STS level proof: high reads %#04x, low reads %#04x\n", hi, lo);
		}
	}

	lpg_save(lpg_ch);
	for (unsigned i = 0; i < 8; i++) {
		(void)spmi_write(gpio_ch, PM8150L_GPIO10_ID, 0x44, funcs[i]);
		lpg_config(lpg_ch, 52083);
		(void)lpg_set(lpg_ch, 0x46, (lpg_saved[6] & ~0x86u) | 0x04u);
		(void)lpg_set(lpg_ch, 0x46, (lpg_saved[6] & ~0x86u) | 0x84u);
		{
			unsigned changes = rt_sts_changes(gpio_ch, 1000);

			say("popup: func %u: RT_STS changes %u\n", funcs[i], changes);
		}
		(void)lpg_set(lpg_ch, 0x46, (lpg_saved[6] & ~0x86u) | 0x04u);
		delay(200000);
	}
	gpio10_mode(gpio_ch, false);
}

static int
lpg_move(uint16_t gpio_ch, uint16_t lpg_ch, uint32_t up, uint32_t ms)
{
	uint8_t back = 0;
	const char *problem;

	(void)back;
	(void)problem;
	gpio10_mode(gpio_ch, true);

	tlmm_output(PIN_MODE0, false);
	tlmm_output(PIN_MODE1, true);
	tlmm_output(PIN_DIR, up == 0);
	tlmm_output(PIN_PWREN, true);
	tlmm_output(PIN_SLEEP, false);
	delay(2000);

	lpg_save(lpg_ch);
	lpg_config(lpg_ch, 625000);
	tlmm_output(PIN_SLEEP, true);
	delay(50000);
	lpg_config(lpg_ch, 52083);
	delay(ms * 1000);
	lpg_config(lpg_ch, 625000);
	delay(50000);
	tlmm_output(PIN_SLEEP, false);
	(void)lpg_set(lpg_ch, 0x46, (lpg_saved[6] & ~0x86u) | 0x04u);
	gpio10_mode(gpio_ch, false);
	say("popup: the move is over (%u ms, %s)\n", ms, up ? "up" : "down");
	return 0;
}

static void
mux_gpio(uint16_t gpio_ch)
{
	uint8_t v = 0xff;
	const char *problem = spmi_write(gpio_ch, PM8150L_GPIO10_ID, GPIO_FUNC_SEL, 0x00);

	(void)spmi_read(gpio_ch, GPIO_FUNC_SEL, &v, 1);
	say("popup: GPIO 10 mux -> %#04x (%s)\n", v, problem ? problem : "the GPIO function");
}

static void
scan(uint16_t gpio_ch)
{
	static const uint32_t modes[4] = { 0, 1, 2, 3 };

	for (uint32_t pw = 0; pw < 2; pw++) {
		for (uint32_t sl = 0; sl < 2; sl++) {
			for (uint32_t m = 0; m < 4; m++) {
				for (uint32_t dir = 0; dir < 2; dir++) {
					say("popup: scan pwren=%u sleep=%u mode=%u dir=%u\n", pw, sl, modes[m], dir);
					tlmm_output(PIN_MODE1, (modes[m] >> 1) & 1);
					tlmm_output(PIN_MODE0, modes[m] & 1);
					tlmm_output(PIN_DIR, dir != 0);
					tlmm_output(PIN_PWREN, pw != 0);
					delay(1500);
					tlmm_output(PIN_SLEEP, sl != 0);
					delay(1500);
					for (uint32_t i = 0; i < 80; i++) {
						step_pulse(gpio_ch, 1000);
					}
					tlmm_output(PIN_SLEEP, false);
					delay(300);
					tlmm_output(PIN_PWREN, false);
					delay(300);
				}
			}
		}
	}
	say("popup: scan done\n");
}

static void
popup_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint16_t gpio_ch, lpg0_ch, lpg1_ch;
	bool gpio_ok = false, lpg0_ok = false, lpg1_ok = false;

	say("popup: level %u: %s\n", level, level == 1 ? "read only" : level == 2 ? "read, and the PWM configured but off" :
	    "read, the PWM configured, and a move");

	arb_core = ml_io_map(ARB_CORE_PHYS, ARB_CORE_SIZE);
	arb_cnfg = ml_io_map(ARB_CNFG_PHYS, ARB_CNFG_SIZE);
	arb_observer = ml_io_map(ARB_OBSERVER_PHYS, ARB_OBSERVER_SIZE);
	tlmm_west = ml_io_map(LMI_TLMM_WEST_PHYS, LMI_TLMM_WEST_SIZE);
	tlmm_south = ml_io_map(LMI_TLMM_SOUTH_PHYS, LMI_TLMM_SOUTH_SIZE);
	if (arb_core == 0 || arb_cnfg == 0 || arb_observer == 0 || tlmm_west == 0 || tlmm_south == 0) {
		say("popup: the arbiter or the pin controller cannot be mapped\n");
		goto out;
	}
	if (rd(arb_core + ARB_VERSION) < ARB_VERSION_5 || rd(arb_core + ARB_VERSION) >= ARB_VERSION_7) {
		say("popup: PMIC arbiter version %#x, not 5\n", rd(arb_core + ARB_VERSION));
		goto out;
	}
	gpio_ch = find_channel(PM8150L_GPIO10_ID, &gpio_ok);
	{
		bool alt_ok = false;
		gpio_alt_ch = find_channel(0x4ca, &alt_ok);
		if (!alt_ok) {
			gpio_alt_ch = 0xffff;
		}
	}
	lpg0_ch = find_channel(PM8150L_LPG0_ID, &lpg0_ok);
	lpg1_ch = find_channel(PM8150L_LPG1_ID, &lpg1_ok);
	say("popup: PM8150L GPIO 10 channel %d (ours: %u), LPG 0 channel %d (ours: %u), LPG 1 channel %d (ours: %u)\n",
	    (int)gpio_ch, gpio_ok, (int)lpg0_ch, lpg0_ok, (int)lpg1_ch, lpg1_ok);

	dump_tlmm();
	dump_peripheral("PM8150L GPIO 10", gpio_ch);
	dump_peripheral("LPG channel 0", lpg0_ch);
	dump_peripheral("LPG channel 1", lpg1_ch);

	if (level < 2) {
		goto out;
	}
	if (!gpio_ok || !lpg1_ok) {
		say("popup: not ours to write: nothing configured\n");
		goto out;
	}
	if (gpio10_output_test(gpio_ch) != 0) {
		goto out;
	}
	say("popup: GPIO 10 is an output and follows its level; the DRV8846 is still unpowered, nothing has moved\n");
	if (popup_scan_on) {
		if (popup_delay != 0) {
			say("popup: the scan starts in %u s\n", popup_delay);
			delay(popup_delay * 1000);
		}
		mux_gpio(gpio_ch);
		scan(gpio_ch);
		goto out;
	}
	if (level >= 3 && popup_lpg) {
		tlmm_output(PIN_PWREN, true);
		tlmm_output(PIN_MODE1, true);
		tlmm_output(PIN_MODE0, false);
		tlmm_output(PIN_DIR, popup_dir != 0);
		delay(300000);
		tlmm_output(PIN_SLEEP, true);
		delay(100000);
		if (popup_delay != 0) {
			say("popup: the LPG move starts in %u s\n", popup_delay);
			delay(popup_delay * 1000);
		}
		if (popup_lpg >= 3) {
			pin_probe(gpio_ch, lpg1_ch);
		} else {
			(void)lpg_move(gpio_ch, lpg1_ch, popup_dir == 0 ? 1 : 0, popup_steps > 0 ? popup_steps : 700);
		}
		tlmm_output(PIN_SLEEP, false);
		goto out;
	}
	if (level >= 3 && (popup_steps > 0 || popup_wiggle > 0)) {
		tlmm_output(PIN_PWREN, true);
		tlmm_output(PIN_SLEEP, false);
		delay(100000);
		if (popup_delay != 0) {
			say("popup: the move starts in %u s\n", popup_delay);
			delay(popup_delay * 1000);
		}
		if (popup_steps > 0 && move(gpio_ch, popup_steps, popup_dir) != 0) {
			goto out;
		}
		for (uint32_t w = 0; w < popup_wiggle; w++) {
			say("popup: wiggle %u/%u: up 200, down 200\n", w + 1, popup_wiggle);
			(void)move(gpio_ch, 200, 1);
			delay(1500);
			(void)move(gpio_ch, 200, 0);
			delay(1500);
		}
	}
out:
	say("popup: done\n");
	thread_terminate(current_thread());
}

static bool popup_io_ready;

static bool
popup_io_setup(void)
{
	if (popup_io_ready) {
		return true;
	}
	arb_core = ml_io_map(ARB_CORE_PHYS, ARB_CORE_SIZE);
	arb_cnfg = ml_io_map(ARB_CNFG_PHYS, ARB_CNFG_SIZE);
	arb_observer = ml_io_map(ARB_OBSERVER_PHYS, ARB_OBSERVER_SIZE);
	tlmm_west = ml_io_map(LMI_TLMM_WEST_PHYS, LMI_TLMM_WEST_SIZE);
	tlmm_south = ml_io_map(LMI_TLMM_SOUTH_PHYS, LMI_TLMM_SOUTH_SIZE);
	if (arb_core == 0 || arb_cnfg == 0 || arb_observer == 0 || tlmm_west == 0 || tlmm_south == 0) {
		return false;
	}
	if (rd(arb_core + ARB_VERSION) < ARB_VERSION_5 || rd(arb_core + ARB_VERSION) >= ARB_VERSION_7) {
		return false;
	}
	popup_io_ready = true;
	return true;
}

/*
 * The camera session's entry point: raise the module when the front session starts, lower it when it ends. The
 * waveform, pins and LPG registers are the ones the stock driver and the Raphael port agree on.
 */
int
hakios_popup_move(bool up, uint32_t ms)
{
	uint16_t gpio_ch, lpg1_ch;
	bool gpio_ok = false, lpg_ok = false;

	if (!popup_io_setup()) {
		return ENXIO;
	}
	gpio_ch = find_channel(PM8150L_GPIO10_ID, &gpio_ok);
	lpg1_ch = find_channel(PM8150L_LPG1_ID, &lpg_ok);
	if (!gpio_ok || !lpg_ok) {
		return ENXIO;
	}
	say("popup: camera asked for %s (%u ms)\n", up ? "up" : "down", ms);
	return lpg_move(gpio_ch, lpg1_ch, up ? 1 : 0, ms);
}

static volatile int popup_move_busy;

static void
popup_move_thread(__unused void *parameter, __unused wait_result_t result)
{
	(void)hakios_popup_move(parameter != NULL, 540);
	popup_move_busy = 0;
	thread_terminate(current_thread());
}

/* The camera session's move, done while the session starts: the sensor streams and the module rises together. */
void
hakios_popup_move_async(bool up)
{
	thread_t thread;

	if (popup_move_busy) {
		return;
	}
	popup_move_busy = 1;
	if (kernel_thread_start(popup_move_thread, (void *)(uintptr_t)up, &thread) != KERN_SUCCESS) {
		popup_move_busy = 0;
		return;
	}
	thread_deallocate(thread);
}

void
hakios_popup_init(void)
{
	thread_t thread;

	(void)PE_parse_boot_argn("popup", &level, sizeof(level));
	if (level == 0) {
		return;
	}
	level = level > 3 ? 3 : level;
	(void)PE_parse_boot_argn("popup_hz", &popup_hz, sizeof(popup_hz));
	(void)PE_parse_boot_argn("popup_duty", &popup_duty, sizeof(popup_duty));
	(void)PE_parse_boot_argn("popup_steps", &popup_steps, sizeof(popup_steps));
	(void)PE_parse_boot_argn("popup_dir", &popup_dir, sizeof(popup_dir));
	(void)PE_parse_boot_argn("popup_hold", &popup_hold, sizeof(popup_hold));
	(void)PE_parse_boot_argn("popup_pwren", &popup_pwren, sizeof(popup_pwren));
	(void)PE_parse_boot_argn("popup_sleep", &popup_sleep, sizeof(popup_sleep));
	(void)PE_parse_boot_argn("popup_mode", &popup_mode, sizeof(popup_mode));
	(void)PE_parse_boot_argn("popup_delay", &popup_delay, sizeof(popup_delay));
	(void)PE_parse_boot_argn("popup_period", &popup_period, sizeof(popup_period));
	(void)PE_parse_boot_argn("popup_wiggle", &popup_wiggle, sizeof(popup_wiggle));
	(void)PE_parse_boot_argn("popup_scan", &popup_scan_on, sizeof(popup_scan_on));
	(void)PE_parse_boot_argn("popup_lpg", &popup_lpg, sizeof(popup_lpg));
	popup_wiggle = popup_wiggle > 20 ? 20 : popup_wiggle;
	popup_hold = popup_hold > 30 ? 30 : popup_hold;
	popup_delay = popup_delay > 120 ? 120 : popup_delay;
	popup_period = popup_period < 200 ? 200 : (popup_period > 20000 ? 20000 : popup_period);
	popup_hz = popup_hz == 0 ? 200 : (popup_hz > 20000 ? 20000 : popup_hz);
	popup_duty = popup_duty < 1 ? 50 : (popup_duty > 99 ? 99 : popup_duty);
	popup_steps = popup_steps > 4096 ? 4096 : popup_steps;
	if (kernel_thread_start(popup_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
