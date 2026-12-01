/*
 * A one-page record of what the touch driver saw, readable after the fact.
 *
 * The screen is the only output when the kernel is in iOS, and it scrolls too
 * fast to photograph anything useful -- and the driver's own log lines cost the
 * CPU time the touch thread needs. So instead of logging every step, the driver
 * writes what it found into a page of memory that stays put, and the loader
 * prints it when control comes back.
 *
 * What goes in it is the minimum that says whether the FT3518 is reachable:
 *
 *   magic, then a small array of (label, value) pairs the driver fills in:
 *   the mode it was given, CNTFRQ, each pin's config and level before and after
 *   the driver touched it, the I2C ack of the two ID reads, the chip ID itself,
 *   the number of reports read, and the number of samples posted.
 *
 * Nothing here decides anything: the driver still gates on the exact chip ID.
 * This only records the answers so a failed bring-up can be told apart from a
 * silent one.
 */

#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>

#define LMI_TOUCH_RECORD_MAGIC   0x46543335u     /* "FT35" */

struct lmi_touch_record {
	uint32_t magic;
	uint32_t entries;
	struct {
		char     label[24];
		uint64_t value;
	} slot[40];
};

static struct lmi_touch_record lmi_touch_record_data __attribute__((aligned(4096)));

static struct lmi_touch_record *
record(void)
{
	static struct lmi_touch_record *rec;

	if (rec == NULL) {
		rec = &lmi_touch_record_data;
		rec->magic = LMI_TOUCH_RECORD_MAGIC;
		rec->entries = 0;
	}
	return rec;
}

/*
 * Note one value. Called from the driver; the labels are short on purpose so
 * that the whole page stays inside one, which the loader can hand over as-is.
 */
void
lmi_touch_note(const char *label, uint64_t value)
{
	struct lmi_touch_record *rec = record();
	uint32_t at = rec->entries;

	if (at >= sizeof(rec->slot) / sizeof(rec->slot[0])) {
		return;
	}
	strlcpy(rec->slot[at].label, label, sizeof(rec->slot[at].label));
	rec->slot[at].value = value;
	rec->entries = at + 1;
}

/* The page the driver filled, for anything that wants to read it back. */
uint32_t
lmi_touch_record_magic(void)
{
	return record()->magic;
}

uint32_t
lmi_touch_record_entries(void)
{
	return record()->entries;
}

const char *
lmi_touch_record_label(uint32_t i)
{
	return i < record()->entries ? record()->slot[i].label : NULL;
}

uint64_t
lmi_touch_record_value(uint32_t i)
{
	return i < record()->entries ? record()->slot[i].value : 0;
}
