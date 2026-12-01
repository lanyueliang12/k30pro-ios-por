/* lmi (Redmi K30 Pro Zoom Edition) — QCA6390 Wi-Fi rails.
 *
 * Seven rails, names from the SM8250 command database, voltages measured on
 * a lmipro device on 2026-11-12:
 *
 *   resource   rail            DT init-voltage     measured (regulator sysfs)
 *   ---------  --------------  ------------------  -------------------------
 *   smpa4      pm8150_s4       0x1b7740 = 1800 mV  1800000 uV  enabled
 *   smpa6      pm8150_s6       0x0927c0 =  600 mV   600000 uV  enabled
 *   smpf2      pm8009_s2       0x07d000 =  512 mV   512000 uV  enabled
 *   smpa5      pm8150_s5       0x1bd500 = 1824 mV  1824000 uV  enabled
 *   smpc8      pm8150a_s8      0x124f80 = 1200 mV  1200000 uV  enabled
 *   ldoa9      pcie vreg-1p8   0x124f80 = 1200 mV  (DT level only)
 *   ldoa5      pcie vreg-0p9   0x0d6d80 =  880 mV  (DT level only)
 *
 * The Mi 10 (umi) port votes 950/950/1900/1350 mV for smpa6/smpf2/smpa5/smpc8.
 * Those are umi's levels; this phone's device tree says otherwise, and the four
 * live regulators agree with this phone's tree, not with umi's.
 *
 * Voting rule, the same one umi's umi_rpmh_wifi_power() follows: ACTIVE votes
 * only, held until reset, no SLEEP/WAKE votes, no shared-rail disable. The
 * transaction itself is umi_rpmh_vreg_enable()'s — this file only supplies the
 * table and the order.
 */
#include <sys/lmi_wifi.h>
#include <sys/errno.h>
#include <libkern/libkern.h>

extern void hakios_tl(const char *, ...) __printflike(1, 2);

/* umi_rpmh.c: votes a whole table the way it votes its own. */
struct umi_rpmh_rail {
	const char *resource;
	unsigned    mv;
};
extern int umi_rpmh_vote_table(const struct umi_rpmh_rail *rails, unsigned count);

const struct lmi_rail lmi_wifi_rails[] = {
	{ "smpa4", 1800 },	/* vdd-wlan-io    */
	{ "smpa6",  600 },	/* vdd-wlan-aon   */
	{ "smpf2",  512 },	/* vdd-wlan-dig   (DT qcom,cmd_db_name = smpf2) */
	{ "smpa5", 1824 },	/* vdd-wlan-rfa1  */
	{ "smpc8", 1200 },	/* vdd-wlan-rfa2  */
	{ "ldoa9", 1200 },	/* pcie vreg-1p8  */
	{ "ldoa5",  880 },	/* pcie vreg-0p9  */
};

const unsigned lmi_wifi_rail_count =
    sizeof(lmi_wifi_rails) / sizeof(lmi_wifi_rails[0]);

/*
 * Vote every rail up in table order and report each one. The first failure stops
 * the walk: a rail that will not answer means the endpoint cannot be trusted to
 * come up, and continuing would power the chip with a hole in its supply.
 */
int
lmi_wifi_power_rails(void)
{
	int error;

	hakios_tl("lmi wifi: voting %u rails\n", lmi_wifi_rail_count);
	/*
	 * The table is handed to the RPMh client whole, so that it looks every
	 * resource up before the first write: a typo in one name fails the vote
	 * with nothing powered, rather than halfway through.
	 */
	error = umi_rpmh_vote_table((const struct umi_rpmh_rail *)lmi_wifi_rails,
	    lmi_wifi_rail_count);
	if (error) {
		hakios_tl("lmi wifi: rail vote failed errno %d\n", error);
	} else {
		hakios_tl("lmi wifi: all %u rails voted\n", lmi_wifi_rail_count);
	}
	return error;
}
