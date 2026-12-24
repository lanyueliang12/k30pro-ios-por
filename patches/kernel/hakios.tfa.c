/*
 * lmi's speaker amplifier: an NXP TFA9874 at I2C 0x34, on the serial engine 3 bus
 * (GPIO 119 data, GPIO 120 clock), enabled by GPIO 114, interrupt on GPIO 100.
 *
 * Everything above was read from the phone itself: its live device tree
 * (soc/i2c@98c000/tfa98xx@34 with reset-gpio = <&tlmm 0x72 0>, irq-gpio = <&tlmm 0x64 0>,
 * and qupv3_se3_i2c_active on gpio119/gpio120), /sys/bus/i2c/devices/1-0034 -> tfa98xx, and
 * /mnt/vendor/persist/audio/tfa9874_chk.txt ("PA Version = TFA9874"). The device tree's
 * cs35l41_* pin nodes belong to Qualcomm's reference board and are not wired on lmi.
 *
 * This file is the bring-up: boot-arg tfa_probe=N looks at the chip without making a sound.
 *   1  read the device id and the first sixteen registers (the bus and the chip's identity)
 *   2  and pulse the enable line first (the chip answers only after it)
 *   3  and read the interrupt state and the amplifier's status word
 *
 * The register numbers are the TFA987x family's own (0x00 SYSCTRL, 0x03 DEVICE_ID,
 * 0x04 I2SCTRL, 0x06 AMPE ...), which is why this is not the AW88261 code next door:
 * different chip, different register file.
 */

#include <sys/systm.h>
#include <sys/hakios.audio.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>

/* (the two the sibling drivers declare the same way: bsd/dev/hakios.sound.c) */
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern void hakios_tl(const char *, ...) __printflike(1, 2);

static bool tfa_bring_up(uint8_t address);

#define TFA_I2C_ADDRESS         0x34
#define TFA_PIN_SDA             119             /* qupv3_se3_i2c_active: gpio119 */
#define TFA_PIN_SCL             120             /* ... and gpio120 */
#define TFA_PIN_ENABLE          114             /* smartpa_enable_active */
#define TFA_PIN_IRQ             100             /* smartpa_int_active */
#define TFA_BUS_SLOW            8               /* half-bit time, microseconds * this */

/*
 * The pins are on the north block. 0x0f100000 is a different decode of the same space and
 * writing it reset the phone (two runs died there); 0x0f900000 is the base the working
 * Bluetooth driver pokes for its own pins, so it is the one that is used here too.
 */
#define TFA_SYSCTRL     0x00
#define TFA_AUDFS_REG   0x02
#define TFA_REV_REG     0x03
#define TFA_TDM1        0x20
#define TFA_TDM2        0x21
#define TFA_TDM3        0x22
#define TFA_STATUS      0x10
/* (k30 bili212-tfa3) Verified live TFA9874 volume/mute controls:
 *   TDMSPKG = 0x6163 (reg 0x61 bits [9:6], 4-bit, larger = louder; tfa98xx.cnt default 4)
 *   AMPE    = SYSCTRL (reg 0x00) bit 3 (0 = verified hardware mute; 0x13e0 MANMUTE is read-only)
 *   AMPGAIN (reg 0x52 bits [12:5]) left untouched (verified no live effect in MANSTATE=9). */
#define TFA_TDMSPKG_REG         0x61
#define TFA_TDMSPKG_SHIFT       6u
#define TFA_TDMSPKG_MASK        (0xfu << TFA_TDMSPKG_SHIFT)
#define TFA_TDMSPKG_DEFAULT     4u
#define TFA_AMPGAIN_REG         0x52
#define TFA_AMPGAIN_SHIFT       5u
#define TFA_AMPGAIN_MASK        (0xffu << TFA_AMPGAIN_SHIFT)
#define TFA_AMPGAIN_CALL        24u   /* (k30 bili212-tfa5) 0x431c: unlocks audible TDMSPKG steps */
#define TFA_AMPGAIN_DEFAULT     190u  /* (k30 bili212-tfa5) 0x57dc: V1.16 default for media playback */
#define TFA_SYSCTRL_DCA         (1u << 4)
#define TFA_SYSCTRL_AMPE        (1u << 3)
#define TFA_SYSCTRL_PWDN        (1u << 0)
#define TFA_TLMM_PHYS           0x0f900000UL
#define TFA_TLMM_SIZE           0xa0000UL
#define GPIO_CFG(n)             (0x1000u * (n))
#define GPIO_IO(n)              (0x1000u * (n) + 4)
#define CFG_FUNC(n)             ((uint32_t)(n) << 2)
#define CFG_2MA                 0
#define CFG_OUTPUT              (1u << 9)
#define CFG_PULL_UP             3u

/* the TFA987x register file's first words */
static const struct {
	uint16_t reg;
	const char *name;
} tfa_regs[] = {
	{ 0x00, "SYSCTRL" },
	{ 0x01, "SYSCTRL2" },
	{ 0x02, "AMPMODE" },
	{ 0x03, "DEVICE_ID" },
	{ 0x04, "I2SCTRL" },
	{ 0x05, "BATPROT" },
	{ 0x06, "AMPE" },
	{ 0x07, "DCDCBOOST" },
	{ 0x08, "SPKCAL" },
	{ 0x09, "SYSCTRL3" },
	{ 0x0a, "I2SSEL" },
	{ 0x0b, "MTPCTRL" },
};
#define TFA_REG_COUNT           (sizeof(tfa_regs) / sizeof(tfa_regs[0]))

static vm_offset_t tfa_tlmm;
static uint32_t tfa_probe_level;
static bool tfa_configured;
static LCK_GRP_DECLARE(tfa_lock_group, "hakios-tfa");
static LCK_MTX_DECLARE(tfa_lock, &tfa_lock_group);

/* (k30 bili212-tfa6) Verified on K30 Pro: TDMSPKG (ctrl_attr) is ATTENUATION (15=quietest, 0=loudest).
 * Paired with AMPGAIN=24 (0x431c) during calls; step 0 also clears AMPE for hard mute. */
static const uint8_t tfa_vol_tdmspkg[HAKIOS_VOICE_VOL_MAX + 1u] = {
	15u, /* 0: mute (AMPE=0, max attenuation) */
	15u, /* 1: quietest unmuted */
	12u, /* 2: quiet */
	8u,  /* 3: medium */
	4u,  /* 4: default (matches lmi tfa98xx.cnt) */
	0u,  /* 5: loudest (0 dB attenuation) */
};

static uint32_t
tfa_rd(unsigned pin, unsigned off)
{
	return *(volatile uint32_t *)(tfa_tlmm + GPIO_CFG(pin) + off);
}

static void
tfa_wr(unsigned pin, unsigned off, uint32_t value)
{
	*(volatile uint32_t *)(tfa_tlmm + GPIO_CFG(pin) + off) = value;
}

/* An open-drain line: driving low is an output, letting go is an input with the board's pull-up. */
static void
tfa_line(unsigned pin, bool release)
{
	tfa_wr(pin, 0, release ? (CFG_FUNC(0) | CFG_2MA | CFG_PULL_UP) : (CFG_FUNC(0) | CFG_2MA | CFG_OUTPUT));
	if (release) {
		(void)tfa_rd(pin, 0);
	}
}

static bool
tfa_level(unsigned pin)
{
	return (tfa_rd(pin, 4) & 1u) != 0;
}

static void
tfa_delay_us(unsigned us)
{
	delay(us * TFA_BUS_SLOW);
}

static bool
tfa_i2c_start(void)
{
	tfa_line(TFA_PIN_SDA, true);
	tfa_line(TFA_PIN_SCL, true);
	if (!tfa_level(TFA_PIN_SDA) || !tfa_level(TFA_PIN_SCL)) {
		return false;
	}
	tfa_delay_us(5);
	tfa_line(TFA_PIN_SDA, false);
	tfa_delay_us(5);
	tfa_line(TFA_PIN_SCL, false);
	tfa_delay_us(5);
	return true;
}

static void
tfa_i2c_stop(void)
{
	tfa_line(TFA_PIN_SDA, false);
	tfa_delay_us(5);
	tfa_line(TFA_PIN_SCL, true);
	tfa_delay_us(5);
	tfa_line(TFA_PIN_SDA, true);
	tfa_delay_us(5);
}

static bool
tfa_i2c_bit(bool out)
{
	tfa_line(TFA_PIN_SDA, out);
	tfa_delay_us(5);
	tfa_line(TFA_PIN_SCL, true);
	tfa_delay_us(5);
	bool ack = tfa_level(TFA_PIN_SDA);
	tfa_line(TFA_PIN_SCL, false);
	tfa_delay_us(5);
	return ack;
}

static bool
tfa_i2c_byte(uint8_t value, bool *acked)
{
	for (int bit = 7; bit >= 0; bit--) {
		(void)tfa_i2c_bit((value >> bit) & 1);
	}
	tfa_line(TFA_PIN_SDA, true);                    /* let go for the acknowledge */
	tfa_delay_us(5);
	tfa_line(TFA_PIN_SCL, true);
	tfa_delay_us(5);
	bool ack = !tfa_level(TFA_PIN_SDA);
	tfa_line(TFA_PIN_SCL, false);
	tfa_delay_us(5);
	if (acked != NULL) {
		*acked = ack;
	}
	return ack;
}

/*
 * The master's acknowledge: the data line held low through the ninth clock. The first version
 * of this file let the line go instead, which is a *not* acknowledge -- so the amplifier stopped
 * driving after the high byte of a register and the low byte read as 0xff (DEVICE_ID came back
 * as 0x00ff, which is exactly what a released bus reads as).
 */
static void
tfa_i2c_master_ack(bool ack)
{
	tfa_line(TFA_PIN_SDA, !ack);            /* low is acknowledge */
	tfa_delay_us(5);
	tfa_line(TFA_PIN_SCL, true);
	tfa_delay_us(5);
	tfa_line(TFA_PIN_SCL, false);
	tfa_delay_us(5);
	tfa_line(TFA_PIN_SDA, true);
	tfa_delay_us(5);
}

static uint8_t
tfa_i2c_read_byte(void)
{
	uint8_t value = 0;

	tfa_line(TFA_PIN_SDA, true);
	for (int bit = 7; bit >= 0; bit--) {
		tfa_delay_us(5);
		tfa_line(TFA_PIN_SCL, true);
		tfa_delay_us(5);
		if (tfa_level(TFA_PIN_SDA)) {
			value |= (uint8_t)(1u << bit);
		}
		tfa_line(TFA_PIN_SCL, false);
	}
	return value;
}

/* 16-bit address, 16-bit data -- the TFA98xx family's own transfer */
static bool
tfa_read(uint8_t address, uint16_t reg, uint16_t *value)
{
	bool acked = false;

	if (!tfa_i2c_start()) {
		return false;
	}
	(void)tfa_i2c_byte((uint8_t)(address << 1), &acked);
	if (!acked) {
		tfa_i2c_stop();
		return false;
	}
	(void)tfa_i2c_byte((uint8_t)(reg >> 8), NULL);
	(void)tfa_i2c_byte((uint8_t)reg, NULL);
	(void)tfa_i2c_start();
	(void)tfa_i2c_byte((uint8_t)((address << 1) | 1), &acked);
	if (!acked) {
		tfa_i2c_stop();
		return false;
	}
	uint16_t high = tfa_i2c_read_byte();
	tfa_i2c_master_ack(true);               /* there is a second byte coming */
	uint16_t low = tfa_i2c_read_byte();
	tfa_i2c_master_ack(false);              /* the last one */
	tfa_i2c_stop();
	*value = (uint16_t)((high << 8) | low);
	return true;
}

/* Some of the family address registers with one byte instead of two; both are tried, because
 * which one this part takes is exactly what the first answers did not settle (DEVICE_ID came
 * back as 0x0001 for a part whose id ends in 0x74). */
static bool
tfa_read8(uint8_t address, uint8_t reg, uint16_t *value)
{
	bool acked = false;

	if (!tfa_i2c_start()) {
		return false;
	}
	(void)tfa_i2c_byte((uint8_t)(address << 1), &acked);
	if (!acked) {
		tfa_i2c_stop();
		return false;
	}
	(void)tfa_i2c_byte(reg, NULL);
	(void)tfa_i2c_start();
	(void)tfa_i2c_byte((uint8_t)((address << 1) | 1), &acked);
	if (!acked) {
		tfa_i2c_stop();
		return false;
	}
	uint16_t high = tfa_i2c_read_byte();
	tfa_i2c_master_ack(true);
	uint16_t low = tfa_i2c_read_byte();
	tfa_i2c_master_ack(false);
	tfa_i2c_stop();
	*value = (uint16_t)((high << 8) | low);
	return true;
}

static bool
tfa_write(uint8_t address, uint16_t reg, uint16_t value)
{
	bool acked = false;

	if (!tfa_i2c_start()) {
		return false;
	}
	(void)tfa_i2c_byte((uint8_t)(address << 1), &acked);
	if (!acked) {
		tfa_i2c_stop();
		return false;
	}
	(void)tfa_i2c_byte((uint8_t)(reg >> 8), NULL);
	(void)tfa_i2c_byte((uint8_t)reg, NULL);
	(void)tfa_i2c_byte((uint8_t)(value >> 8), NULL);
	(void)tfa_i2c_byte((uint8_t)value, &acked);
	tfa_i2c_stop();
	return acked;
}

static void
tfa_pins_take(void)
{
	uint32_t cfg_sda = tfa_rd(TFA_PIN_SDA, 0), cfg_scl = tfa_rd(TFA_PIN_SCL, 0);
	uint32_t cfg_en = tfa_rd(TFA_PIN_ENABLE, 0), io_en = tfa_rd(TFA_PIN_ENABLE, 4);

	hakios_tl("tfa: lmi speaker amplifier, I2C 0x%02x on gpio%d/gpio%d, enable gpio%d, interrupt gpio%d\n",
	    TFA_I2C_ADDRESS, TFA_PIN_SDA, TFA_PIN_SCL, TFA_PIN_ENABLE, TFA_PIN_IRQ);
	hakios_tl("tfa: pins before -- sda cfg %#x scl cfg %#x enable cfg %#x io %#x\n", cfg_sda, cfg_scl, cfg_en, io_en);

	if (tfa_probe_level == 4) {
		/* The enable line first: the chip answers on the bus only after it. */
		tfa_wr(TFA_PIN_ENABLE, 0, CFG_FUNC(0) | CFG_2MA | CFG_OUTPUT);
		tfa_wr(TFA_PIN_ENABLE, 4, 0);           /* low: the reset the chip's own driver pulses */
		delay(10000);
		tfa_wr(TFA_PIN_ENABLE, 4, 2);           /* high: out of reset */
		hakios_tl("tfa: enable gpio%d driven (both polarities are tried below)\n", TFA_PIN_ENABLE);
		delay(30000);
	}
}

static void
tfa_pins_give(void)
{
	tfa_line(TFA_PIN_SDA, true);
	tfa_line(TFA_PIN_SCL, true);
}

static void
tfa_probe_thread(void *arg, int wait_result)
{
	(void)arg;
	(void)wait_result;

	hakios_tl("tfa: the probe thread is running, about to map the pin controller at %#lx\n",
	    (unsigned long)TFA_TLMM_PHYS);
	/*
	 * Two decodes of the pin controller are tried, because which one the pins answer on is
	 * exactly what this run is for: the Bluetooth driver works through 0x0f900000 (the north
	 * block), while the device tree gives the whole controller as 0x0f000000 with the pins at
	 * 0x1000 apiece from there. A write that does not read back is a write to a hole, and the
	 * amplifier's silence says so.
	 */
	static const unsigned long bases[] = { 0x0f900000UL, 0x0f000000UL };

	for (unsigned b = 0; b < sizeof(bases) / sizeof(bases[0]); b++) {
		uint16_t id = 0;

		tfa_tlmm = ml_io_map(bases[b], TFA_TLMM_SIZE);
		hakios_tl("tfa: base %#lx mapped -> %p\n", bases[b], (void *)tfa_tlmm);
		if (tfa_tlmm == 0) {
			continue;
		}
		tfa_pins_take();
		tfa_pins_give();

		tfa_line(TFA_PIN_SDA, true);
		tfa_line(TFA_PIN_SCL, true);
		tfa_delay_us(20);
		hakios_tl("tfa: base %#lx: idle bus reads sda %d scl %d (1/1 means the pull-ups hold it)\n", bases[b],
		    tfa_level(TFA_PIN_SDA), tfa_level(TFA_PIN_SCL));

		if (tfa_probe_level == 3) {
			/*
			 * Read only: the enable line is left exactly as the firmware left it. This is the
			 * run that answers the first question -- whether the amplifier is on the bus at all
			 * before anything of ours touches its reset line (audio7's run, which came back
			 * with a log, did it this way and the chip did not answer; this repeats it on the
			 * tile-corrected build and adds the line levels).
			 */
			hakios_tl("tfa: base %#lx: read only, the enable line is not touched\n", bases[b]);
			for (unsigned a = 0; a < 2; a++) {
				uint8_t address = a == 0 ? TFA_I2C_ADDRESS : TFA_I2C_ADDRESS + 1;
				uint16_t v16 = 0, v8 = 0;
				bool ok16 = tfa_read(address, 0x03, &v16);
				bool ok8 = tfa_read8(address, 0x03, &v8);

				if (!ok16 && !ok8) {
					hakios_tl("tfa: base %#lx address %#02x: no answer (read only)\n", bases[b], address);
					continue;
				}
				hakios_tl("tfa: *** base %#lx address %#02x answers: DEVICE_ID 16-bit reg %s%#06x, 8-bit reg %s%#06x ***\n",
				    bases[b], address, ok16 ? "" : "(no) ", v16, ok8 ? "" : "(no) ", v8);
				/* and the registers around it, so the addressing can be told apart */
				static const uint16_t probe_regs[] = { 0x00, 0x01, 0x04, 0x06 };
				for (unsigned r = 0; r < 4; r++) {
					uint16_t a16 = 0, a8 = 0;
					bool o16 = tfa_read(address, probe_regs[r], &a16);
					bool o8 = tfa_read8(address, (uint8_t)probe_regs[r], &a8);

					hakios_tl("tfa:   [%#04x] 16-bit: %s%#06x   8-bit: %s%#06x\n", probe_regs[r],
					    o16 ? "" : "(no) ", a16, o8 ? "" : "(no) ", a8);
				}
				break;
			}
			continue;
		}
		/*
		 * The enable line's polarity is not certain: the device tree calls it reset-gpio, and a
		 * reset is active low on most parts while some smart amplifiers want the line high to
		 * run. Both are tried, each followed by a full register read, so one run says which --
		 * if either -- brings the chip onto the bus.
		 */
		if (tfa_probe_level >= 5) {
			/* the enable line held high (that is the state the chip answers in), then straight
			 * to the bring-up: the 8-bit register file is what tfa_bring_up() uses */
			uint16_t id8 = 0;
			bool ok8 = tfa_read8(TFA_I2C_ADDRESS, TFA_REV_REG, &id8);
			hakios_tl("tfa: base %#lx, enable high: DEVICE_ID (8-bit reg) %s%#06x\n", bases[b],
			    ok8 ? "" : "(no) ", id8);
			if (ok8) {
				/* stay on the base that answered: the next one is a hole and would move the
				 * pin pointer away from the working block before the bring-up runs */
				break;
			}
			continue;
		}
		for (unsigned pol = 0; pol < 2; pol++) {
			unsigned high = pol == 0 ? 2 : 0;      /* pol 0: low then high; pol 1: high then low */

			tfa_wr(TFA_PIN_ENABLE, 0, CFG_FUNC(0) | CFG_2MA | CFG_OUTPUT);
			tfa_wr(TFA_PIN_ENABLE, 4, high ? 0 : 2);
			delay(10000);
			tfa_wr(TFA_PIN_ENABLE, 4, high ? 2 : 0);
			hakios_tl("tfa: base %#lx: enable line %s, waiting\n", bases[b], high ? "low then high" : "high then low");
			delay(30000);

			for (unsigned a = 0; a < 2; a++) {
				uint8_t address = a == 0 ? TFA_I2C_ADDRESS : TFA_I2C_ADDRESS + 1;

				if (tfa_read(address, 0x03, &id)) {
					hakios_tl("tfa: *** AT BASE %#lx, ENABLE %s, ADDRESS %#02x THE AMPLIFIER ANSWERS: "
					    "DEVICE_ID = %#06x ***\n", bases[b], high ? "low->high" : "high->low", address, id);
					break;
				}
				hakios_tl("tfa: base %#lx enable %s address %#02x: no answer\n", bases[b],
				    high ? "low->high" : "high->low", address);
			}
		}
	}

	if (tfa_probe_level >= 5) {
		hakios_tl("tfa: level %u: bringing the amplifier up\n", (unsigned)tfa_probe_level);
		lck_mtx_lock(&tfa_lock);
		tfa_configured = tfa_bring_up(TFA_I2C_ADDRESS);
		lck_mtx_unlock(&tfa_lock);
		hakios_tl("tfa: done (configured=%d)\n", tfa_configured ? 1 : 0);
		thread_terminate(current_thread());
	}

	/* the register file, on whichever base the chip answered on (the loop above leaves the last) */
	for (unsigned i = 0; i < TFA_REG_COUNT; i++) {
		uint16_t value = 0;

		if (tfa_read(TFA_I2C_ADDRESS, tfa_regs[i].reg, &value)) {
			hakios_tl("tfa: [%#04x] %-10s = %#06x\n", tfa_regs[i].reg, tfa_regs[i].name, value);
		} else {
			hakios_tl("tfa: [%#04x] %-10s = no answer\n", tfa_regs[i].reg, tfa_regs[i].name);
			break;
		}
	}

	if (tfa_probe_level >= 3) {
		/* Reading a register back proves the write path too, and the write is a harmless one:
		 * the chip's own SYSCTRL value, put back as it was read. */
		uint16_t sysctrl = 0;

		if (tfa_read(TFA_I2C_ADDRESS, 0x00, &sysctrl) &&
		    tfa_write(TFA_I2C_ADDRESS, 0x00, sysctrl)) {
			hakios_tl("tfa: SYSCTRL written back as %#06x (the write path answers)\n", sysctrl);
		} else {
			hakios_tl("tfa: the write path did not answer\n");
		}
	}
	hakios_tl("tfa: done\n");
	thread_terminate(current_thread());
}


/* ---- the bring-up, from NXP's own driver ------------------------------------------------
 *
 * Reference: github.com/nxpsw/tfa98xx, inc/tfa9874_tfafieldnames.h and tfa_init.c. Its
 * tfa9874_specific() holds the register table for this part's revision, and the revision is
 * what the chip answered with: DEVICE_ID 0x0c74 -> the "V1.16" table.
 *
 * The bitfields, decoded from that header (bf = register << 8 | position << 4 | width - 1):
 *   reg 0x00  PWDN bit0, I2CR bit1, AMPE bit3, DCA bit4      (the amplifier's own control)
 *   reg 0x02  AUDFS bits 0-3  sample rate (8 = 48 kHz)
 *   reg 0x20  TDME bit4 (interface on), TDMMODE bit5 (0 = slave), TDMFSLN 7-10,
 *             TDMFSPOL bit11, TDMNBCK 12-15
 *   reg 0x21  TDMSLOTS 0-3, TDMSLLN 4-8, TDMBRMG 9-13, TDMDEL bit14
 *   reg 0x22  TDMSSIZE 2-6
 */


static bool
tfa_write8(uint8_t address, uint8_t reg, uint16_t value)
{
	bool acked = false;

	if (!tfa_i2c_start()) {
		return false;
	}
	(void)tfa_i2c_byte((uint8_t)(address << 1), &acked);
	if (!acked) {
		tfa_i2c_stop();
		return false;
	}
	(void)tfa_i2c_byte(reg, NULL);
	(void)tfa_i2c_byte((uint8_t)(value >> 8), NULL);
	(void)tfa_i2c_byte((uint8_t)value, &acked);
	tfa_i2c_stop();
	return acked;
}

/* NXP's table for revision 0x0c74 (V1.16), in order, after the two unlock keys */
static const struct {
	uint8_t reg;
	uint16_t value;
} tfa9874_v116[] = {
	{ 0x02, 0x22c8 }, { 0x52, 0x57dc }, { 0x53, 0x003e }, { 0x56, 0x0400 },
	{ 0x61, 0x0110 }, { 0x6f, 0x00a5 }, { 0x70, 0x07f8 }, { 0x73, 0x0047 },
	{ 0x74, 0x5098 }, { 0x75, 0x8d28 }, { 0x80, 0x0000 }, { 0x83, 0x0799 },
	{ 0x84, 0x0081 },
};

static bool
tfa_rmw8(uint8_t address, uint8_t reg, uint16_t mask, uint16_t value)
{
	uint16_t cur = 0;

	if (!tfa_read8(address, reg, &cur)) {
		return false;
	}
	return tfa_write8(address, reg, (uint16_t)((cur & ~mask) | (value & mask)));
}

static void
tfa_dump_regs(uint8_t address, const char *tag)
{
	static const uint8_t regs[] = {
		0x00, 0x01, 0x02, 0x03, 0x10, 0x11, 0x13, 0x14,
		0x20, 0x21, 0x22, 0x23, 0x26, 0x27, 0x52, 0x61,
		0x64, 0x68, 0x70, 0x74, 0x75, 0x76, 0x83,
	};
	uint16_t v[sizeof(regs)];

	for (unsigned i = 0; i < sizeof(regs); i++) {
		v[i] = 0xffff;
		(void)tfa_read8(address, regs[i], &v[i]);
	}
	hakios_tl("tfa: %s: 00=%#06x 01=%#06x 02=%#06x 10=%#06x 11=%#06x 13=%#06x 14=%#06x | 20=%#06x 21=%#06x 22=%#06x 23=%#06x 26=%#06x 27=%#06x\n",
	    tag, v[0], v[1], v[2], v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11], v[12], v[13]);
	hakios_tl("tfa: %s: 52=%#06x 61=%#06x 64=%#06x 68=%#06x 70=%#06x 74=%#06x 75=%#06x 76=%#06x 83=%#06x (MANMUTE %u MANOPER %u)\n",
	    tag, v[14], v[15], v[16], v[17], v[18], v[19], v[20], v[21], v[22], (v[6] >> 14) & 1, (v[6] >> 15) & 1);
}

/*
 * What the amplifier says about itself, said out loud: 0x10 carries the alarms (bit 6 the TDM
 * error, bit 7 the lost clock), 0x11 the stable clock (bit 7), TDMLUTER (bit 8) and the engage bit (bit 13).
 * 0x14 carries MANSTATE [6:3] (9 = operating) and CLKOOR (bit 2).
 */
static void
tfa_report_locked(const char *when)
{
	uint16_t s0 = 0, s1 = 0, s4 = 0, ctrl = 0, c1 = 0, irq = 0;

	if (!tfa_read8(TFA_I2C_ADDRESS, 0x10, &s0) || !tfa_read8(TFA_I2C_ADDRESS, 0x11, &s1) ||
	    !tfa_read8(TFA_I2C_ADDRESS, 0x14, &s4) || !tfa_read8(TFA_I2C_ADDRESS, TFA_SYSCTRL, &ctrl) ||
	    !tfa_read8(TFA_I2C_ADDRESS, 0x01, &c1)) {
		hakios_tl("tfa: %s: the amplifier does not answer\n", when);
		return;
	}
	(void)tfa_read8(TFA_I2C_ADDRESS, 0x40, &irq);
	hakios_tl("tfa: %s: SYSCTRL %#06x (DCA %u AMPE %u PWDN %u) SYS1 %#06x (MANSCONF %u) MANSTATE %u\n",
	    when, ctrl, (ctrl >> 4) & 1, (ctrl >> 3) & 1, ctrl & 1, c1, (c1 >> 2) & 1, (s4 >> 3) & 0xf);
	hakios_tl("tfa: %s: 0x10 %#06x (NOCLK %u TDMERR %u MANALARM %u) | 0x11 %#06x (PLLS %u CLKS %u TDMLUTER %u SWS %u AMPS %u AREFS %u) irq %#06x\n",
	    when, s0, (s0 >> 7) & 1, (s0 >> 6) & 1, (s0 >> 5) & 1,
	    s1, (s1 >> 6) & 1, (s1 >> 7) & 1, (s1 >> 8) & 1, (s1 >> 13) & 1, (s1 >> 14) & 1, (s1 >> 15) & 1, irq);
}

void
hakios_tfa_report(const char *when)
{
	lck_mtx_lock(&tfa_lock);
	if (tfa_tlmm == 0) {
		lck_mtx_unlock(&tfa_lock);
		return;
	}
	tfa_report_locked(when);
	lck_mtx_unlock(&tfa_lock);
}

static bool
tfa_apply_vol(uint32_t ampgain, uint32_t spg, bool unmute, uint32_t tag_step)
{
	uint16_t cur52 = 0, cur61 = 0, cur00 = 0;
	uint16_t want52, want61, want00, rb52 = 0, rb61 = 0, rb00 = 0;
	bool ok, wrote52 = false, wrote61 = false, wrote00 = false;

	if (ampgain > 0xffu) {
		ampgain = 0xffu;
	}
	if (spg > 0xfu) {
		spg = 0xfu;
	}

	lck_mtx_lock(&tfa_lock);
	if (tfa_tlmm == 0 || !tfa_configured) {
		lck_mtx_unlock(&tfa_lock);
		hakios_tl("tfa: vol step %u skipped (tlmm=%p cfg=%d)\n",
		    tag_step, (void *)tfa_tlmm, tfa_configured ? 1 : 0);
		return false;
	}

	ok = tfa_read8(TFA_I2C_ADDRESS, TFA_AMPGAIN_REG, &cur52) &&
	    tfa_read8(TFA_I2C_ADDRESS, TFA_TDMSPKG_REG, &cur61) &&
	    tfa_read8(TFA_I2C_ADDRESS, TFA_SYSCTRL, &cur00);
	if (ok) {
		want52 = (uint16_t)((cur52 & ~TFA_AMPGAIN_MASK) |
		    ((uint16_t)(ampgain << TFA_AMPGAIN_SHIFT) & TFA_AMPGAIN_MASK));
		want61 = (uint16_t)((cur61 & ~TFA_TDMSPKG_MASK) |
		    ((uint16_t)(spg << TFA_TDMSPKG_SHIFT) & TFA_TDMSPKG_MASK));
		if (!unmute) {
			want00 = (uint16_t)(cur00 & ~TFA_SYSCTRL_AMPE);
		} else {
			want00 = (uint16_t)((cur00 & ~(TFA_SYSCTRL_DCA | TFA_SYSCTRL_AMPE | TFA_SYSCTRL_PWDN)) |
			    (TFA_SYSCTRL_DCA | TFA_SYSCTRL_AMPE));
		}
		if (want52 != cur52) {
			ok = tfa_write8(TFA_I2C_ADDRESS, TFA_AMPGAIN_REG, want52);
			wrote52 = true;
		}
		if (ok && want61 != cur61) {
			ok = tfa_write8(TFA_I2C_ADDRESS, TFA_TDMSPKG_REG, want61);
			wrote61 = true;
		}
		if (ok && want00 != cur00) {
			ok = tfa_write8(TFA_I2C_ADDRESS, TFA_SYSCTRL, want00);
			wrote00 = true;
		}
		if (wrote52 || wrote61 || wrote00) {
			(void)tfa_read8(TFA_I2C_ADDRESS, TFA_AMPGAIN_REG, &rb52);
			(void)tfa_read8(TFA_I2C_ADDRESS, TFA_TDMSPKG_REG, &rb61);
			(void)tfa_read8(TFA_I2C_ADDRESS, TFA_SYSCTRL, &rb00);
		} else {
			rb52 = cur52;
			rb61 = cur61;
			rb00 = cur00;
		}
	}
	lck_mtx_unlock(&tfa_lock);

	hakios_tl("tfa: vol step %u -> AMP=%u TDMSPKG=%u AMPE=%u ok=%d w=%d/%d/%d (rb 52=%#06x 61=%#06x 00=%#06x)\n",
	    tag_step, (unsigned)ampgain, (unsigned)spg, unmute ? 1u : 0u, ok ? 1 : 0,
	    wrote52 ? 1 : 0, wrote61 ? 1 : 0, wrote00 ? 1 : 0, rb52, rb61, rb00);
	return ok;
}

/* (k30 bili212-tfa5) Verified on K30 Pro: AMPGAIN=24 (0x431c) + TDMSPKG 0..15 + AMPE=0 mute. */
bool
hakios_tfa_set_volume(uint32_t step)
{
	if (step > HAKIOS_VOICE_VOL_MAX) {
		step = HAKIOS_VOICE_VOL_MAX;
	}
	return tfa_apply_vol(TFA_AMPGAIN_CALL, tfa_vol_tdmspkg[step], step != 0u, step);
}

bool
hakios_tfa_restore_volume(void)
{
	return tfa_apply_vol(TFA_AMPGAIN_DEFAULT, TFA_TDMSPKG_DEFAULT, true, HAKIOS_VOICE_VOL_DEFAULT);
}

static bool
tfa_parse_u32(const char *s, bool default_hex, uint32_t *out, const char **next)
{
	uint32_t base = default_hex ? 16u : 10u, val = 0;
	bool any = false;

	while (*s == ' ' || *s == '\t') {
		s++;
	}
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		base = 16u;
		s += 2;
	}
	for (;;) {
		char c = *s;
		uint32_t d;
		if (c >= '0' && c <= '9') {
			d = (uint32_t)(c - '0');
		} else if (base == 16u && c >= 'a' && c <= 'f') {
			d = (uint32_t)(c - 'a' + 10);
		} else if (base == 16u && c >= 'A' && c <= 'F') {
			d = (uint32_t)(c - 'A' + 10);
		} else {
			break;
		}
		if (d >= base) {
			break;
		}
		val = val * base + d;
		any = true;
		s++;
	}
	if (!any) {
		return false;
	}
	*out = val;
	if (next != NULL) {
		*next = s;
	}
	return true;
}

/* (k30 bili212-tfa2) Live USB serial console tool:
 *   tfa [dump]        dump regs + status
 *   tfa tdme          cycle reg 0x20 bit 4 (TDME 0->1)
 *   tfa ampe <0|1>    set/clear SYSCTRL.AMPE (reg 0x00 bit 3)
 *   tfa amp <0..255>  set AMPGAIN (reg 0x52 bits [12:5], decimal or 0x hex)
 *   tfa spg <0..15>   set TDMSPKG (reg 0x61 bits [9:6])
 *   tfa vol <0..5>    call hakios_tfa_set_volume(n)
 *   tfa r <reg>       read 8-bit hex reg
 *   tfa w <reg> <val> write 8-bit hex reg with 16-bit hex val
 */
void
hakios_tfa_console(const char *arg)
{
	uint32_t a = 0, b = 0;
	uint16_t cur = 0, rb = 0;
	const char *p = arg ? arg : "";
	bool ok;

	while (*p == ' ' || *p == '\t') {
		p++;
	}
	if (*p == 0 || strcmp(p, "dump") == 0) {
		lck_mtx_lock(&tfa_lock);
		if (tfa_tlmm == 0) {
			lck_mtx_unlock(&tfa_lock);
			hakios_tl("tfa: con: tlmm not mapped\n");
			return;
		}
		tfa_dump_regs(TFA_I2C_ADDRESS, "con");
		tfa_report_locked("con");
		lck_mtx_unlock(&tfa_lock);
		return;
	}
	if (strcmp(p, "tdme") == 0) {
		lck_mtx_lock(&tfa_lock);
		if (tfa_tlmm == 0) {
			lck_mtx_unlock(&tfa_lock);
			hakios_tl("tfa: con: tlmm not mapped\n");
			return;
		}
		ok = tfa_rmw8(TFA_I2C_ADDRESS, TFA_TDM1, 1u << 4, 0u);
		ok = ok && tfa_rmw8(TFA_I2C_ADDRESS, TFA_TDM1, 1u << 4, 1u << 4);
		tfa_report_locked("con-tdme");
		lck_mtx_unlock(&tfa_lock);
		hakios_tl("tfa: con: tdme 0->1 ok=%d\n", ok ? 1 : 0);
		return;
	}
	if (strncmp(p, "vol ", 4) == 0 && tfa_parse_u32(p + 4, false, &a, NULL)) {
		(void)hakios_tfa_set_volume(a);
		return;
	}
	if (strncmp(p, "ampe ", 5) == 0 && tfa_parse_u32(p + 5, false, &a, NULL)) {
		lck_mtx_lock(&tfa_lock);
		if (tfa_tlmm == 0) {
			lck_mtx_unlock(&tfa_lock);
			hakios_tl("tfa: con: tlmm not mapped\n");
			return;
		}
		ok = tfa_rmw8(TFA_I2C_ADDRESS, TFA_SYSCTRL, TFA_SYSCTRL_AMPE, a ? TFA_SYSCTRL_AMPE : 0u);
		(void)tfa_read8(TFA_I2C_ADDRESS, TFA_SYSCTRL, &rb);
		lck_mtx_unlock(&tfa_lock);
		hakios_tl("tfa: con: AMPE=%u ok=%d (00=%#06x)\n", a ? 1u : 0u, ok ? 1 : 0, rb);
		return;
	}
	if (strncmp(p, "amp ", 4) == 0 && tfa_parse_u32(p + 4, false, &a, NULL) && a <= 0xffu) {
		lck_mtx_lock(&tfa_lock);
		if (tfa_tlmm == 0) {
			lck_mtx_unlock(&tfa_lock);
			hakios_tl("tfa: con: tlmm not mapped\n");
			return;
		}
		ok = tfa_rmw8(TFA_I2C_ADDRESS, TFA_AMPGAIN_REG, TFA_AMPGAIN_MASK,
		    (uint16_t)(a << TFA_AMPGAIN_SHIFT));
		(void)tfa_read8(TFA_I2C_ADDRESS, TFA_AMPGAIN_REG, &rb);
		(void)tfa_read8(TFA_I2C_ADDRESS, TFA_SYSCTRL, &cur);
		lck_mtx_unlock(&tfa_lock);
		hakios_tl("tfa: con: AMPGAIN=%u(%#x) ok=%d (52=%#06x 00=%#06x)\n", a, a, ok ? 1 : 0, rb, cur);
		return;
	}
	if (strncmp(p, "spg ", 4) == 0 && tfa_parse_u32(p + 4, false, &a, NULL) && a <= 0xfu) {
		lck_mtx_lock(&tfa_lock);
		if (tfa_tlmm == 0) {
			lck_mtx_unlock(&tfa_lock);
			hakios_tl("tfa: con: tlmm not mapped\n");
			return;
		}
		ok = tfa_rmw8(TFA_I2C_ADDRESS, 0x61, 0xfu << 6, (uint16_t)(a << 6));
		(void)tfa_read8(TFA_I2C_ADDRESS, 0x61, &rb);
		lck_mtx_unlock(&tfa_lock);
		hakios_tl("tfa: con: TDMSPKG=%u ok=%d (61=%#06x)\n", a, ok ? 1 : 0, rb);
		return;
	}
	if (strncmp(p, "r ", 2) == 0 && tfa_parse_u32(p + 2, true, &a, NULL) && a <= 0xffu) {
		lck_mtx_lock(&tfa_lock);
		if (tfa_tlmm == 0) {
			lck_mtx_unlock(&tfa_lock);
			hakios_tl("tfa: con: tlmm not mapped\n");
			return;
		}
		ok = tfa_read8(TFA_I2C_ADDRESS, (uint8_t)a, &rb);
		lck_mtx_unlock(&tfa_lock);
		hakios_tl("tfa: con: r[%#04x] ok=%d val=%#06x\n", a, ok ? 1 : 0, rb);
		return;
	}
	if (strncmp(p, "w ", 2) == 0 && tfa_parse_u32(p + 2, true, &a, &p) && a <= 0xffu &&
	    tfa_parse_u32(p, true, &b, NULL) && b <= 0xffffu) {
		lck_mtx_lock(&tfa_lock);
		if (tfa_tlmm == 0) {
			lck_mtx_unlock(&tfa_lock);
			hakios_tl("tfa: con: tlmm not mapped\n");
			return;
		}
		ok = tfa_write8(TFA_I2C_ADDRESS, (uint8_t)a, (uint16_t)b);
		(void)tfa_read8(TFA_I2C_ADDRESS, (uint8_t)a, &rb);
		lck_mtx_unlock(&tfa_lock);
		hakios_tl("tfa: con: w[%#04x]=%#06x ok=%d (rb=%#06x)\n", a, b, ok ? 1 : 0, rb);
		return;
	}
	hakios_tl("tfa: con: usage: tfa [dump | tdme | ampe 0|1 | amp 0..255 | spg 0..15 | vol 0..5 | r HEX | w HEX HEX]\n");
}

/* Called once ADSP PRI_MI2S (3.072 MHz BCK + 48 kHz WS) is running to engage TFA9874 cleanly. */
void
hakios_tfa_engage(const char *when)
{
	uint16_t dummy = 0;

	lck_mtx_lock(&tfa_lock);
	if (tfa_tlmm == 0) {
		lck_mtx_unlock(&tfa_lock);
		return;
	}
	/* Cycle TDME 0->1 and clear sticky IRQ flags (0x44) now that BCK/WS are running */
	(void)tfa_rmw8(TFA_I2C_ADDRESS, TFA_TDM1, 1u << 4, 0u);
	(void)tfa_rmw8(TFA_I2C_ADDRESS, TFA_TDM1, 1u << 4, 1u << 4);
	(void)tfa_write8(TFA_I2C_ADDRESS, 0x44, 0x00ff);
	/* Re-assert MANSCONF=1 and DCA=1 AMPE=1 PWDN=0 now that external BCK/WS are stable */
	(void)tfa_rmw8(TFA_I2C_ADDRESS, 0x01, 1u << 2, 1u << 2);
	(void)tfa_rmw8(TFA_I2C_ADDRESS, TFA_SYSCTRL, TFA_SYSCTRL_DCA | TFA_SYSCTRL_AMPE | TFA_SYSCTRL_PWDN,
	    TFA_SYSCTRL_DCA | TFA_SYSCTRL_AMPE);
	/* Sticky status flags in 0x10/0x11 are clear-on-read; read once to clear boot NOCLK, then wait & report */
	(void)tfa_read8(TFA_I2C_ADDRESS, 0x10, &dummy);
	(void)tfa_read8(TFA_I2C_ADDRESS, 0x11, &dummy);
	delay(20000);
	tfa_dump_regs(TFA_I2C_ADDRESS, when);
	tfa_report_locked(when);
	lck_mtx_unlock(&tfa_lock);
}

static bool
tfa_bring_up(uint8_t address)
{
	uint16_t id = 0, sysctrl = 0;

	if (!tfa_read8(address, TFA_REV_REG, &id)) {
		hakios_tl("tfa: no answer at 0x%02x: nothing to bring up\n", address);
		return false;
	}
	hakios_tl("tfa: DEVICE_ID %#06x (NXP's table for this part is %s)\n", id,
	    id == 0x0c74 ? "V1.16" : (id == 0x0b74 ? "V1.6" : (id == 0x0a74 ? "V25" : "an unknown revision")));
	tfa_dump_regs(address, "POR");

	/* key 1 and key 2, exactly as tfa9874_specific() and lmi tfa98xx.cnt do them */
	bool ok = tfa_write8(address, 0x0f, 0x5a6b);
	uint16_t fb = 0;
	if (ok && tfa_read8(address, 0xfb, &fb)) {
		ok = tfa_write8(address, 0xa0, (uint16_t)(fb ^ 0x005a));
	}
	ok = ok && tfa_write8(address, 0xa1, 0x005a);
	hakios_tl("tfa: unlock keys %s\n", ok ? "written" : "FAILED");

	for (unsigned i = 0; ok && i < sizeof(tfa9874_v116) / sizeof(tfa9874_v116[0]); i++) {
		ok = tfa_write8(address, tfa9874_v116[i].reg, tfa9874_v116[i].value);
		if (!ok) {
			hakios_tl("tfa: the table stopped at [%#04x] = %#06x\n", tfa9874_v116[i].reg,
			    tfa9874_v116[i].value);
		}
	}
	hakios_tl("tfa: the V1.16 table %s\n", ok ? "is written" : "did not finish");

	/* Match lmi tfa98xx.cnt + standard Philips I2S slave (48 kHz, 2 slots x 32 bits = 64 BCKs, TDMBRMG=0, 24-bit sample):
	 *   reg 0x02: keep V1.16 0x22c8 upper bits, set AUDFS=8 (48 kHz) and FRACTDEL=15 -> 0x21e8
	 *   reg 0x20: preserve POR TDMNBCK/TDMFSPOL/TDMFSLN, set TDME=1 (bit4), TDMMODE=0 (slave), TDMCLINV=0
	 *   reg 0x21: TDMSLOTS=1 (2 slots), TDMSLLN=31 (32 bits), TDMBRMG=0 (NO extra bits!), TDMDEL=1 (I2S 1-BCK delay), TDMADJ=0 -> 0x41f1
	 *   reg 0x22: TDMOOMP=0, TDMSSIZE=23 (24-bit sample matching ADSP ADM_BITS=24) in bits [6:0]
	 *   reg 0x23: TDMSPKE=1 (bit0), TDMCSE=1 (bit3), TDMVSE=1 (bit4)
	 *   reg 0x26: TDMSPKS=0 (slot 0), TDMCSS=1 (slot 1)
	 *   reg 0x27: TDMVSS=0 (slot 0)
	 *   reg 0x61: keep 0x0110 & set TDMSPKG=4 [9:6], TDMDCG=15 [5:2] (lmi tfa98xx.cnt)
	 *   reg 0x68: TDMSRCMAP=2, TDMSRCAS=1, TDMSRCBS=2 (lmi tfa98xx.cnt)
	 */
	ok = ok && tfa_rmw8(address, TFA_AUDFS_REG, 0x000f | (0x3fu << 5), 8u | (15u << 5));
	ok = ok && tfa_rmw8(address, TFA_TDM1, (1u << 4) | (1u << 5) | (1u << 6), (1u << 4));
	ok = ok && tfa_write8(address, TFA_TDM2, (1u << 15) | (1u << 14) | (0u << 9) | (31u << 4) | 1u);
	ok = ok && tfa_rmw8(address, TFA_TDM3, 0x007f, (23u << 2));
	ok = ok && tfa_rmw8(address, 0x23, (1u << 0) | (1u << 3) | (1u << 4), (1u << 0));
	ok = ok && tfa_rmw8(address, 0x26, 0xf00f, (1u << 12) | 0u);
	ok = ok && tfa_rmw8(address, 0x27, 0x000f, 0u);
	ok = ok && tfa_rmw8(address, 0x61, (0xfu << 6) | (0xfu << 2), (4u << 6) | (15u << 2));
	ok = ok && tfa_rmw8(address, 0x68, 0x007f, 2u | (1u << 3) | (2u << 5));
	/* Exact remaining lmi tfa98xx.cnt bitfields (speaker profile + boost/analog trims) */
	ok = ok && tfa_rmw8(address, 0x58, 0x1fu << 4, 1u << 4);
	ok = ok && tfa_rmw8(address, 0x62, 0x3u << 14, 0u << 14);
	ok = ok && tfa_rmw8(address, 0x64, 0x3u << 14, 1u << 14);
	ok = ok && tfa_rmw8(address, 0x66, 0x1u << 0, 0u);
	ok = ok && tfa_rmw8(address, 0x76, 0x3fu << 9, 0x3fu << 9);
	ok = ok && tfa_rmw8(address, 0x83, 0x07ffu, (0x1cu << 6) | 0x15u);
	ok = ok && tfa_rmw8(address, 0x85, 0x1u << 1, 1u << 1);
	ok = ok && tfa_rmw8(address, 0x88, 0x3u << 0, 2u);
	ok = ok && tfa_rmw8(address, 0x8f, 0x1u << 0, 0u);
	ok = ok && tfa_rmw8(address, 0xc4, 0x1u << 13, 0u);
	ok = ok && tfa_rmw8(address, 0xf8, 0x7u << 13, 3u << 13);
	hakios_tl("tfa: lmi TDM/I2S + tfa98xx.cnt trims written: %s\n", ok ? "written" : "FAILED");

	/* MANSCONF=1 (0x01 bit2), then SYSCTRL DCA=1 AMPE=1 PWDN=0 (0x0018) */
	ok = ok && tfa_rmw8(address, 0x01, 1u << 2, 1u << 2);
	ok = ok && tfa_rmw8(address, TFA_SYSCTRL, (1u << 4) | (1u << 3) | (1u << 0), (1u << 4) | (1u << 3));
	if (ok && tfa_read8(address, TFA_SYSCTRL, &sysctrl)) {
		hakios_tl("tfa: SYSCTRL reads back %#06x (DCA %u, AMPE %u, PWDN %u)\n", sysctrl,
		    (sysctrl >> 4) & 1, (sysctrl >> 3) & 1, sysctrl & 1);
	}
	tfa_dump_regs(address, "configured");
	tfa_report_locked("configured");
	return ok;
}

void
hakios_tfa_init(void)
{
	thread_t thread;

	bool parsed = PE_parse_boot_argn("tfa_probe", &tfa_probe_level, sizeof(tfa_probe_level));

	hakios_tl("tfa: init called, tfa_probe parsed=%d level=%u (%s)\n", (int)parsed, (unsigned)tfa_probe_level,
	    tfa_probe_level >= 4 ? "the enable line will be driven" : "read only, the enable line is left alone");
	if (!parsed || tfa_probe_level == 0) {
		return;
	}
	if (kernel_thread_start(tfa_probe_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
