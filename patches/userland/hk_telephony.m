/*
 * hk_telephony: iOS's telephony side, answered from user space.
 *
 * Stock CommCenter cannot run on this port: it wants Apple's AppleBasebandPCI and AppleIPAppender, the
 * IOKit objects a real baseband driver publishes, and this port has neither (the K40 port's
 * hakios.alioth_baseband.cpp, which would publish them, is not written). The OnePlus 8 Pro port
 * (github.com/dekefake/hackios-op8pro, docs/research/modem-sdx55.md) took the other road: its own
 * daemon registers the mach services CommCenter would, answers CoreTelephony's XPC requests from what
 * the kernel knows, and iOS's status bar, Settings and Phone use it. This is that daemon here.
 *
 * usage: hk_telephony --list           print what the kernel says, then exit
 *        hk_telephony                  the daemon (a launchd job runs it)
 *
 * The kernel's half is kern.hakios.cell_state (drivers/modem/hakios.lmi_mdm.c): an opaque structure,
 * struct lmi_cell_state below. A field of 0xffffffff means "not known yet" -- NAS's registration and
 * signal are not asked of the modem yet -- and the daemon answers nothing rather than a wrong number.
 *
 * THE FIRST VERSION LOGS. What CoreTelephony asks for is not written down anywhere in the system image:
 * it is 384 requests across 31 protocols, and which of them the status bar, Settings' Cellular page and
 * the Phone app actually need is only known once they are seen. So every request is logged with its
 * selector and its arguments' types (hk_telephony_log=2 for all, 1 for the first of each), the known
 * ones are answered from the kernel's structure, and the rest are answered with the reply block's own
 * empty values -- which keeps the client waiting for nothing rather than crashing.
 */
#import <Foundation/Foundation.h>
#import <CoreTelephony/CTTelephonyNetworkInfo.h>
#import <CoreTelephony/CTCarrier.h>
#import <CoreTelephony/CTCellularData.h>
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <ifaddrs.h>
#include <mach/mach.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <notify.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/ioctl.h>

static void
hk_pid_name(pid_t pid, char *out, size_t cap)
{
	int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, pid };
	struct kinfo_proc kp;
	size_t len = sizeof(kp);
	out[0] = 0;
	if (pid > 0 && sysctl(mib, 4, &kp, &len, NULL, 0) == 0 && len > 0) {
		strlcpy(out, kp.kp_proc.p_comm, cap);
	}
}

static bool
hk_is_diag_proc(const char *pcomm)
{
	return pcomm != NULL && (strstr(pcomm, "imagent") != NULL ||
	    strstr(pcomm, "MobileSMS") != NULL ||
	    strstr(pcomm, "MobilePhone") != NULL);
}
#include <objc/runtime.h>
#include <objc/message.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

extern mach_port_t bootstrap_port;
extern kern_return_t bootstrap_look_up(mach_port_t bootstrap, const char *name, mach_port_t *service);

typedef void *xpc_object_t;
typedef void *xpc_connection_t;
extern const char _xpc_type_dictionary, _xpc_type_connection, _xpc_type_error, _xpc_type_data, _xpc_type_string;
extern const void *xpc_get_type(xpc_object_t);
extern bool xpc_dictionary_apply(xpc_object_t, bool (^)(const char *, xpc_object_t));
extern const void *_xpc_type_bool;
extern const void *_xpc_type_int64;
extern const void *_xpc_type_uint64;
extern uint64_t xpc_uint64_get_value(xpc_object_t);
extern bool xpc_bool_get_value(xpc_object_t);
extern int64_t xpc_int64_get_value(xpc_object_t);
extern xpc_connection_t xpc_connection_create_mach_service(const char *, dispatch_queue_t, uint64_t);
extern void xpc_connection_set_event_handler(xpc_connection_t, void (^)(xpc_object_t));
extern void xpc_connection_resume(xpc_connection_t);
extern void xpc_connection_send_message(xpc_connection_t, xpc_object_t);
extern pid_t xpc_connection_get_pid(xpc_connection_t);
extern char *xpc_copy_description(xpc_object_t);
extern xpc_object_t xpc_dictionary_create_reply(xpc_object_t);
extern xpc_object_t xpc_retain(xpc_object_t);
extern void xpc_release(xpc_object_t);
extern const char *xpc_dictionary_get_string(xpc_object_t, const char *key);
extern xpc_object_t xpc_dictionary_get_value(xpc_object_t, const char *key);
extern void xpc_dictionary_set_bool(xpc_object_t, const char *key, bool value);
extern void xpc_dictionary_set_int64(xpc_object_t, const char *key, int64_t value);
extern void xpc_dictionary_set_uint64(xpc_object_t, const char *key, uint64_t value);
extern uint64_t xpc_dictionary_get_uint64(xpc_object_t, const char *key);
extern xpc_object_t xpc_dictionary_create(const char * const *keys, const xpc_object_t *values, size_t count);
extern void xpc_dictionary_set_value(xpc_object_t, const char *key, xpc_object_t value);
extern xpc_object_t xpc_array_create(const xpc_object_t *objects, size_t count);
extern void xpc_array_append_value(xpc_object_t, xpc_object_t value);
extern void xpc_dictionary_set_string(xpc_object_t, const char *key, const char *value);
extern const void *xpc_dictionary_get_data(xpc_object_t, const char *key, size_t *length_out);
extern void xpc_dictionary_set_data(xpc_object_t, const char *key, const void *bytes, size_t length);
extern xpc_object_t xpc_uint64_create(uint64_t value);
extern bool xpc_dictionary_get_bool(xpc_object_t, const char *key);
extern int64_t xpc_dictionary_get_int64(xpc_object_t, const char *key);
extern const char *xpc_string_get_string_ptr(xpc_object_t);

extern CFStringRef const kCTRegistrationStatus;
extern CFStringRef const kCTRegistrationStatusRegisteredHome;
extern CFStringRef const kCTRegistrationStatusSearching;
extern CFStringRef const kCTRegistrationStatusNotRegistered;
extern CFStringRef const kCTRegistrationRadioAccessTechnology;
extern CFStringRef const kCTRegistrationRadioAccessTechnologyLTE;
extern CFStringRef const kCTRegistrationOperatorName;
extern CFStringRef const kCTRegistrationServiceProviderName;
extern CFStringRef const kCTRegistrationMobileCountryCode;
extern CFStringRef const kCTRegistrationMobileNetworkCode;
extern CFStringRef const kCTRegistrationDataActive;
extern CFStringRef const kCTRegistrationDataAttached;
extern CFStringRef const kCTRegistrationDataStatus;
extern CFStringRef const kCTRegistrationDataStatusAttachedAndActive;
extern CFStringRef const kCTRegistrationDataStatusUnattached;
extern CFStringRef const kCTCellularDataUsagePolicy;
extern CFStringRef const kCTCellularDataUsagePolicyAlwaysAllow;
extern CFStringRef const kCTCellularDataUsagePolicyDeny;
extern CFStringRef const kCTSIMSupportSIMStatus;
extern CFStringRef const kCTSIMSupportSIMStatusReady;
extern CFStringRef const kCTSIMSupportSIMStatusNotInserted;

/* ---- the kernel's half ------------------------------------------------------------------------- */

struct lmi_cell_state {
	uint32_t        version;
	uint32_t        size;
	uint32_t        modem_ready;
	uint32_t        registered;
	uint32_t        radio_tech;
	uint32_t        dbm;
	uint32_t        bars;
	uint32_t        sim_present;
	uint32_t        sim_ready;
	uint32_t        data_state;
	uint32_t        data_address;
	uint32_t        data_gateway;
	uint32_t        data_mtu;
	uint32_t        mcc, mnc;
	uint32_t        operator_len;
	char            operator[48];
	uint32_t        sms_pending;
	uint32_t        ims_data_state;
	uint32_t        ims_data_address;
	uint32_t        reserved[5];
};

#define CELL_UNKNOWN 0xffffffffu

static int log_level = 1;

static void
say(const char *format, ...) __attribute__((format(printf, 1, 2)));

static void
say(const char *format, ...)
{
	char line[512];
	va_list ap;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	printf("hk_telephony: %s\n", line);
}

static bool
cell_read(struct lmi_cell_state *out)
{
	size_t size = sizeof(*out);

	memset(out, 0, sizeof(*out));
	if (sysctlbyname("kern.hakios.cell_state", out, &size, NULL, 0) != 0) {
		return false;
	}
	return size >= 16 && out->version == 1;
}

/*
 * The user's cellular-data switch. iOS keeps it in the telephony settings;
 * here it is a preference of this daemon, defaulting to on so an existing
 * install behaves as before. Everything that used to answer "always true"
 * asks this instead, so Settings can turn data off and keep it off.
 */
#define HK_DATA_PREF_DOMAIN  "com.hakios.telephony"
#define HK_DATA_PREF_KEY     "CellularDataAllowed"
/*
 * Settings' own switch reads com.apple.TelephonySettings; writing the same
 * value there keeps the UI and the daemon from disagreeing.
 */
#define HK_AIRPLANE_KEY      "AirplaneMode"

static bool hk_airplane(void);
static void hk_set_airplane(bool on);

#define HK_DATA_UI_DOMAIN    "com.apple.TelephonySettings"
#define HK_DATA_UI_KEY       "CellularDataEnabled"
/* Bump when a stale stored value must be ignored once (the boot-time "false" bug). */
#define HK_DATA_PREF_EPOCH   "CellularDataEpoch"
#define HK_DATA_PREF_EPOCH_V 2

static bool
hk_data_allowed(void)
{
	Boolean present = false;
	/* a value written before this epoch came from the boot query, not the user */
	int epoch = 0;
	CFPropertyListRef stored = CFPreferencesCopyAppValue(CFSTR(HK_DATA_PREF_EPOCH), CFSTR(HK_DATA_PREF_DOMAIN));
	if (stored != NULL) {
		if (CFGetTypeID(stored) == CFNumberGetTypeID()) {
			CFNumberGetValue((CFNumberRef)stored, kCFNumberIntType, &epoch);
		}
		CFRelease(stored);
	}
	if (epoch < HK_DATA_PREF_EPOCH_V) {
		return true;
	}
	/* the UI's copy wins when it exists: Settings may have written it last */
	CFPropertyListRef ui = CFPreferencesCopyAppValue(CFSTR(HK_DATA_UI_KEY), CFSTR(HK_DATA_UI_DOMAIN));
	if (ui != NULL) {
		bool on = true;
		if (CFGetTypeID(ui) == CFBooleanGetTypeID()) {
			on = CFBooleanGetValue((CFBooleanRef)ui);
		} else if (CFGetTypeID(ui) == CFNumberGetTypeID()) {
			int n = 1;
			if (CFNumberGetValue((CFNumberRef)ui, kCFNumberIntType, &n)) on = n != 0;
		}
		CFRelease(ui);
		return on;
	}
	CFPropertyListRef value = CFPreferencesCopyAppValue(CFSTR(HK_DATA_PREF_KEY), CFSTR(HK_DATA_PREF_DOMAIN));

	if (value == NULL) {
		return true;
	}
	bool allowed = true;
	if (CFGetTypeID(value) == CFBooleanGetTypeID()) {
		allowed = CFBooleanGetValue((CFBooleanRef)value);
		present = true;
	} else if (CFGetTypeID(value) == CFNumberGetTypeID()) {
		int n = 1;
		if (CFNumberGetValue((CFNumberRef)value, kCFNumberIntType, &n)) {
			allowed = n != 0;
			present = true;
		}
	}
	CFRelease(value);
	if (!present) {
		return true;
	}
	return allowed;
}

static void hk_cellular_gate(bool allowed);
static void hku_data_session(bool on);
static void hk_modem_park(bool park);
static void en1_set_down(void);
static bool en1_set_up(void);
static void en1_request_dhcp(void);

static void
hk_data_set_allowed_from(bool allowed, const char *who)
{
	bool was = hk_data_allowed();
	CFPreferencesSetAppValue(CFSTR(HK_DATA_PREF_KEY),
	    allowed ? kCFBooleanTrue : kCFBooleanFalse, CFSTR(HK_DATA_PREF_DOMAIN));
	int epoch = HK_DATA_PREF_EPOCH_V;
	CFNumberRef e = CFNumberCreate(NULL, kCFNumberIntType, &epoch);
	if (e != NULL) {
		CFPreferencesSetAppValue(CFSTR(HK_DATA_PREF_EPOCH), e, CFSTR(HK_DATA_PREF_DOMAIN));
		CFRelease(e);
	}
	CFPreferencesAppSynchronize(CFSTR(HK_DATA_PREF_DOMAIN));
	CFPreferencesSetAppValue(CFSTR(HK_DATA_UI_KEY),
	    allowed ? kCFBooleanTrue : kCFBooleanFalse, CFSTR(HK_DATA_UI_DOMAIN));
	CFPreferencesAppSynchronize(CFSTR(HK_DATA_UI_DOMAIN));
	say("cellular data allowed -> %d (from %s)", allowed ? 1 : 0, who ? who : "?");
	/*
	 * The switch goes to the modem, not to a filter here: stopping the
	 * session makes the carrier stop carrying our traffic, which is what
	 * "cellular data off" means. The kernel starts it again on the way back.
	 */
	hku_data_session(allowed);
	if (was != allowed && allowed) {
		en1_set_up();
		en1_request_dhcp();
	}
}

/*
 * The cut that actually stops traffic: the kernel's cellular interface drops
 * every packet in both directions while this is 0 (bsd/dev/hakios.cell.c).
 */
/* The radio itself: 1 stops the modem and releases its link, 0 starts it. */
static void
hk_modem_park(bool park)
{
	int value = park ? 1 : 0;
	if (sysctlbyname("kern.hakios.modem_park", NULL, NULL, &value, sizeof(value)) == 0) {
		say("modem park -> %d", value);
	} else {
		say("modem park -> %d FAILED errno=%d", value, errno);
	}
}

/* The modem's own data session: 1 starts it, 0 tears the PDP down. */
static void
hku_data_session(bool on)
{
	int value = on ? 1 : 0;
	if (sysctlbyname("kern.hakios.data_session", NULL, NULL, &value, sizeof(value)) == 0) {
		say("data session -> %d (modem)", value);
	} else {
		say("data session -> %d FAILED errno=%d", value, errno);
	}
}

static void
hk_cellular_gate(bool allowed)
{
	int value = allowed ? 1 : 0;
	if (sysctlbyname("kern.hakios.cellular_data_enabled", NULL, NULL, &value, sizeof(value)) == 0) {
		say("cellular gate -> %d", value);
	} else {
		say("cellular gate -> %d FAILED errno=%d", value, errno);
	}
}

static void
hk_data_set_allowed(bool allowed)
{
	hk_data_set_allowed_from(allowed, "unspecified");
}

static bool
hk_airplane(void)
{
	CFPropertyListRef v = CFPreferencesCopyAppValue(CFSTR(HK_AIRPLANE_KEY), CFSTR(HK_DATA_PREF_DOMAIN));
	bool on = false;

	if (v != NULL) {
		if (CFGetTypeID(v) == CFBooleanGetTypeID()) {
			on = CFBooleanGetValue((CFBooleanRef)v);
		} else if (CFGetTypeID(v) == CFNumberGetTypeID()) {
			int n = 0;
			if (CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &n)) on = n != 0;
		}
		CFRelease(v);
	}
	return on;
}

static void
hk_set_airplane(bool on)
{
	if (hk_airplane() == on) {
		return;
	}
	CFPreferencesSetAppValue(CFSTR(HK_AIRPLANE_KEY), on ? kCFBooleanTrue : kCFBooleanFalse,
	    CFSTR(HK_DATA_PREF_DOMAIN));
	CFPreferencesAppSynchronize(CFSTR(HK_DATA_PREF_DOMAIN));
	say("airplane mode -> %d", on ? 1 : 0);
	/* airplane mode is the switch that really stops the radio */
	hk_modem_park(on);
	hk_cellular_gate(!on);
	notify_post("kCTAirplaneModeChangedNotification");
}

/*
 * The airplane-mode switch belongs to RadiosPreferences: iOS writes it in
 * com.apple.radios.plist and the real CommCenter is told through that same
 * preference (it registers for its notifications). No XPC request carrying
 * "airplane" ever arrives here, which is why the switch used to do nothing.
 * Reading the file is the same input the stock daemon reacts to.
 */
static void
hk_poll_airplane(void)
{
	static bool first = true;
	static bool last = false;
	static double last_complain = 0;
	NSDictionary *radios = [NSDictionary dictionaryWithContentsOfFile:
	    @"/private/var/mobile/Library/Preferences/com.apple.radios.plist"];
	id v = radios != nil ? (radios[@"AirplaneMode"] ?: radios[@"airplaneMode"]) : nil;

	if (v == nil) {
		double now = CFAbsoluteTimeGetCurrent();
		if (now - last_complain > 60.0) {
			last_complain = now;
			say("radios plist: no AirplaneMode (file=%s)", radios != nil ? "yes" : "no");
		}
		return;
	}
	bool on = [v respondsToSelector:@selector(boolValue)] ? [v boolValue] : false;
	if (first) {
		first = false;
		last = on;
		say("radios plist: airplane=%d", on ? 1 : 0);
		if (on != hk_airplane()) {
			hk_set_airplane(on);
		}
		return;
	}
	if (on != last) {
		last = on;
		say("radios plist: airplane -> %d", on ? 1 : 0);
		hk_set_airplane(on);
	}
}

struct lmi_voice_state {
	uint32_t        version;
	uint32_t        size;
	uint32_t        voice_ready;
	uint32_t        imsa_ready;
	uint32_t        ims_registered;
	uint32_t        volte_available;
	uint32_t        call_id;
	uint32_t        call_state;
	uint32_t        call_dir;
	uint32_t        call_type;
	uint32_t        end_cause;
	uint32_t        seq;
	uint32_t        number_len;
	char            number[32];
	uint32_t        reserved[4];
};

static bool
voice_read(struct lmi_voice_state *out)
{
	size_t size = sizeof(*out);

	memset(out, 0, sizeof(*out));
	if (sysctlbyname("kern.hakios.voice_state", out, &size, NULL, 0) != 0) {
		return false;
	}
	out->number[sizeof(out->number)-1] = 0;
	return size >= offsetof(struct lmi_voice_state, reserved) && out->version == 1;
}

#define LMI_SMS_MAX 4
struct lmi_sms_entry {
	uint32_t        id;
	uint32_t        storage;
	uint32_t        status;
	uint32_t        text_len;
	char            sender[32];
	char            timestamp[24];
	char            text[160];
};
struct lmi_sms_state {
	uint32_t        version;
	uint32_t        size;
	uint32_t        wms_ready;
	uint32_t        unread_count;
	uint32_t        total_received;
	uint32_t        last_send_res;
	uint32_t        last_send_ref;
	uint32_t        seq;
	uint32_t        count;
	struct lmi_sms_entry entries[LMI_SMS_MAX];
};

static bool
sms_read(struct lmi_sms_state *out)
{
	size_t size = sizeof(*out);

	memset(out, 0, sizeof(*out));
	if (sysctlbyname("kern.hakios.sms_state", out, &size, NULL, 0) != 0) {
		return false;
	}
	return size >= 36 && out->version == 1;
}

static bool
sysctl_send_cmd(const char *sysctl_name, const char *tag, const char *cmd)
{
	if (cmd == NULL || cmd[0] == 0) {
		return false;
	}
	int rc = sysctlbyname(sysctl_name, NULL, NULL, (void *)cmd, strlen(cmd) + 1);
	say("%s cmd \"%s\" -> %s (errno=%d)", tag, cmd, rc == 0 ? "ok" : "err", rc == 0 ? 0 : errno);
	return rc == 0;
}

static bool
voice_send_cmd(const char *cmd)
{
	return sysctl_send_cmd("kern.hakios.voice_cmd", "voice", cmd);
}

static bool
sms_send_cmd(const char *cmd)
{
	return sysctl_send_cmd("kern.hakios.sms_cmd", "sms", cmd);
}

static bool
voice_send_id_cmd(const char *verb, xpc_object_t msg)
{
	uint64_t cid = msg ? xpc_dictionary_get_uint64(msg, "kCTCallID") : 0;
	char cmd[32];

	if (cid != 0) {
		snprintf(cmd, sizeof(cmd), "%s:%llu", verb, (unsigned long long)cid);
	} else {
		snprintf(cmd, sizeof(cmd), "%s", verb);
	}
	return voice_send_cmd(cmd);
}

static bool
known(uint32_t v)
{
	return v != CELL_UNKNOWN;
}

/* ---- answering a reply block ------------------------------------------------------------------- */

/*
 * A request's last argument is a block whose signature is the client's, and it differs from request to
 * request: (BOOL), (id), (id, NSError *), (NSNumber *), ... So the block's own signature decides what
 * can be given: each of its parameters is filled with a zero of its type, except the ones a caller here
 * sets. A block is called through its own invoke pointer, which is the second word of its layout.
 */
typedef void (*block_invoke_t)(void *, ...);

struct block_layout {
	void           *isa;
	volatile int32_t flags;
	int32_t         reserved;
	void           *invoke;
	void           *descriptor;
};

static bool
is_block(id object)
{
	static Class block_class;

	if (block_class == Nil) {
		block_class = objc_getClass("NSBlock");
	}
	return block_class != Nil && object != nil && [object isKindOfClass:block_class];
}

/*
 * Call the block with `value` for its first parameter and zero for the rest. Returns false when the
 * object is not a block this can call (then nothing is called).
 */
typedef void (*hk_blk0)(void *);
typedef void (*hk_blk1)(void *, uintptr_t);
typedef void (*hk_blk2)(void *, uintptr_t, uintptr_t);
typedef void (*hk_blk3)(void *, uintptr_t, uintptr_t, uintptr_t);
typedef void (*hk_blk4)(void *, uintptr_t, uintptr_t, uintptr_t, uintptr_t);

static const char *
skip_objc_type(const char *p)
{
	if (*p == '^' || *p == 'r' || *p == 'n' || *p == 'N' || *p == 'o' || *p == 'O' || *p == 'R' || *p == 'V') {
		while (*p == '^' || *p == 'r' || *p == 'n' || *p == 'N' || *p == 'o' || *p == 'O' || *p == 'R' || *p == 'V') {
			p++;
		}
	}
	if (*p == '@') {
		p++;
		if (*p == '?') {
			p++;
		} else if (*p == '"') {
			p++;
			while (*p && *p != '"') p++;
			if (*p == '"') p++;
		}
	} else if (*p == '{' || *p == '(' || *p == '[') {
		char open = *p, close = (*p == '{' ? '}' : (*p == '(' ? ')' : ']'));
		int depth = 1;
		p++;
		while (*p && depth > 0) {
			if (*p == open) depth++;
			else if (*p == close) depth--;
			p++;
		}
	} else if (*p) {
		p++;
	}
	while (*p >= '0' && *p <= '9') p++;
	return p;
}

static bool
block_call(id object, id value)
{
	struct block_layout *block = (__bridge struct block_layout *)object;
	uintptr_t r[4] = { 0, 0, 0, 0 };

	if (!is_block(object) || block->invoke == NULL) {
		return false;
	}
	extern const char *_Block_signature(id block);
	const char *types = _Block_signature(object);

	if (types == NULL) {
		return false;
	}
	const char *p = skip_objc_type(types); /* skip return type */
	if (p[0] != '@') {
		return false;
	}
	p = skip_objc_type(p); /* skip @? block self */
	NSUInteger nargs = 0;
	const char *arg1_start = NULL;
	const char *arg1_end = NULL;

	while (*p && nargs < 4) {
		const char *s = p;
		p = skip_objc_type(p);
		if (nargs == 0) {
			arg1_start = s;
			arg1_end = p;
		}
		nargs++;
	}
	if (nargs >= 1 && value != nil && arg1_start != NULL) {
		bool err_only = false;
		if (nargs == 1 && arg1_end > arg1_start) {
			char a1[64] = "";
			size_t len = (size_t)(arg1_end - arg1_start);
			if (len >= sizeof(a1)) len = sizeof(a1) - 1;
			memcpy(a1, arg1_start, len);
			if (strstr(a1, "NSError")) {
				err_only = true;
			}
		}
		if (!err_only) {
			if (arg1_start[0] == '@' || arg1_start[0] == '#') {
				r[0] = (uintptr_t)(__bridge void *)value;
			} else if (arg1_start[0] == 'c' || arg1_start[0] == 'B') {
				r[0] = (uintptr_t)[value boolValue];
			} else {
				r[0] = (uintptr_t)[value longValue];
			}
		}
	}
	void *pblk = (__bridge void *)object;
	switch (nargs) {
	case 0: ((hk_blk0)block->invoke)(pblk); break;
	case 1: ((hk_blk1)block->invoke)(pblk, r[0]); break;
	case 2: ((hk_blk2)block->invoke)(pblk, r[0], r[1]); break;
	case 3: ((hk_blk3)block->invoke)(pblk, r[0], r[1], r[2]); break;
	case 4: ((hk_blk4)block->invoke)(pblk, r[0], r[1], r[2], r[3]); break;
	default: return false;
	}
	return true;
}

/* ---- the answers ------------------------------------------------------------------------------- */

static Protocol *g_ct_proto = nil;
static NSXPCInterface *g_ct_iface = nil;
static NSXPCInterface *g_ct_client_iface = nil;
static NSMutableArray<NSXPCConnection *> *g_ct_conns = nil;
static NSLock *g_ct_conns_lock = nil;

static void
hk_set_prop(id obj, const char *prop, id val)
{
	if (obj == nil || prop == NULL) {
		return;
	}
	@try {
		[obj setValue:val forKey:[NSString stringWithUTF8String:prop]];
	} @catch (__unused NSException *e) {
	}
}

static const char *
hk_known_carrier_name(uint32_t mcc, uint32_t mnc)
{
	if (mcc == 460) {
		switch (mnc) {
		case 0: case 2: case 4: case 7: case 8:
			return "中国移动";
		case 1: case 6: case 9:
			return "中国联通";
		case 3: case 5: case 11:
			return "中国电信";
		case 15:
			return "中国广电";
		default:
			break;
		}
	}
	return NULL;
}

static const char *
hk_carrier_bundle_id(uint32_t mcc, uint32_t mnc)
{
	if (mcc == 460) {
		switch (mnc) {
		case 0: case 2: case 4: case 7: case 8:
			return "com.apple.CMCC_cn";
		case 1: case 6: case 9:
			return "com.apple.Unicom_cn";
		case 3: case 5: case 11:
			return "com.apple.ChinaTelecom_cn";
		case 15:
			return "com.apple.CBN_cn";
		default:
			break;
		}
	}
	return "com.apple.Carrier";
}

static const char *
hk_iso_country_code(uint32_t mcc)
{
	switch (mcc) {
	case 460: return "cn";
	case 454: return "hk";
	case 455: return "mo";
	case 466: return "tw";
	case 310: case 311: case 312: case 313: case 314: case 315: case 316: return "us";
	case 440: case 441: return "jp";
	case 450: return "kr";
	case 234: case 235: return "gb";
	default: return NULL;
	}
}

static NSString *
hk_carrier_display_name(const struct lmi_cell_state *c, NSString *fallback)
{
	if (c != NULL && c->mcc != 0xffffffffu && c->mnc != 0xffffffffu) {
		const char *nm = hk_known_carrier_name(c->mcc, c->mnc);
		if (nm != NULL) return [NSString stringWithUTF8String:nm];
	}
	if (c != NULL && c->operator_len > 0 && c->operator[0] != 0) {
		NSString *op = [[NSString alloc] initWithBytes:c->operator
		    length:strnlen(c->operator, sizeof(c->operator))
		    encoding:NSUTF8StringEncoding];
		if (op.length > 0) return op;
	}
	return fallback;
}

static NSString *
hk_current_iso_country(const struct lmi_cell_state *c)
{
	struct lmi_cell_state local;
	if (c == NULL) {
		if (!cell_read(&local)) return @"";
		c = &local;
	}
	if (c->mcc != 0xffffffffu) {
		const char *iso = hk_iso_country_code(c->mcc);
		if (iso != NULL) return [NSString stringWithUTF8String:iso];
	}
	return @"";
}

static NSString *
hk_carrier_bundle_ns(const struct lmi_cell_state *c)
{
	if (c != NULL && c->mcc != 0xffffffffu && c->mnc != 0xffffffffu) {
		return [NSString stringWithUTF8String:hk_carrier_bundle_id(c->mcc, c->mnc)];
	}
	return @"com.apple.Carrier";
}

static id
hk_make_sub_ctx(const struct lmi_cell_state *c)
{
	Class cls = NSClassFromString(@"CTXPCServiceSubscriptionContext");
	id ctx = cls ? [[cls alloc] init] : nil;

	if (ctx == nil) {
		return nil;
	}
	hk_set_prop(ctx, "slotID", @(1));
	hk_set_prop(ctx, "uuid", [[NSUUID alloc] initWithUUIDString:@"00000001-0000-0000-0000-000000000001"]);
	hk_set_prop(ctx, "labelID", @"00000001-0000-0000-0000-000000000001");
	hk_set_prop(ctx, "label", hk_carrier_display_name(c, @"Primary"));
	hk_set_prop(ctx, "phoneNumber", @"+8613800000000");
	hk_set_prop(ctx, "isSimPresent", @(YES));
	hk_set_prop(ctx, "isSimGood", @(YES));
	hk_set_prop(ctx, "isSimReady", @(YES));
	hk_set_prop(ctx, "userDataPreferred", @(YES));
	hk_set_prop(ctx, "userDefaultVoice", @(YES));
	return ctx;
}

static NSMethodSignature *
hk_sig_from_proto(Protocol *proto, SEL sel)
{
	if (proto == NULL) {
		return nil;
	}
	struct objc_method_description d = protocol_getMethodDescription(proto, sel, YES, YES);
	if (d.types == NULL) {
		d = protocol_getMethodDescription(proto, sel, NO, YES);
	}
	if (d.types == NULL) {
		unsigned int pc = 0;
		Protocol * __unsafe_unretained *parents = protocol_copyProtocolList(proto, &pc);
		NSMethodSignature *res = nil;
		for (unsigned int i = 0; i < pc && res == nil; i++) {
			res = hk_sig_from_proto(parents[i], sel);
		}
		if (parents) free(parents);
		return res;
	}
	return [NSMethodSignature signatureWithObjCTypes:d.types];
}

@interface HKTelephonyAnswerer : NSObject
@property (nonatomic, assign) pid_t peerPid;
@property (nonatomic, assign) BOOL isDiag;
@end

@implementation HKTelephonyAnswerer

- (BOOL)respondsToSelector:(SEL)selector
{
	return YES;             /* (every request is answered: forwardInvocation: decides with what) */
}

- (NSMethodSignature *)methodSignatureForSelector:(SEL)selector
{
	NSMethodSignature *sig = hk_sig_from_proto(g_ct_proto, selector);
	if (sig != nil) {
		return sig;
	}
	const char *sn = sel_getName(selector);
	size_t colons = 0;
	for (const char *p = sn; *p; p++) {
		if (*p == ':') colons++;
	}
	if (colons == 1) return [NSMethodSignature signatureWithObjCTypes:"v@:@"];
	if (colons == 2) return [NSMethodSignature signatureWithObjCTypes:"v@:@@"];
	if (colons == 3) return [NSMethodSignature signatureWithObjCTypes:"v@:@@@"];
	return [NSMethodSignature signatureWithObjCTypes:"v@:"];
}

- (id)answerFor:(NSString *)name types:(const char *)types cell:(const struct lmi_cell_state *)c
{
	bool reg = (c->modem_ready != 0 && c->registered == 1);
	bool data_up = (reg && c->data_state == 1);
	(void)types;

	if ([name hasPrefix:@"getSubscriptionInfo"]) {
		Class infoCls = NSClassFromString(@"CTXPCServiceSubscriptionInfo");
		id info = infoCls ? [[infoCls alloc] init] : nil;
		id ctx = hk_make_sub_ctx(c);
		if (info && ctx) {
			hk_set_prop(info, "subscriptions", @[ctx]);
			hk_set_prop(info, "subscriptionsInUse", @[ctx]);
			hk_set_prop(info, "subscriptionsValid", @[ctx]);
			hk_set_prop(info, "allSubscriptions", @[ctx]);
		}
		return info;
	}
	if ([name hasPrefix:@"getActiveContexts"]) {
		Class ctxsCls = NSClassFromString(@"CTXPCContexts");
		id ctxs = ctxsCls ? [[ctxsCls alloc] init] : nil;
		id ctx = hk_make_sub_ctx(c);
		if (ctxs && ctx) {
			NSUUID *u = [ctx valueForKey:@"uuid"];
			hk_set_prop(ctxs, "subscriptions", @[ctx]);
			if (u) {
				hk_set_prop(ctxs, "dataPreferred", u);
				hk_set_prop(ctxs, "voicePreferred", u);
			}
		}
		return ctxs;
	}
	if ([name hasPrefix:@"getCurrentDataSubscriptionContext"] ||
	    [name hasPrefix:@"getPreferredDataSubscriptionContext"] ||
	    [name hasPrefix:@"getUserDefaultVoiceSubscriptionContext"]) {
		return hk_make_sub_ctx(c);
	}
	if ([name hasPrefix:@"getCurrentDataServiceDescriptor"]) {
		Class sdCls = NSClassFromString(@"CTServiceDescriptor");
		id ctx = hk_make_sub_ctx(c);
		SEL selDesc = sel_registerName("descriptorWithSubscriptionContext:");
		if (sdCls && ctx && [sdCls respondsToSelector:selDesc]) {
			return ((id (*)(id, SEL, id))objc_msgSend)(sdCls, selDesc, ctx);
		}
		id sd = sdCls ? [[sdCls alloc] init] : nil;
		if (sd) {
			hk_set_prop(sd, "domain", @(1));
			hk_set_prop(sd, "instance", @(1));
			hk_set_prop(sd, "identifier", @"00000001-0000-0000-0000-000000000001");
		}
		return sd;
	}
	if ([name hasPrefix:@"getDescriptorsForDomain"]) {
		Class scCls = NSClassFromString(@"CTServiceDescriptorContainer");
		Class sdCls = NSClassFromString(@"CTServiceDescriptor");
		id ctx = hk_make_sub_ctx(c);
		id sd = nil;
		SEL selDesc = sel_registerName("descriptorWithSubscriptionContext:");
		if (sdCls && ctx && [sdCls respondsToSelector:selDesc]) {
			sd = ((id (*)(id, SEL, id))objc_msgSend)(sdCls, selDesc, ctx);
		}
		id cont = scCls ? [[scCls alloc] init] : nil;
		if (cont && sd) {
			hk_set_prop(cont, "descriptors", @[sd]);
		}
		return cont;
	}
	if ([name hasPrefix:@"getSignalStrengthInfo"]) {
		Class sCls = NSClassFromString(@"CTSignalStrengthInfo");
		id ss = sCls ? [[sCls alloc] init] : nil;
		if (ss) {
			unsigned bars = (reg && known(c->bars)) ? (c->bars >= 5 ? 4 : c->bars) : 0;
			hk_set_prop(ss, "bars", @(bars));
			hk_set_prop(ss, "displayBars", @(bars));
			hk_set_prop(ss, "maxDisplayBars", @(4));
		}
		return ss;
	}
	/*
	 * Settings reads the cellular-data switch here, not through the XPC
	 * packet query. Without an answer it assumed "off" and could not turn
	 * data back on.
	 */
	if ([name hasPrefix:@"getCellularDataSettings"] || [name hasPrefix:@"cellularDataSettings"]) {
		Class cCls = NSClassFromString(@"CTCellularDataSettings");
		id cs = cCls ? [[cCls alloc] init] : nil;
		if (cs) {
			hk_set_prop(cs, "cellularDataEnabled", @(hk_data_allowed()));
			hk_set_prop(cs, "isCellularDataEnabled", @(hk_data_allowed()));
		}
		return cs ?: @{ @"cellularDataEnabled": @(hk_data_allowed()) };
	}
	if ([name hasPrefix:@"setCellularDataSettings"] || [name hasPrefix:@"setCellularDataEnabled"]) {
		return nil;
	}
	if ([name hasPrefix:@"getDataStatus"]) {
		Class dCls = NSClassFromString(@"CTDataStatus");
		id ds = dCls ? [[dCls alloc] init] : nil;
		if (ds) {
			hk_set_prop(ds, "attached", @(reg));
			hk_set_prop(ds, "dataPlanSignUpRequired", @(NO));
			hk_set_prop(ds, "cellularDataPossible", @(data_up && hk_data_allowed()));
			hk_set_prop(ds, "inHomeCountry", @(YES));
			hk_set_prop(ds, "roamAllowed", @(YES));
			hk_set_prop(ds, "indicator", @(data_up ? 7 : 0)); /* 7 = LTE/4G */
			hk_set_prop(ds, "radioTechnology", @(data_up ? 7 : 0));
			hk_set_prop(ds, "dataBearerTechnology", @(data_up ? 3 : 0));
		}
		return ds;
	}
	if ([name hasPrefix:@"copyRegistrationDisplayStatus"]) {
		Class rCls = NSClassFromString(@"CTRegistrationDisplayStatus");
		id rs = rCls ? [[rCls alloc] init] : nil;
		if (rs) {
			hk_set_prop(rs, "registrationDisplayStatus",
			    (__bridge id)(reg ? kCTRegistrationStatusRegisteredHome : kCTRegistrationStatusSearching));
			hk_set_prop(rs, "isRegistrationForcedHome", @(reg));
			hk_set_prop(rs, "isInHomeCountry", @(YES));
		}
		return rs;
	}
	if ([name hasPrefix:@"getSIMStatus"]) {
		return (__bridge id)(c->sim_present ? kCTSIMSupportSIMStatusReady : kCTSIMSupportSIMStatusNotInserted);
	}
	if ([name hasPrefix:@"getSimLabel"]) {
		return hk_carrier_display_name(c, @"Primary");
	}
	if ([name hasPrefix:@"getCurrentRat"]) {
		return (reg && c->radio_tech == 8) ? CTRadioAccessTechnologyLTE : nil;
	}
	if ([name hasPrefix:@"dataUsageForLastPeriods"]) {
		Class uCls = NSClassFromString(@"CTDeviceDataUsage");
		id u = uCls ? [[uCls alloc] init] : nil;
		if (u) {
			hk_set_prop(u, "periods", @[]);
		}
		return u;
	}
	if ([name hasPrefix:@"getLocalPolicies"]) {
		Class pCls = NSClassFromString(@"CTDataUsagePoliciesWrapper");
		id p = pCls ? [[pCls alloc] init] : nil;
		if (p) {
			hk_set_prop(p, "policies", @[]);
		}
		return p;
	}
	if ([name hasPrefix:@"getPublicSignalStrength"]) {
		Class mCls = NSClassFromString(@"CTSignalStrengthMeasurements");
		id ms = mCls ? [[mCls alloc] init] : nil;
		if (ms) {
			int rssi = (reg && known(c->dbm)) ? -(int)c->dbm : -75;
			hk_set_prop(ms, "rsrp", @(rssi));
			hk_set_prop(ms, "snr", @(15));
		}
		return ms;
	}
	if ([name hasPrefix:@"copyRegistrationStatus"]) {
		return (__bridge id)(reg ? kCTRegistrationStatusRegisteredHome : kCTRegistrationStatusSearching);
	}
	if ([name hasPrefix:@"copyBundleIdentifier"]) {
		return hk_carrier_bundle_ns(c);
	}
	if ([name containsString:@"OperatorName"] || [name containsString:@"operatorName"]) {
		if (!reg) return @"正在搜索";
		return hk_carrier_display_name(c, @"LTE");
	}
	if ([name containsString:@"MobileCountryCode"] || [name containsString:@"MobileSubscriberCountryCode"]) {
		return (reg && known(c->mcc)) ? [NSString stringWithFormat:@"%u", c->mcc] : @"";
	}
	if ([name containsString:@"MobileNetworkCode"] || [name containsString:@"MobileSubscriberNetworkCode"]) {
		return (reg && known(c->mnc)) ? [NSString stringWithFormat:@"%02u", c->mnc] : @"";
	}
	if ([name containsString:@"IsoCountryCode"] || [name containsString:@"ISOCountryCode"]) {
		return hk_current_iso_country(c);
	}
	if ([name containsString:@"Volte"] || [name containsString:@"VoLTE"] || [name containsString:@"IMSRegistered"]) {
		struct lmi_voice_state v;
		bool volte = voice_read(&v) && (v.ims_registered == 1 || v.volte_available == 1);
		return @(volte);
	}
	if ([name hasPrefix:@"getPhoneNumberWithCompletion"] || [name hasPrefix:@"getPhoneNumber"]) {
		Class pnInfo = NSClassFromString(@"CTPhoneNumberInfo");
		id info = pnInfo ? [[pnInfo alloc] init] : nil;
		if (info) {
			hk_set_prop(info, "isPresent", @(c->sim_present != 0));
			hk_set_prop(info, "isEditable", @(NO));
			hk_set_prop(info, "isRead", @(YES));
			hk_set_prop(info, "label", hk_carrier_display_name(c, @"Primary"));
			hk_set_prop(info, "number", @"+8613800000000");
			hk_set_prop(info, "displayPhoneNumber", @"+8613800000000");
		}
		return info;
	}
	if ([name hasPrefix:@"getSmsReadyState"]) {
		return @(c != NULL && c->modem_ready != 0);
	}
	if ([name hasPrefix:@"getSmscAddress"]) {
		return @"+8613800100500";
	}
	if ([name containsString:@"RegisteredForSMS"] || [name containsString:@"SupportsSMS"] || [name containsString:@"supportsSMS"]) {
		return @(YES);
	}
	if ([name containsString:@"CallingAvailable"] || [name containsString:@"VoiceAvailable"] || [name containsString:@"SupportsVoice"]) {
		return @(reg);
	}
	if ([name containsString:@"isTetheringEditingSupported"]) {
		return @NO;
	}
	if ([name containsString:@"PersonalHotspotModificationDisabled"]) {
		return @YES;
	}
	return nil;
}

- (void)forwardInvocation:(NSInvocation *)invocation
{
	NSString *name = NSStringFromSelector(invocation.selector);
	struct lmi_cell_state cell;
	bool have = cell_read(&cell);
	NSUInteger args = invocation.methodSignature.numberOfArguments;

	if (args > 2) {
		if ([name hasPrefix:@"setCellularDataEnabled"] || [name hasPrefix:@"setCellularDataSettings"]) {
		for (NSUInteger idx = 2; idx < args; idx++) {
			const char *atype = [invocation.methodSignature getArgumentTypeAtIndex:idx];
			if (atype != NULL && (atype[0] == 'B' || atype[0] == 'c')) {
				BOOL on = NO;
				[invocation getArgument:&on atIndex:idx];
				hk_data_set_allowed_from(on, "nsxpc-setter");
				break;
			}
		}
	}
	if ([name rangeOfString:@"ellular"].location != NSNotFound ||
	    [name rangeOfString:@"DataSetting"].location != NSNotFound) {
		static NSMutableSet *seen;
		static dispatch_once_t once;
		dispatch_once(&once, ^{ seen = [NSMutableSet new]; });
		if (![seen containsObject:name]) {
			[seen addObject:name];
			say("nsxpc sel %s args=%lu", name.UTF8String, (unsigned long)args);
		}
	}
	__unsafe_unretained id reply_blk = nil;
		for (NSUInteger idx = args; idx-- > 2;) {
			const char *atype = [invocation.methodSignature getArgumentTypeAtIndex:idx];
			__unsafe_unretained id cand = nil;
			if (atype != NULL && atype[0] == '@') {
				[invocation getArgument:&cand atIndex:idx];
				if (is_block(cand)) {
					reply_blk = cand;
					break;
				}
			}
		}
		if (reply_blk != nil) {
			extern const char *_Block_signature(id block);
			const char *btypes = _Block_signature(reply_blk);
			id value = nil;
			if (have) {
				if ([name hasPrefix:@"copyCarrierBundleValue"] && args >= 5) {
					const char *a3 = [invocation.methodSignature getArgumentTypeAtIndex:3];
					if (a3 != NULL && a3[0] == '@') {
						__unsafe_unretained id keyObj = nil;
						[invocation getArgument:&keyObj atIndex:3];
						NSString *key = nil;
						if ([keyObj isKindOfClass:[NSString class]]) {
							key = keyObj;
						} else if ([keyObj isKindOfClass:[NSArray class]] && [(NSArray *)keyObj count] > 0) {
							id lastKey = [(NSArray *)keyObj lastObject];
							if ([lastKey isKindOfClass:[NSString class]]) key = lastKey;
						}
						if ([key isEqualToString:@"CarrierName"]) {
							value = hk_carrier_display_name(&cell, @"Primary");
						} else if ([key isEqualToString:@"LTEConnectionShows4G"] ||
						    [key isEqualToString:@"Show4GSwitch"] ||
						    [key isEqualToString:@"AllowEDGEEditing"] ||
						    [key isEqualToString:@"SMSCapable"] ||
						    [key isEqualToString:@"SendTextMMSToShortCodeAsSMS"] ||
						    [key isEqualToString:@"ShowCallSettings"] ||
						    [key isEqualToString:@"AllowVoLTECalling"]) {
							value = @YES;
						} else if ([key isEqualToString:@"MMSCapable"]) {
							value = @NO;
						} else if ([key isEqualToString:@"ShortCodeNumberLength"]) {
							value = @(5);
						}
					}
				} else {
					value = [self answerFor:name types:btypes cell:&cell];
				}
			}

			NSString *logKey = [NSString stringWithFormat:@"%d:%@", self.peerPid, name];
			if ([name hasPrefix:@"copyCarrierBundleValue"] && args >= 5) {
				__unsafe_unretained id kArg = nil;
				[invocation getArgument:&kArg atIndex:3];
				say("nsxpc[%d] copyCarrierBundleValue key=%s -> %s", self.peerPid,
				    [[kArg description] UTF8String] ?: "?", value ? class_getName([value class]) : "nil");
			} else if (log_level >= 2 || self.isDiag || (log_level >= 1 && ![self seenBefore:logKey])) {
				say("nsxpc[%d] %s (reply=%s) -> %s", self.peerPid, name.UTF8String,
				    btypes ? btypes : "?", value ? class_getName([value class]) : "nil");
			}
			(void)block_call(reply_blk, value);
			return;
		}
	}
	if (log_level >= 2 || (log_level >= 1 && ![self seenBefore:name])) {
		char sigbuf[128] = "";
		for (NSUInteger i = 0; i < args && strlen(sigbuf) + 12 < sizeof(sigbuf); i++) {
			const char *t = [invocation.methodSignature getArgumentTypeAtIndex:i];
			snprintf(sigbuf + strlen(sigbuf), sizeof(sigbuf) - strlen(sigbuf), "%s%s", i ? "," : "", t ? t : "?");
		}
		say("nsxpc %s (no reply block, args=%s)", name.UTF8String, sigbuf);
	}
}

- (BOOL)seenBefore:(NSString *)name
{
	static NSMutableSet *seen;
	static dispatch_once_t once;

	dispatch_once(&once, ^{ seen = [NSMutableSet set]; });
	@synchronized (seen) {
		if ([seen containsObject:name]) {
			return YES;
		}
		[seen addObject:name];
		return NO;
	}
}

@end

@interface HKTelephonyListener : NSObject <NSXPCListenerDelegate>
@property (nonatomic, copy) NSString *name;
@end

@implementation HKTelephonyListener

- (BOOL)listener:(NSXPCListener *)listener shouldAcceptNewConnection:(NSXPCConnection *)connection
{
	HKTelephonyAnswerer *answerer = [HKTelephonyAnswerer new];

	char pcomm[32] = "";
	hk_pid_name(connection.processIdentifier, pcomm, sizeof(pcomm));
	answerer.peerPid = connection.processIdentifier;
	answerer.isDiag = hk_is_diag_proc(pcomm);
	say("nsxpc client on %s: pid %d (%s)", self.name.UTF8String ?: "(?)", connection.processIdentifier,
	    pcomm[0] ? pcomm : "?");
	connection.exportedObject = answerer;
	connection.exportedInterface = g_ct_iface ?: [NSXPCInterface interfaceWithProtocol:@protocol(NSObject)];
	if (g_ct_client_iface != nil) {
		connection.remoteObjectInterface = g_ct_client_iface;
		if (g_ct_conns_lock == nil) g_ct_conns_lock = [NSLock new];
		if (g_ct_conns == nil) g_ct_conns = [NSMutableArray new];
		[g_ct_conns_lock lock];
		[g_ct_conns addObject:connection];
		[g_ct_conns_lock unlock];
		__weak NSXPCConnection *wconn = connection;
		connection.invalidationHandler = ^{
			NSXPCConnection *strong = wconn;
			if (strong) {
				[g_ct_conns_lock lock];
				[g_ct_conns removeObjectIdenticalTo:strong];
				[g_ct_conns_lock unlock];
			}
		};
	}
	[connection resume];
	return YES;
}

@end

/* ---- TelephonyUtilities (callservicesd) XPC hosting -------------------------------------------- */

static NSXPCInterface *g_tu_cap_srv, *g_tu_cap_cli;
static NSXPCInterface *g_tu_prov_srv, *g_tu_prov_cli;
static NSXPCInterface *g_tu_cs_srv, *g_tu_cs_cli;
static NSXPCInterface *g_tu_na_srv, *g_tu_na_cli;
static NSXPCInterface *g_tu_cm_srv, *g_tu_cm_cli;
static NSMutableArray<NSXPCConnection *> *g_tu_cs_clients;
static NSLock *g_tu_lock;
static NSString *g_tu_active_upi;
static dispatch_queue_t g_calls;
static NSString *g_call_uuid;
static NSDate *g_call_started;
static NSDate *g_connected;
static uint32_t g_call_dir;
static char g_call_number[32];
static uint32_t g_last_end_cause;
static id g_current_call;

/* HK_RING_BEGIN */
/* The kernel exports one selected leg. State 6 is WAITING, not TU status 6. */
struct hk_ring {
	uint32_t cid, state, dir;
	bool woke;
	char number[32];
};
enum { HK_NEW=1, HK_END=2, HK_WAKE=4 };
static bool hk_ringing(const struct hk_ring *r)
{
	return r->dir == 2 && (r->state == 3 || r->state == 6);
}
static unsigned hk_reduce(struct hk_ring *r, uint32_t cid, uint32_t state,
    uint32_t dir, const char *number)
{
	unsigned flags = 0;
	if (r->state && (!state || (cid && r->cid && cid != r->cid) ||
	    (dir && r->dir && r->dir != dir))) {
		*r = (struct hk_ring){0};
		flags |= HK_END;
	}
	if (!state || state > 7 || (state == 7 && !r->state)) return flags;
	if (!r->state) flags |= HK_NEW;
	r->state = state;
	if (cid) r->cid = cid;
	if (dir) r->dir = dir;
	if (number && *number) {
		size_t len = strlen(number);
		if (len < sizeof(r->number)) memcpy(r->number, number, len + 1);
		else r->number[0] = 0;
	}
	if (hk_ringing(r) && !r->woke) {
		r->woke = true;
		flags |= HK_WAKE;
	}
	return flags;
}
/* HK_RING_END */
static struct hk_ring g_ring;

static void
hk_init_tu_ifaces(void)
{
	g_tu_lock = [NSLock new];
	g_calls = dispatch_queue_create("com.hakios.telephony.calls", DISPATCH_QUEUE_SERIAL);
	g_tu_cs_clients = [NSMutableArray array];
	dlopen("/System/Library/PrivateFrameworks/TelephonyUtilities.framework/TelephonyUtilities", RTLD_LAZY);
	Class capCli = NSClassFromString(@"TUCallCapabilitiesXPCClient");
	Class provCli = NSClassFromString(@"TUCallProviderManagerXPCClient");
	Class csIf = NSClassFromString(@"TUCallServicesInterface");
	Class naCli = NSClassFromString(@"TUNeighborhoodActivityConduitXPCClient");

	if (capCli) {
		SEL s1 = sel_registerName("callCapabilitiesServerXPCInterface");
		SEL s2 = sel_registerName("callCapabilitiesClientXPCInterface");
		if ([capCli respondsToSelector:s1]) g_tu_cap_srv = ((id (*)(id, SEL))objc_msgSend)(capCli, s1);
		if ([capCli respondsToSelector:s2]) g_tu_cap_cli = ((id (*)(id, SEL))objc_msgSend)(capCli, s2);
	}
	if (provCli) {
		SEL s1 = sel_registerName("callProviderManagerServerXPCInterface");
		SEL s2 = sel_registerName("callProviderManagerClientXPCInterface");
		if ([provCli respondsToSelector:s1]) g_tu_prov_srv = ((id (*)(id, SEL))objc_msgSend)(provCli, s1);
		if ([provCli respondsToSelector:s2]) g_tu_prov_cli = ((id (*)(id, SEL))objc_msgSend)(provCli, s2);
	}
	Class nsxpcCls = [NSXPCInterface class];
	if (g_tu_cs_srv == nil && [nsxpcCls respondsToSelector:sel_registerName("callServicesServerXPCInterface")]) {
		g_tu_cs_srv = ((id (*)(id, SEL))objc_msgSend)(nsxpcCls, sel_registerName("callServicesServerXPCInterface"));
	}
	if (g_tu_cs_cli == nil && [nsxpcCls respondsToSelector:sel_registerName("callServicesClientXPCInterface")]) {
		g_tu_cs_cli = ((id (*)(id, SEL))objc_msgSend)(nsxpcCls, sel_registerName("callServicesClientXPCInterface"));
	}
	if (g_tu_cs_srv == nil) {
		Protocol *pSrv = NSProtocolFromString(@"TUCallServicesXPCServer");
		if (pSrv != NULL) {
			g_tu_cs_srv = [NSXPCInterface interfaceWithProtocol:pSrv];
			Class cPC = NSClassFromString(@"TUProxyCall");
			Class cCall = NSClassFromString(@"TUCall");
			Class cDial = NSClassFromString(@"TUDialRequest");
			Class cAns = NSClassFromString(@"TUAnswerRequest");
			Class cRoute = NSClassFromString(@"TURoute");
			Class cCap = NSClassFromString(@"TUCallServicesClientCapabilities");
			Class cSS = NSClassFromString(@"TUCallScreenShareAttributes");
			NSMutableSet *callSet = [NSMutableSet setWithObjects:[NSArray class], [NSString class], nil];
			if (cPC) [callSet addObject:cPC];
			if (cCall) [callSet addObject:cCall];
			NSMutableSet *oneCall = [NSMutableSet set];
			if (cPC) [oneCall addObject:cPC];
			if (cCall) [oneCall addObject:cCall];
			[g_tu_cs_srv setClasses:callSet forSelector:sel_registerName("requestInitialState:") argumentIndex:0 ofReply:YES];
			if (cDial) [g_tu_cs_srv setClasses:[NSSet setWithObject:cDial] forSelector:sel_registerName("dialWithRequest:reply:") argumentIndex:0 ofReply:NO];
			if (cDial) [g_tu_cs_srv setClasses:[NSSet setWithObject:cDial] forSelector:sel_registerName("dialWithRequest:displayContext:") argumentIndex:0 ofReply:NO];
			if (oneCall.count) [g_tu_cs_srv setClasses:oneCall forSelector:sel_registerName("dialWithRequest:reply:") argumentIndex:0 ofReply:YES];
			[g_tu_cs_srv setClasses:callSet forSelector:sel_registerName("dialWithRequest:reply:") argumentIndex:1 ofReply:YES];
			[g_tu_cs_srv setClasses:callSet forSelector:sel_registerName("pullCallFromClientUsingHandoffActivityUserInfo:reply:") argumentIndex:1 ofReply:YES];
			if (cAns) [g_tu_cs_srv setClasses:[NSSet setWithObject:cAns] forSelector:sel_registerName("answerCallWithRequest:") argumentIndex:0 ofReply:NO];
			if (cCap) [g_tu_cs_srv setClasses:[NSSet setWithObject:cCap] forSelector:sel_registerName("setClientCapabilities:") argumentIndex:0 ofReply:NO];
			NSMutableSet *rtSet = [NSMutableSet setWithObjects:[NSDictionary class], [NSString class], nil];
			if (cRoute) [rtSet addObject:cRoute];
			[g_tu_cs_srv setClasses:rtSet forSelector:sel_registerName("localRoutesByUniqueIdentifier:") argumentIndex:0 ofReply:YES];
			[g_tu_cs_srv setClasses:rtSet forSelector:sel_registerName("pairedHostDeviceRoutesByUniqueIdentifier:") argumentIndex:0 ofReply:YES];
			if (cSS) {
				[g_tu_cs_srv setClasses:[NSSet setWithObject:cSS] forSelector:sel_registerName("setSharingScreen:attributes:forCallWithUniqueProxyIdentifier:") argumentIndex:1 ofReply:NO];
				[g_tu_cs_srv setClasses:[NSSet setWithObject:cSS] forSelector:sel_registerName("setScreenShareAttributesForCallWithUniqueProxyIdentifier:attributes:") argumentIndex:1 ofReply:NO];
			}
		}
	}
	if (g_tu_cs_cli == nil) {
		Protocol *pCli = NSProtocolFromString(@"TUCallServicesXPCClient");
		if (pCli != NULL) {
			g_tu_cs_cli = [NSXPCInterface interfaceWithProtocol:pCli];
			Class cPC = NSClassFromString(@"TUProxyCall");
			Class cCall = NSClassFromString(@"TUCall");
			NSMutableSet *callSet = [NSMutableSet setWithObjects:[NSArray class], [NSString class], nil];
			if (cPC) [callSet addObject:cPC];
			if (cCall) [callSet addObject:cCall];
			[g_tu_cs_cli setClasses:callSet forSelector:sel_registerName("handleCurrentCallsChanged:callDisconnected:") argumentIndex:0 ofReply:NO];
			if (cPC || cCall) {
				NSMutableSet *oneCall = [NSMutableSet set];
				if (cPC) [oneCall addObject:cPC];
				if (cCall) [oneCall addObject:cCall];
				[g_tu_cs_cli setClasses:oneCall forSelector:sel_registerName("handleCurrentCallsChanged:callDisconnected:") argumentIndex:1 ofReply:NO];
			}
		}
	}
	if (naCli) {
		SEL s1 = sel_registerName("neighborhoodActivityServerXPCInterface");
		SEL s2 = sel_registerName("neighborhoodActivityClientXPCInterface");
		if ([naCli respondsToSelector:s1]) g_tu_na_srv = ((id (*)(id, SEL))objc_msgSend)(naCli, s1);
		if ([naCli respondsToSelector:s2]) g_tu_na_cli = ((id (*)(id, SEL))objc_msgSend)(naCli, s2);
	}
	Class cmCli = NSClassFromString(@"TUConversationManagerXPCClient");
	if (cmCli) {
		SEL s1 = sel_registerName("conversationManagerServerXPCInterface");
		SEL s2 = sel_registerName("conversationManagerClientXPCInterface");
		if ([cmCli respondsToSelector:s1]) g_tu_cm_srv = ((id (*)(id, SEL))objc_msgSend)(cmCli, s1);
		if ([cmCli respondsToSelector:s2]) g_tu_cm_cli = ((id (*)(id, SEL))objc_msgSend)(cmCli, s2);
	}
	say("tu ifaces: cap=%d/%d prov=%d/%d cs=%d/%d na=%d/%d cm=%d/%d",
	    g_tu_cap_srv != nil, g_tu_cap_cli != nil,
	    g_tu_prov_srv != nil, g_tu_prov_cli != nil,
	    g_tu_cs_srv != nil, g_tu_cs_cli != nil,
	    g_tu_na_srv != nil, g_tu_na_cli != nil,
	    g_tu_cm_srv != nil, g_tu_cm_cli != nil);
}

static id
hk_tu_capabilities_state(void)
{
	Class stCls = NSClassFromString(@"TUCallCapabilitiesState");
	Class sidCls = NSClassFromString(@"TUSenderIdentityCapabilitiesState");
	Class ctCls = NSClassFromString(@"TUCTCapabilitiesState");
	id st = stCls ? [[stCls alloc] init] : nil;
	if (st == nil) return nil;

	struct lmi_cell_state c;
	struct lmi_voice_state v;
	bool have_c = cell_read(&c);
	bool reg = have_c && c.modem_ready != 0 && c.registered == 1;
	bool have_v = voice_read(&v);
	bool volte = have_v && (v.ims_registered == 1 || v.volte_available == 1);

	hk_set_prop(st, "supportsPrimaryCalling", @(YES));
	hk_set_prop(st, "supportsBasebandCalling", @(YES));
	hk_set_prop(st, "supportsCellularData", @(YES));
	hk_set_prop(st, "supportsDisplayingTelephonyCalls", @(YES));
	hk_set_prop(st, "ctCapabilitiesValid", @(YES));
	hk_set_prop(st, "emergencyCallbackModeEnabled", @(NO));
	hk_set_prop(st, "emergencyCallbackPossible", @(YES));

	NSUUID *sidUUID = [[NSUUID alloc] initWithUUIDString:@"00000001-0000-0000-0000-000000000001"];
	id cs = ctCls ? [[ctCls alloc] init] : nil;
	if (cs != nil) {
		hk_set_prop(cs, "supported", @(YES));
		hk_set_prop(cs, "enabled", @(YES));
		hk_set_prop(cs, "currentlyAvailable", @(reg));
		hk_set_prop(cs, "roamingSupported", @(YES));
		hk_set_prop(cs, "roamingEnabled", @(YES));
		hk_set_prop(cs, "emergencySupported", @(YES));
		hk_set_prop(cs, "emergencyCurrentlyAvailable", @(YES));
	}
	id vs = ctCls ? [[ctCls alloc] init] : nil;
	if (vs != nil) {
		hk_set_prop(vs, "supported", @(YES));
		hk_set_prop(vs, "enabled", @(volte));
		hk_set_prop(vs, "currentlyAvailable", @(volte));
	}
	id sid = sidCls ? [[sidCls alloc] init] : nil;
	if (sid != nil) {
		hk_set_prop(sid, "senderIdentityUUID", sidUUID);
		hk_set_prop(sid, "supportsSimultaneousVoiceAndData", @(YES));
		if (cs) hk_set_prop(sid, "csCallingCapabilitiesState", cs);
		if (vs) hk_set_prop(sid, "voLTECallingCapabilitiesState", vs);
		hk_set_prop(st, "senderIdentityCapabilitiesStateByUUID", @{ sidUUID: sid });
	}
	return st;
}

static id
hk_tu_telephony_provider(void)
{
	Class pCls = NSClassFromString(@"TUCallProvider");
	if (pCls == nil) return nil;
	SEL sTel = sel_registerName("telephonyProvider");
	if ([pCls respondsToSelector:sTel]) {
		id tp = ((id (*)(id, SEL))objc_msgSend)(pCls, sTel);
		if (tp != nil) return tp;
	}
	id tp = nil;
	SEL sInit = sel_registerName("initWithIdentifier:");
	if ([pCls instancesRespondToSelector:sInit]) {
		tp = ((id (*)(id, SEL, id))objc_msgSend)([pCls alloc], sInit, @"com.apple.coretelephony");
	} else {
		tp = [[pCls alloc] init];
		hk_set_prop(tp, "identifier", @"com.apple.coretelephony");
	}
	if (tp != nil) {
		hk_set_prop(tp, "localizedName", @"电话");
		hk_set_prop(tp, "bundleIdentifier", @"com.apple.mobilephone");
		hk_set_prop(tp, "supportsCurrentPlatform", @(YES));
		hk_set_prop(tp, "supportsAudioOnly", @(YES));
		hk_set_prop(tp, "supportsEmergency", @(YES));
		hk_set_prop(tp, "supportsVoicemail", @(YES));
		hk_set_prop(tp, "supportsRecents", @(YES));
		hk_set_prop(tp, "supportsRinging", @(YES));
		hk_set_prop(tp, "supportedHandleTypes", [NSSet setWithObject:@(2)]);
		hk_set_prop(tp, "maximumCallGroups", @(2));
		hk_set_prop(tp, "maximumCallsPerCallGroup", @(5));
	}
	return tp;
}

/*
 * (2026-12-11) The call screen asks which audio routes exist, by unique identifier, and every answer
 * used to be nil: forwardInvocation: calls a reply block with nil when the selector is not implemented.
 * With no route to show or pick, InCallService asked again -- 21 times in sat108 -- and the call screen
 * stopped updating the moment the call connected: the duration stayed at zero and its buttons never
 * became usable. A handset has two routes, the earpiece and the speaker; these are they.
 */
static NSString *const hk_route_receiver_uid = @"com.apple.telephonyutilities.callservicesdaemon.receiver";
static NSString *const hk_route_speaker_uid = @"com.apple.telephonyutilities.callservicesdaemon.speaker";

static id
hk_tu_route(NSString *uid, NSString *name, long long type, BOOL picked)
{
	Class rCls = NSClassFromString(@"TURoute");
	id route;

	if (rCls == nil) return nil;
	@try {
		route = [[rCls alloc] init];
	} @catch (__unused NSException *e) {
		return nil;
	}
	if (route == nil) return nil;
	hk_set_prop(route, "uniqueIdentifier", uid);
	hk_set_prop(route, "name", name);
	hk_set_prop(route, "type", @(type));
	hk_set_prop(route, "receiver", @(type == 1));
	hk_set_prop(route, "speaker", @(type == 2));
	hk_set_prop(route, "bluetooth", @(NO));
	hk_set_prop(route, "bluetoothLE", @(NO));
	hk_set_prop(route, "wiredHeadphones", @(NO));
	hk_set_prop(route, "wiredHeadset", @(NO));
	hk_set_prop(route, "carAudio", @(NO));
	hk_set_prop(route, "airTunes", @(NO));
	hk_set_prop(route, "hearingAid", @(NO));
	hk_set_prop(route, "pairedDevice", @(NO));
	hk_set_prop(route, "defaultRoute", @(type == 1));
	hk_set_prop(route, "currentlyPicked", @(picked));
	return route;
}

static NSDictionary *
hk_tu_local_routes(void)
{
	NSMutableDictionary *routes = [NSMutableDictionary dictionary];
	id rx = hk_tu_route(hk_route_receiver_uid, @"Receiver", 1, YES);
	id spk = hk_tu_route(hk_route_speaker_uid, @"Speaker", 2, NO);

	if (rx) routes[hk_route_receiver_uid] = rx;
	if (spk) routes[hk_route_speaker_uid] = spk;
	return routes;
}

static int
hk_qmi_state_to_tu_status(uint32_t qmi_state)
{
	switch (qmi_state) {
	case 1: return 3; /* ORIGINATION -> TUCallStatusSending (3) */
	case 2: return 3; /* ALERTING -> TUCallStatusSending (3) */
	case 3: return 4; /* INCOMING/SETUP -> TUCallStatusIncoming (4) */
	case 4: return 1; /* CONVERSATION -> TUCallStatusActive (1) */
	case 5: return 2; /* HOLD -> TUCallStatusHeld (2) */
	case 6: return 4; /* WAITING -> TUCallStatusIncoming (4) */
	case 7: return 5; /* DISCONNECTING -> TUCallStatusDisconnecting (5) */
	default: return 6; /* IDLE/END -> TUCallStatusDisconnected (6) */
	}
}

static id
hk_tu_proxy_call(NSString *upi, NSString *num, int tu_status, BOOL outgoing)
{
	Class pcCls = NSClassFromString(@"TUProxyCall");
	if (pcCls == nil) return nil;
	if (upi == nil || upi.length == 0) upi = [[NSUUID UUID] UUIDString];
	id call = nil;
	@try {
		SEL s1 = sel_registerName("initWithUniqueProxyIdentifier:endpointOnCurrentDevice:");
		SEL s2 = sel_registerName("initWithUniqueProxyIdentifier:");
		if ([pcCls instancesRespondToSelector:s1]) {
			call = ((id (*)(id, SEL, id, BOOL))objc_msgSend)([pcCls alloc], s1, upi, YES);
		} else if ([pcCls instancesRespondToSelector:s2]) {
			call = ((id (*)(id, SEL, id))objc_msgSend)([pcCls alloc], s2, upi);
		} else {
			call = [[pcCls alloc] init];
			hk_set_prop(call, "uniqueProxyIdentifier", upi);
		}
	} @catch (NSException *ex) {
		say("tu proxy call init ex: %s", ex.reason.UTF8String ?: "?");
		return nil;
	}
	if (call == nil) return nil;
	id tp = hk_tu_telephony_provider();
	if (tp) hk_set_prop(call, "provider", tp);
	hk_set_prop(call, "callStatus", @(tu_status));
	hk_set_prop(call, "hostedOnCurrentDevice", @(YES));
	hk_set_prop(call, "endpointOnCurrentDevice", @(YES));
	hk_set_prop(call, "outgoing", @(outgoing));
	hk_set_prop(call, "wantsHoldMusic", @(NO));
	/* All snapshots of this leg, including late XPC replies, share identity and time. */
	if (!g_call_uuid) g_call_uuid = [NSUUID UUID].UUIDString;
	if (!g_call_started) g_call_started = [NSDate date];
	if (outgoing && !g_call_dir) g_call_dir = 1;
	if (!outgoing && !g_call_dir) g_call_dir = 2;
	if (num && num.length > 0 && !g_call_number[0]) {
		const char *ns = num.UTF8String;
		if (ns && strlen(ns) < sizeof(g_call_number))
			strlcpy(g_call_number, ns, sizeof(g_call_number));
	}
	hk_set_prop(call, "callUUID", g_call_uuid);
	if (tu_status == 1 && !g_connected) g_connected = [NSDate date];
	if (g_connected && (tu_status == 1 || tu_status == 2))
		hk_set_prop(call, "dateConnected", g_connected);
	NSUUID *sidUUID = [[NSUUID alloc] initWithUUIDString:@"00000001-0000-0000-0000-000000000001"];
	hk_set_prop(call, "localSenderIdentityUUID", sidUUID);
	if (num != nil && num.length > 0) {
		Class hCls = NSClassFromString(@"TUHandle");
		id h = nil;
		SEL sh = sel_registerName("initWithType:value:");
		if (hCls && [hCls instancesRespondToSelector:sh]) {
			h = ((id (*)(id, SEL, NSInteger, id))objc_msgSend)([hCls alloc], sh, 2, num);
		} else if (hCls) {
			h = [[hCls alloc] init];
			hk_set_prop(h, "type", @(2));
			hk_set_prop(h, "value", num);
		}
		/* Populate handle/destination/displayContext for BOTH incoming and outgoing active legs. */
		if (tu_status < 5) {
			/* Prefer the platform phone-number factory over an unnormalised handle. */
			SEL norm = sel_registerName("normalizedPhoneNumberHandleForValue:isoCountryCode:");
			@try {
				if ([hCls respondsToSelector:norm]) {
					NSString *iso = hk_current_iso_country(NULL);
					id canonical = ((id (*)(id, SEL, id, id))objc_msgSend)(hCls, norm, num, iso.length ? iso : nil);
					if ([canonical isKindOfClass:hCls] && [[canonical valueForKey:@"value"] length]) h = canonical;
				}
			} @catch (NSException *ex) { say("ring163 normalize: %s", ex.name.UTF8String); }
			if (h) {
				@try {
					if (![[h valueForKey:@"normalizedValue"] length]) hk_set_prop(h, "normalizedValue", num);
				} @catch (__unused NSException *ex) { }
			}
			NSString *callIso = hk_current_iso_country(NULL);
			if (callIso.length && [call respondsToSelector:sel_registerName("setIsoCountryCode:")]) hk_set_prop(call, "isoCountryCode", callIso);
			if (h) hk_set_prop(call, "handle", h);
			if ([call respondsToSelector:sel_registerName("setDestinationID:")]) hk_set_prop(call, "destinationID", num);
			/* Label for the native UI when the network supplied digits but no name.
			 * Never replace an existing caller name or use the local line identity. */
			@try {
				BOOL writable = [call respondsToSelector:sel_registerName("setCallerNameFromNetwork:")];
				BOOL readable = [call respondsToSelector:sel_registerName("callerNameFromNetwork")];
				NSString *digits = [num hasPrefix:@"+"] ? [num substringFromIndex:1] : num;
				BOOL valid = digits.length > 0 && digits.length <= 31 &&
				    [digits rangeOfCharacterFromSet:[[NSCharacterSet characterSetWithCharactersInString:@"0123456789"] invertedSet]].location == NSNotFound;
				if (valid && writable && readable && ![[call valueForKey:@"callerNameFromNetwork"] length])
					hk_set_prop(call, "callerNameFromNetwork", num);
				BOOL matches = readable && [num isEqual:[call valueForKey:@"callerNameFromNetwork"]];
				say("ring170 caller valid=%d setter=%d getter=%d match=%d", valid, writable, readable, matches);
				Class dc = NSClassFromString(@"TUMutableCallDisplayContext");
				if (valid && dc && [call respondsToSelector:sel_registerName("setDisplayContext:")]) {
					id prior = [call valueForKey:@"displayContext"];
					id context = [prior respondsToSelector:@selector(mutableCopyWithZone:)] ? [prior mutableCopy] : (prior ? nil : [dc new]);
					/* name can be a derived 'Unknown' even when contactName is nil. */
					for (NSString *key in @[@"contactName", @"name"]) {
						SEL setter = NSSelectorFromString([key isEqual:@"contactName"] ? @"setContactName:" : @"setName:");
						objc_property_t prop = context ? class_getProperty([context class], key.UTF8String) : NULL;
						const char *attr = prop ? property_getAttributes(prop) : NULL;
						BOOL stringType = attr && strstr(attr, "\"NSString\"");
						BOOL canSet = [context respondsToSelector:setter];
						id label = [context respondsToSelector:NSSelectorFromString(key)] ? [context valueForKey:key] : nil;
						BOOL empty = !label || ([label isKindOfClass:NSString.class] &&
						    (![label length] || [@[@"unknown", @"unknown caller", @"未知", @"未知号码"] containsObject:[label lowercaseString]]));
						if (empty && canSet && stringType) hk_set_prop(context, key.UTF8String, num);
						say("ring172 field=%s string=%d set=%d empty=%d match=%d", key.UTF8String, stringType, canSet, empty,
						    [context respondsToSelector:NSSelectorFromString(key)] && [num isEqual:[context valueForKey:key]]);
					}
					if (context) hk_set_prop(call, "displayContext", context);
				}
				id attached = [call respondsToSelector:sel_registerName("displayContext")] ? [call valueForKey:@"displayContext"] : nil;
				say("ring172 context out=%d class=%d setter=%d attached=%d", outgoing, dc != Nil, [call respondsToSelector:sel_registerName("setDisplayContext:")], attached != nil);
			} @catch (NSException *ex) { say("ring170 caller exception=%s", ex.name.UTF8String); }
			/* Only use the collection type declared by this OS version. */
			objc_property_t p = class_getProperty([call class], "remoteParticipantHandles");
			const char *attrs = p ? property_getAttributes(p) : NULL;
			if (h && attrs && [call respondsToSelector:sel_registerName("setRemoteParticipantHandles:")]) {
				if (strstr(attrs, "\"NSSet\"")) hk_set_prop(call, "remoteParticipantHandles", [NSSet setWithObject:h]);
				else if (strstr(attrs, "\"NSArray\"")) hk_set_prop(call, "remoteParticipantHandles", @[h]);
			}
			@try {
				id stored = [call valueForKey:@"handle"];
				BOOL dest = [call respondsToSelector:sel_registerName("destinationID")] && [[call valueForKey:@"destinationID"] length];
				say("ring163 model handle=%d dest=%d normalized=%d", [[stored valueForKey:@"value"] length] > 0,
				    dest, [[stored valueForKey:@"normalizedValue"] length] > 0);
			} @catch (NSException *ex) { say("ring163 readback: %s", ex.name.UTF8String); }
		} else if (h) hk_set_prop(call, "handle", h);
	}
	return call;
}

static void
hk_extract_dial_number(id req, char *out, size_t out_sz)
{
	out[0] = 0;
	if (req == nil) return;
	NSString *raw = nil;
	@try {
		id h = [req valueForKey:@"handle"];
		if (h != nil) raw = [h valueForKey:@"value"];
		if (raw == nil || raw.length == 0) raw = [req valueForKey:@"destinationID"];
	} @catch (__unused NSException *e) {
	}
	if (![raw isKindOfClass:[NSString class]] || raw.length == 0) return;
	const char *s = raw.UTF8String;
	if (s == NULL) return;
	if (strncasecmp(s, "tel:", 4) == 0) s += 4;
	size_t k = 0;
	for (size_t i = 0; s[i] != 0 && k + 1 < out_sz; i++) {
		char ch = s[i];
		if ((ch >= '0' && ch <= '9') || ch == '+' || ch == '*' || ch == '#') {
			out[k++] = ch;
		}
	}
	out[k] = 0;
}

static void
hk_send_calls(NSXPCConnection *c, NSArray *calls, id disc, const char *why)
{
	pid_t pid = c.processIdentifier;
	SEL sel = sel_registerName("handleCurrentCallsChanged:callDisconnected:");
	@try {
		id proxy = [c remoteObjectProxyWithErrorHandler:^(NSError *err) {
			say("ring163 XPC error pid=%d code=%ld", pid, (long)err.code);
		}];
		if (![proxy respondsToSelector:sel]) { say("ring163 no callback pid=%d", pid); return; }
		((void (*)(id, SEL, id, id))objc_msgSend)(proxy, sel, calls, disc);
		say("ring163 %s queued pid=%d count=%lu", why, pid, (unsigned long)calls.count);
	} @catch (NSException *ex) { say("ring163 send pid=%d %s", pid, ex.name.UTF8String); }
}

static void
hk_tu_notify_calls(NSArray *calls, id disc)
{
	[g_tu_lock lock];
	NSArray *conns = [g_tu_cs_clients copy];
	[g_tu_lock unlock];
	for (NSXPCConnection *c in conns) hk_send_calls(c, calls, disc, "push");
}

/* g_calls owns all call state. Never wait for application launch on that queue. */
static void hk_wake_incoming(uint32_t cid)
{
	dispatch_async(dispatch_get_main_queue(), ^{
		struct lmi_voice_state v;
		if (!voice_read(&v) || v.call_id != cid || v.call_dir != 2 || (v.call_state != 3 && v.call_state != 6)) return;
		@try {
			if (!NSClassFromString(@"LSApplicationWorkspace"))
				dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_LAZY);
			Class cls = NSClassFromString(@"LSApplicationWorkspace");
			SEL get = sel_registerName("defaultWorkspace"), open = sel_registerName("openApplicationWithBundleID:");
			id ws = [cls respondsToSelector:get] ? ((id (*)(id, SEL))objc_msgSend)(cls, get) : nil;
			BOOL ok = [ws respondsToSelector:open] && ((BOOL (*)(id, SEL, id))objc_msgSend)(ws, open, @"com.apple.InCallService");
			say("ring163 wake supported=%d accepted=%d", [ws respondsToSelector:open], ok);
		} @catch (NSException *ex) { say("ring163 wake: %s", ex.name.UTF8String); }
	});
}

static NSString *hk_peer_number(void)
{
	return g_ring.number[0] ? [NSString stringWithUTF8String:g_ring.number] : nil;
}
static void
hk_ch_set(id obj, NSString *key, id val)
{
	if (!obj || !key || key.length == 0) return;
	NSString *cap = [NSString stringWithFormat:@"set%@%@:",
	    [[key substringToIndex:1] uppercaseString],
	    [key substringFromIndex:1]];
	SEL sel = NSSelectorFromString(cap);
	if ([obj respondsToSelector:sel]) {
		@try {
			[obj setValue:val forKey:key];
		} @catch (NSException *ex) {
			say("callhist: set %s ex=%s", key.UTF8String, ex.name.UTF8String ?: "?");
		}
	}
}

static uint32_t
hk_ch_u32_sym(void *h, const char *name, uint32_t fallback)
{
	if (!h || !name) return fallback;
	void *sym = dlsym(h, name);
	return sym ? *(uint32_t *)sym : fallback;
}

static id
hk_ch_obj_sym(void *h, const char *name, id fallback)
{
	if (!h || !name) return fallback;
	void *sym = dlsym(h, name);
	if (!sym) return fallback;
	id obj = *(__unsafe_unretained id *)sym;
	return obj ? obj : fallback;
}

static void
hk_record_call_history(NSString *uuid, NSString *num, uint32_t dir,
    NSDate *started, NSDate *connected, uint32_t end_cause)
{
	if (!started) return;
	if ((!num || num.length == 0) && !connected) return;
	double dur = connected ? [[NSDate date] timeIntervalSinceDate:connected] : 0.0;
	if (dur < 0.0) dur = 0.0;
	BOOL is_out = (dir == 1);
	BOOL answered = (connected != nil);
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		@autoreleasepool {
			void *ch = dlopen("/System/Library/PrivateFrameworks/CallHistory.framework/CallHistory", RTLD_LAZY);
			if (!ch) {
				say("callhist: dlopen failed: %s", dlerror() ?: "?");
				return;
			}
			Class mgrCls = NSClassFromString(@"CHManager");
			Class recCls = NSClassFromString(@"CHRecentCall");
			Class hCls = NSClassFromString(@"CHHandle");
			if (!mgrCls || !recCls) {
				say("callhist: missing classes mgr=%d rec=%d", mgrCls != Nil, recCls != Nil);
				return;
			}
			BOOL db_exists = [[NSFileManager defaultManager]
			    fileExistsAtPath:@"/private/var/mobile/Library/CallHistoryDB/CallHistory.storedata"];
			@try {
				uint32_t st_out_ok = hk_ch_u32_sym(ch, "kCHCallStatusConnectedOutgoing", 16);
				uint32_t st_cancel = hk_ch_u32_sym(ch, "kCHCallStatusCancelled", 4);
				uint32_t st_in_ok  = hk_ch_u32_sym(ch, "kCHCallStatusConnectedIncoming", 2);
				uint32_t st_missed = hk_ch_u32_sym(ch, "kCHCallStatusMissed", 8);
				uint32_t call_type = hk_ch_u32_sym(ch, "kCHCallTypeNormal", 1);
				uint32_t call_cat  = hk_ch_u32_sym(ch, "kCHCallCategoryAudio", 1);
				id sp = hk_ch_obj_sym(ch, "kCHServiceProviderTelephony", @"com.apple.Telephony");
				uint32_t status = is_out ? (answered ? st_out_ok : st_cancel)
				                         : (answered ? st_in_ok  : st_missed);

				id rec = [[recCls alloc] init];
				hk_ch_set(rec, @"uniqueId", uuid ?: [[NSUUID UUID] UUIDString]);
				hk_ch_set(rec, @"date", started);
				hk_ch_set(rec, @"duration", @(dur));
				hk_ch_set(rec, @"mobileOriginated", @(is_out));
				hk_ch_set(rec, @"answered", @(answered));
				hk_ch_set(rec, @"read", @(is_out || answered));
				hk_ch_set(rec, @"callStatus", @(status));
				hk_ch_set(rec, @"callType", @(call_type));
				hk_ch_set(rec, @"callCategory", @(call_cat));
				hk_ch_set(rec, @"mediaType", @(1));
				hk_ch_set(rec, @"ttyType", @(0));
				hk_ch_set(rec, @"handleType", @(2));
				NSString *chIso = hk_current_iso_country(NULL);
				if (chIso.length) hk_ch_set(rec, @"isoCountryCode", chIso);
				hk_ch_set(rec, @"serviceProvider", sp);
				hk_ch_set(rec, @"disconnectedCause", @(end_cause));
				NSUUID *sidUUID = [[NSUUID alloc] initWithUUIDString:@"00000001-0000-0000-0000-000000000001"];
				hk_ch_set(rec, @"localParticipantUUID", sidUUID);
				if (is_out) hk_ch_set(rec, @"outgoingLocalParticipantUUID", sidUUID);
				if (num && num.length > 0) {
					hk_ch_set(rec, @"callerId", num);
					hk_ch_set(rec, @"callerIdAvailability", @(0));
					if (hCls) {
						id chh = nil;
						SEL sh = sel_registerName("initWithType:value:");
						if ([hCls instancesRespondToSelector:sh])
							chh = ((id (*)(id, SEL, NSInteger, id))objc_msgSend)([hCls alloc], sh, 2, num);
						if (chh) {
							hk_ch_set(chh, @"normalizedValue", num);
							objc_property_t p = class_getProperty(recCls, "remoteParticipantHandles");
							const char *attr = p ? property_getAttributes(p) : NULL;
							if (attr && strstr(attr, "\"NSSet\""))
								hk_ch_set(rec, @"remoteParticipantHandles", [NSSet setWithObject:chh]);
							else if (attr && strstr(attr, "\"NSArray\""))
								hk_ch_set(rec, @"remoteParticipantHandles", @[chh]);
						}
					}
				}

				id mgr = [[mgrCls alloc] init];
				SEL selAdd = sel_registerName("addToCallHistory:");
				SEL selAddMany = sel_registerName("addMultipleCallsToCallHistory:");
				const char *used = "none";
				if ([mgr respondsToSelector:selAdd]) {
					((void (*)(id, SEL, id))objc_msgSend)(mgr, selAdd, rec);
					used = "addToCallHistory:";
				} else if ([mgr respondsToSelector:selAddMany]) {
					((void (*)(id, SEL, id))objc_msgSend)(mgr, selAddMany, @[rec]);
					used = "addMultipleCallsToCallHistory:";
				} else {
					unsigned mc = 0;
					Method *ms = class_copyMethodList(mgrCls, &mc);
					for (unsigned i = 0; i < mc; i++) {
						const char *mn = sel_getName(method_getName(ms[i]));
						if (mn && (strstr(mn, "add") || strstr(mn, "Add") || strstr(mn, "History")))
							say("callhist: mgr method %s", mn);
					}
					free(ms);
				}
				NSUInteger cnt = 0;
				SEL selRecs = sel_registerName("recentCalls");
				if ([mgr respondsToSelector:selRecs]) {
					id arr = ((id (*)(id, SEL))objc_msgSend)(mgr, selRecs);
					if ([arr respondsToSelector:@selector(count)]) cnt = [arr count];
				}
				say("callhist: saved method=%s uid=%u db=%d dir=%u ans=%d dur=%.1f hasNum=%d st=%u type=%u cat=%u sp=%s cnt=%lu",
				    used, (unsigned)geteuid(), db_exists, dir, answered, dur,
				    (num && num.length > 0), status, call_type, call_cat,
				    [sp isKindOfClass:NSString.class] ? [sp UTF8String] : "?", (unsigned long)cnt);
			} @catch (NSException *ex) {
				say("callhist: ex=%s reason=%s", ex.name.UTF8String ?: "?", ex.reason.UTF8String ?: "?");
			}
		}
	});
}

static void hk_end_leg(void)
{
	NSString *num = hk_peer_number();
	if ((!num || num.length == 0) && g_call_number[0])
		num = [NSString stringWithUTF8String:g_call_number];
	uint32_t dir = g_ring.dir ? g_ring.dir : g_call_dir;
	BOOL had_upi = (g_tu_active_upi != nil);
	NSString *uuid = g_call_uuid;
	NSDate *started = g_call_started;
	NSDate *connected = g_connected;
	uint32_t end_cause = g_last_end_cause;
	id disc = had_upi ? hk_tu_proxy_call(g_tu_active_upi, num, 6, dir != 2) : nil;
	g_tu_active_upi = nil;
	g_call_uuid = nil;
	g_call_started = nil;
	g_current_call = nil;
	g_connected = nil;
	g_call_dir = 0;
	g_call_number[0] = 0;
	g_last_end_cause = 0;
	g_ring = (struct hk_ring){0};
	if (disc) hk_tu_notify_calls(@[], disc);
	if (had_upi) hk_record_call_history(uuid, num, dir, started, connected, end_cause);
}
static void hk_sync_leg(const struct lmi_voice_state *v)
{
	struct hk_ring next = g_ring;
	unsigned flags = hk_reduce(&next, v->call_id, v->call_state, v->call_dir, v->number);
	if (flags & HK_END) {
		g_last_end_cause = v->end_cause;
		hk_end_leg();
	}
	g_ring = next;
	if (!next.state) return;
	if (next.dir) g_call_dir = next.dir;
	if (next.number[0]) strlcpy(g_call_number, next.number, sizeof(g_call_number));
	if (flags & HK_NEW) g_tu_active_upi = [NSUUID UUID].UUIDString;
	g_current_call = hk_tu_proxy_call(g_tu_active_upi, hk_peer_number(), hk_qmi_state_to_tu_status(next.state), next.dir != 2);
	if (g_current_call) hk_tu_notify_calls(@[g_current_call], nil);
	if (flags & HK_WAKE) {
		hk_wake_incoming(next.cid);
		/* A pre-launched client can resume without opening a second connection. */
		NSString *token = g_tu_active_upi;
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), g_calls, ^{
			struct lmi_voice_state now;
			if (![token isEqual:g_tu_active_upi] || !g_current_call || !hk_ringing(&g_ring) ||
			    !voice_read(&now) || now.call_id != g_ring.cid || now.call_dir != 2 ||
			    (now.call_state != 3 && now.call_state != 6)) return;
			[g_tu_lock lock];
			NSArray *conns = [g_tu_cs_clients copy];
			[g_tu_lock unlock];
			for (NSXPCConnection *c in conns) {
				char proc[32];
				hk_pid_name(c.processIdentifier, proc, sizeof(proc));
				if (!strcmp(proc, "InCallService")) hk_send_calls(c, @[g_current_call], nil, "resume");
			}
		});
	}
}

@interface HKTUServerHandler : NSObject
@property (nonatomic, strong) NSXPCInterface *iface;
@property (nonatomic, weak) NSXPCConnection *conn;
@property (nonatomic, copy) NSString *svcName;
@property (nonatomic, assign) pid_t peerPid;
@end

@implementation HKTUServerHandler

- (NSMethodSignature *)methodSignatureForSelector:(SEL)aSelector
{
	NSMethodSignature *sig = [super methodSignatureForSelector:aSelector];
	if (sig == nil && self.iface.protocol != NULL) {
		sig = hk_sig_from_proto(self.iface.protocol, aSelector);
	}
	return sig;
}

- (void)localRoutesByUniqueIdentifier:(void (^)(NSDictionary *))reply
{
	NSDictionary *routes = hk_tu_local_routes();

	say("tu[%d] localRoutesByUniqueIdentifier -> %lu routes", self.peerPid, (unsigned long)routes.count);
	if (reply) reply(routes);
}

- (void)pairedHostDeviceRoutesByUniqueIdentifier:(void (^)(NSDictionary *))reply
{
	say("tu[%d] pairedHostDeviceRoutesByUniqueIdentifier -> none", self.peerPid);
	if (reply) reply(@{});
}

- (void)callCapabilitiesState:(void (^)(id))reply
{
	id st = hk_tu_capabilities_state();
	say("tu[%d] callCapabilitiesState -> %s", self.peerPid, st ? "OK" : "nil");
	if (reply) reply(st);
}

- (void)providersByIdentifier:(void (^)(NSDictionary *, NSDictionary *, NSDictionary *))reply
{
	id tp = hk_tu_telephony_provider();
	NSDictionary *map = tp ? @{ @"com.apple.coretelephony": tp } : @{};
	say("tu[%d] providersByIdentifier -> %lu", self.peerPid, (unsigned long)map.count);
	if (reply) reply(map, map, @{});
}

- (void)launchAppForDialRequest:(id)req reply:(void (^)(NSError *))reply
{
	char num[64];
	hk_extract_dial_number(req, num, sizeof(num));
	say("tu[%d] launchAppForDialRequest num=%s", self.peerPid, num);
	if (reply) reply(nil);
}

- (void)requestInitialState:(void (^)(NSArray *))reply
{
	dispatch_async(g_calls, ^{
		struct lmi_voice_state fresh;
		BOOL valid = g_current_call != nil;
		if (hk_ringing(&g_ring)) {
			valid = valid && voice_read(&fresh) && fresh.call_id == g_ring.cid && fresh.call_dir == 2 &&
			    (fresh.call_state == 3 || fresh.call_state == 6);
		}
		NSArray *calls = valid ? @[g_current_call] : @[];
		say("tu[%d] requestInitialState -> %lu calls", self.peerPid, (unsigned long)calls.count);
		if (reply) reply(calls);
	});
}

- (void)dialWithRequest:(id)req reply:(void (^)(id, NSArray *))reply
{
	char num[64];
	hk_extract_dial_number(req, num, sizeof(num));
	NSString *upi = nil;
	@try { upi = [req valueForKey:@"uniqueProxyIdentifier"]; } @catch (__unused NSException *e) {}
	if (upi == nil || upi.length == 0) upi = [[NSUUID UUID] UUIDString];

	NSString *peer = [NSString stringWithUTF8String:num];
	dispatch_async(g_calls, ^{
		char cmd[80];
		snprintf(cmd, sizeof(cmd), "dial:%.50s", peer.UTF8String ?: "");
		bool ok = peer.length && voice_send_cmd(cmd);
		say("tu[%d] dialWithRequest ok=%d", self.peerPid, ok);
		if (!ok) { if (reply) reply(nil, g_current_call ? @[g_current_call] : @[]); return; }
		if (g_ring.state) hk_end_leg();
		g_tu_active_upi = [upi copy];
		hk_reduce(&g_ring, 0, 1, 1, peer.UTF8String);
		g_current_call = hk_tu_proxy_call(upi, peer, 3, YES);
		NSArray *arr = g_current_call ? @[g_current_call] : @[];
		if (reply) reply(g_current_call, arr);
		if (g_current_call) hk_tu_notify_calls(arr, nil);
	});
}

- (void)dialWithRequest:(id)req displayContext:(__unused id)ctx
{
	[self dialWithRequest:req reply:nil];
}

- (void)answerCallWithRequest:(id)req
{
	(void)req;
	bool ok = voice_send_cmd("answer");
	say("tu[%d] answerCallWithRequest ok=%d", self.peerPid, ok);
}

- (void)disconnectCallWithUniqueProxyIdentifier:(NSString *)upi
{
	dispatch_async(g_calls, ^{
		if (upi && g_tu_active_upi && ![upi isEqual:g_tu_active_upi]) return;
		bool ok = voice_send_cmd("hangup");
		say("tu[%d] disconnectCall ok=%d", self.peerPid, ok);
		if (ok) hk_end_leg();
	});
}

- (void)disconnectAllCalls
{
	[self disconnectCallWithUniqueProxyIdentifier:nil];
}

- (void)disconnectCurrentCallAndActivateHeld
{
	[self disconnectCallWithUniqueProxyIdentifier:nil];
}

- (void)holdCallWithUniqueProxyIdentifier:(__unused NSString *)upi
{
	say("tu[%d] holdCall ok=%d", self.peerPid, voice_send_cmd("hold"));
}

- (void)unholdCallWithUniqueProxyIdentifier:(__unused NSString *)upi
{
	say("tu[%d] unholdCall ok=%d", self.peerPid, voice_send_cmd("resume"));
}

- (void)swapCalls
{
	say("tu[%d] swapCalls ok=%d", self.peerPid, voice_send_cmd("swap"));
}

- (void)playDTMFToneForCallWithUniqueProxyIdentifier:(__unused NSString *)upi key:(unsigned char)key
{
	char cmd[16];
	snprintf(cmd, sizeof(cmd), "dtmf:%c", key);
	say("tu[%d] dtmf='%c' ok=%d", self.peerPid, key, voice_send_cmd(cmd));
}

- (void)setClientCapabilities:(__unused id)caps
{
}

- (void)registerClient:(id)client
{
	(void)client;
	NSXPCConnection *c = self.conn;
	say("tu[%d] registerClient on %s", self.peerPid, self.svcName.UTF8String ?: "?");
	if (c == nil) return;
	id proxy = [c remoteObjectProxyWithErrorHandler:^(__unused NSError *e) {}];
	if ([self.svcName hasSuffix:@"callcapabilities"]) {
		SEL s = sel_registerName("capabilityStateUpdated:");
		if ([proxy respondsToSelector:s]) {
			((void (*)(id, SEL, id))objc_msgSend)(proxy, s, hk_tu_capabilities_state());
		}
	} else if ([self.svcName hasSuffix:@"callprovidermanager"]) {
		SEL s = sel_registerName("updateProvidersByIdentifier:localProvidersByIdentifier:pairedHostDeviceProvidersByIdentifier:");
		if ([proxy respondsToSelector:s]) {
			id tp = hk_tu_telephony_provider();
			NSDictionary *m = tp ? @{ @"com.apple.coretelephony": tp } : @{};
			((void (*)(id, SEL, id, id, id))objc_msgSend)(proxy, s, m, m, @{});
		}
	}
}

- (void)unregisterClient:(__unused id)client
{
}

- (void)forwardInvocation:(NSInvocation *)invocation
{
	NSString *name = NSStringFromSelector(invocation.selector);
	say("tu[%d] fallback %s (%s)", self.peerPid, name.UTF8String, self.svcName.UTF8String ?: "?");
	NSUInteger args = invocation.methodSignature.numberOfArguments;
	for (NSUInteger idx = args; idx-- > 2;) {
		const char *atype = [invocation.methodSignature getArgumentTypeAtIndex:idx];
		__unsafe_unretained id cand = nil;
		if (atype != NULL && atype[0] == '@') {
			[invocation getArgument:&cand atIndex:idx];
			if (is_block(cand)) {
				(void)block_call(cand, nil);
				return;
			}
		}
	}
}

@end

@interface HKTUListener : NSObject <NSXPCListenerDelegate>
@property (nonatomic, copy) NSString *name;
@property (nonatomic, strong) NSXPCInterface *srvIface;
@property (nonatomic, strong) NSXPCInterface *cliIface;
@end

@implementation HKTUListener

- (BOOL)listener:(__unused NSXPCListener *)listener shouldAcceptNewConnection:(NSXPCConnection *)connection
{
	HKTUServerHandler *h = [HKTUServerHandler new];
	h.iface = self.srvIface;
	h.conn = connection;
	h.svcName = self.name;
	h.peerPid = connection.processIdentifier;
	char proc[32] = "";
	hk_pid_name(h.peerPid, proc, sizeof(proc));
	say("tu nsxpc client on %s: pid %d (%s)", self.name.UTF8String ?: "(?)", h.peerPid, proc);
	connection.exportedInterface = self.srvIface ?: [NSXPCInterface interfaceWithProtocol:@protocol(NSObject)];
	connection.exportedObject = h;
	if (self.cliIface != nil) {
		connection.remoteObjectInterface = self.cliIface;
	}
	if ([self.name hasSuffix:@"callstatecontroller"] && g_tu_lock != nil) {
		__weak NSXPCConnection *wconn = connection;
		connection.invalidationHandler = ^{
			[g_tu_lock lock];
			[g_tu_cs_clients removeObject:wconn];
			[g_tu_lock unlock];
		};
		[g_tu_lock lock];
		[g_tu_cs_clients addObject:connection];
		[g_tu_lock unlock];
	}
	[connection resume];
	if ([self.name hasSuffix:@"callstatecontroller"] && self.cliIface) {
		dispatch_async(g_calls, ^{
			struct lmi_voice_state fresh;
			if (g_current_call && hk_ringing(&g_ring) && voice_read(&fresh) &&
			    fresh.call_id == g_ring.cid && fresh.call_dir == 2 && (fresh.call_state == 3 || fresh.call_state == 6))
				hk_send_calls(connection, @[g_current_call], nil, "replay");
		});
	}
	return YES;
}

@end

/* ---- main -------------------------------------------------------------------------------------- */

static void
print_state(void)
{
	struct lmi_cell_state c;

	if (!cell_read(&c)) {
		printf("kern.hakios.cell_state: not there (the modem driver is not in this kernel, or has not run)\n");
		return;
	}
	printf("modem_ready  %u\n", c.modem_ready);
	printf("registered   %s\n", known(c.registered) ? (c.registered ? "yes" : "no") : "unknown");
	printf("radio_tech   %s\n", known(c.radio_tech) ? (c.radio_tech == 8 ? "LTE" : c.radio_tech == 9 ? "5G" :
	    c.radio_tech == 2 ? "WCDMA" : c.radio_tech == 1 ? "GSM" : "none") : "unknown");
	printf("signal       %s\n", known(c.dbm) ? [[NSString stringWithFormat:@"%d dBm, %u bars", -(int)c.dbm,
	    known(c.bars) ? c.bars : 0] UTF8String] : "unknown");
	printf("sim          present %u ready %u\n", c.sim_present, c.sim_ready);
	printf("data         %s mtu %u\n", c.data_state ? "up" : "down", c.data_mtu);
	printf("ims_pdn      %s\n", c.ims_data_state ? "up" : "down");
	printf("operator     %.*s\n", (int)(c.operator_len < sizeof(c.operator) ? c.operator_len : 0), c.operator);
	printf("sms_pending  %u\n", c.sms_pending);
}

/*
 * The mach service listener. iOS's SDK marks -[NSXPCListener initWithMachServiceName:] unavailable, which
 * is right for an application: a mach service belongs to whoever launchd gives it to. This daemon's job
 * (com.hakios.telephony.plist) declares the names under MachServices, so launchd holds the ports and
 * hands them over when the listener asks -- the same road every system daemon here takes. The method is
 * declared again below to get past the annotation.
 */
@interface NSXPCListener (HKMachService)
- (instancetype)hk_initWithMachServiceName:(NSString *)name;
@end

@implementation NSXPCListener (HKMachService)
- (instancetype)hk_initWithMachServiceName:(NSString *)name
{
	SEL sel = @selector(initWithMachServiceName:);

	if (![NSXPCListener instancesRespondToSelector:sel]) {
		return nil;
	}
	return ((id (*)(id, SEL, id))objc_msgSend)(self, sel, name);
}
@end

/* the mach services CommCenter would register; iOS's clients look these up by name */
static NSString *const services[] = {
	@"com.apple.commcenter.xpc",
	@"com.apple.commcenter.coretelephony.xpc",
	@"com.apple.CellularPlanDaemon.xpc",
	@"com.apple.commcenter.CellularPlanDaemon.xpc",
	@"com.apple.commcenter.cupolicy.xpc",
	/* (the ones iOS's own daemons look for: each was a "failed lookup" in the log before it was here) */
	@"com.apple.commcenter.atcs.xpc",
	@"com.apple.commcenter.carrierspace.xpc",
	@"com.apple.commcenter.commcenter.atcs.xpc",
	@"com.apple.commcenter.CommCenter.xpc",
	@"com.apple.commcenter.radio.xpc",
	@"com.apple.commcenter.sim.xpc",
	@"com.apple.telephonyutilities.callservicesdaemon.callcapabilities",
	@"com.apple.telephonyutilities.callservicesdaemon.callprovidermanager",
	@"com.apple.telephonyutilities.callservicesdaemon.callstatecontroller",
	@"com.apple.telephonyutilities.callservicesdaemon.neighborhood-activities",
	@"com.apple.telephonyutilities.callservicesdaemon.conversationmanager",
};

#pragma pack(push, 4)
struct hk_ipcfg_req {
	mach_msg_header_t head;
	mach_msg_body_t body;
	mach_msg_ool_descriptor_t method;
	NDR_record_t ndr;
	char name[16];
	mach_msg_type_number_t method_length;
};
struct hk_ipcfg_rsp {
	mach_msg_header_t head;
	NDR_record_t ndr;
	kern_return_t result;
	char service[128];
	int status;
	mach_msg_max_trailer_t trailer;
};
#pragma pack(pop)

static bool
en1_ipv4(char *buf, size_t buf_sz)
{
	struct ifaddrs *list = NULL, *a;
	bool found = false;

	if (getifaddrs(&list) != 0) {
		return false;
	}
	for (a = list; a != NULL; a = a->ifa_next) {
		if (a->ifa_name != NULL && strcmp(a->ifa_name, "en1") == 0 &&
		    a->ifa_addr != NULL && a->ifa_addr->sa_family == AF_INET) {
			const struct sockaddr_in *sin = (const struct sockaddr_in *)a->ifa_addr;

			if (buf != NULL && buf_sz != 0) {
				inet_ntop(AF_INET, &sin->sin_addr, buf, (socklen_t)buf_sz);
			}
			found = true;
			break;
		}
	}
	freeifaddrs(list);
	return found;
}

/*
 * Turning the switch off has to stop the traffic, not just change the icon.
 * The PDN belongs to the modem, so the interface is taken down on our side:
 * the IPv4 address is removed and the interface closed, which makes every
 * socket to the cellular network fail until the switch goes back on.
 */
static void
en1_set_down(void)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	if (s < 0) {
		return;
	}
	struct ifaddrs *list = NULL;
	if (getifaddrs(&list) == 0) {
		for (struct ifaddrs *a = list; a != NULL; a = a->ifa_next) {
			if (a->ifa_name == NULL || strcmp(a->ifa_name, "en1") != 0 ||
			    a->ifa_addr == NULL || a->ifa_addr->sa_family != AF_INET) {
				continue;
			}
			struct ifreq ifr;
			memset(&ifr, 0, sizeof(ifr));
			strlcpy(ifr.ifr_name, "en1", sizeof(ifr.ifr_name));
			memcpy(&ifr.ifr_addr, a->ifa_addr, sizeof(struct sockaddr_in));
			if (ioctl(s, SIOCDIFADDR, &ifr) != 0) {
				say("en1 down: SIOCDIFADDR failed (%d)", errno);
			}
		}
		freeifaddrs(list);
	}
	/*
	 * Only the address goes: the interface stays administratively up. Closing
	 * it made IPConfiguration forget the interface's service, and the later
	 * DHCP request came back with an empty service name -- which is why data
	 * could be turned off but never back on.
	 */
	say("en1 address removed (switch off; the interface stays enabled)");
	close(s);
}

/*
 * Bringing data back: the interface was closed and had its address removed
 * when the switch went off, so DHCP alone answered nothing -- the link has to
 * be opened again first, and only then asked for an address.
 */
static bool
en1_set_up(void)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	bool ok = false;

	if (s < 0) {
		return false;
	}
	struct ifreq flags;
	memset(&flags, 0, sizeof(flags));
	strlcpy(flags.ifr_name, "en1", sizeof(flags.ifr_name));
	if (ioctl(s, SIOCGIFFLAGS, &flags) == 0) {
		if ((flags.ifr_flags & IFF_UP) != 0) {
			ok = true;
		} else {
			flags.ifr_flags = (short)(flags.ifr_flags | IFF_UP);
			ok = ioctl(s, SIOCSIFFLAGS, &flags) == 0;
			say("en1 up: %s (%d)", ok ? "opened" : "SIOCSIFFLAGS failed", ok ? 0 : errno);
		}
	} else {
		say("en1 up: SIOCGIFFLAGS failed (%d)", errno);
	}
	close(s);
	return ok;
}

static void
en1_request_dhcp(void)
{
	NSData *method = [NSPropertyListSerialization dataWithPropertyList:@{ @"ConfigMethod": @"DHCP" }
	    format:NSPropertyListBinaryFormat_v1_0 options:0 error:NULL];
	mach_port_t server = MACH_PORT_NULL, reply_port = mig_get_reply_port();
	union {
		struct hk_ipcfg_req req;
		struct hk_ipcfg_rsp rsp;
	} msg;
	kern_return_t kr = bootstrap_look_up(bootstrap_port, "com.apple.network.IPConfiguration", &server);

	if (kr != KERN_SUCCESS || method == nil) {
		say("en1 DHCP: IPConfiguration unavailable (%#x)", kr);
		return;
	}
	memset(&msg, 0, sizeof(msg));
	msg.req.head.msgh_bits = MACH_MSGH_BITS_COMPLEX |
	    MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
	msg.req.head.msgh_size = sizeof(msg.req);
	msg.req.head.msgh_remote_port = server;
	msg.req.head.msgh_local_port = reply_port;
	msg.req.head.msgh_id = 20011;
	msg.req.body.msgh_descriptor_count = 1;
	msg.req.method.address = (void *)method.bytes;
	msg.req.method.size = (mach_msg_size_t)method.length;
	msg.req.method.deallocate = FALSE;
	msg.req.method.copy = MACH_MSG_VIRTUAL_COPY;
	msg.req.method.type = MACH_MSG_OOL_DESCRIPTOR;
	msg.req.ndr = NDR_record;
	strlcpy(msg.req.name, "en1", sizeof(msg.req.name));
	msg.req.method_length = (mach_msg_type_number_t)method.length;
	kr = mach_msg(&msg.req.head, MACH_SEND_MSG | MACH_RCV_MSG, sizeof(msg.req), sizeof(msg.rsp),
	    reply_port, 5000, MACH_PORT_NULL);
	if (kr != KERN_SUCCESS) {
		say("en1 DHCP: mach_msg failed (%#x)", kr);
	} else if (msg.rsp.result != KERN_SUCCESS) {
		say("en1 DHCP: IPConfiguration refused (%d)", msg.rsp.result);
	} else {
		msg.rsp.service[sizeof(msg.rsp.service) - 1] = 0;
		say("en1 DHCP requested: status=%d service=%s", msg.rsp.status, msg.rsp.service);
	}
}

static bool
en1_probe_http(unsigned ifidx)
{
	struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *res = NULL;
	struct sockaddr_in fallback = { .sin_len = sizeof(fallback), .sin_family = AF_INET, .sin_port = htons(80) };
	const struct sockaddr *dst = NULL;
	socklen_t dstlen = 0;
	const char *host = "captive.apple.com";
	char ipbuf[64] = "";
	int gai = getaddrinfo(host, "80", &hints, &res);

	if (gai == 0 && res != NULL) {
		dst = res->ai_addr;
		dstlen = res->ai_addrlen;
		inet_ntop(AF_INET, &((const struct sockaddr_in *)dst)->sin_addr, ipbuf, sizeof(ipbuf));
	} else {
		say("en1 4G probe: DNS %s failed (%s); trying direct IP", host, gai_strerror(gai));
		inet_pton(AF_INET, "220.181.38.148", &fallback.sin_addr);
		dst = (const struct sockaddr *)&fallback;
		dstlen = sizeof(fallback);
		strlcpy(ipbuf, "220.181.38.148", sizeof(ipbuf));
		host = "www.baidu.com";
	}
	int s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0) {
		say("en1 4G probe: socket failed (%d)", errno);
		if (res != NULL) freeaddrinfo(res);
		return false;
	}
	struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	setsockopt(s, IPPROTO_IP, IP_BOUND_IF, &ifidx, sizeof(ifidx));
	if (connect(s, dst, dstlen) != 0) {
		say("en1 4G probe: connect %s:80 failed (%s)", ipbuf, strerror(errno));
		close(s);
		if (res != NULL) freeaddrinfo(res);
		return false;
	}
	char req[160];
	int rlen = snprintf(req, sizeof(req),
	    "GET / HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n\r\n", host);
	(void)send(s, req, (size_t)rlen, 0);
	char rx[256] = "";
	ssize_t got = recv(s, rx, sizeof(rx) - 1, 0);
	close(s);
	if (res != NULL) freeaddrinfo(res);
	if (got > 0) {
		rx[got] = 0;
		char *eol = strpbrk(rx, "\r\n");
		if (eol != NULL) {
			*eol = 0;
		}
		say("en1 4G HTTP OK (%s %s): %s (%zd bytes)", host, ipbuf, rx, got);
		dispatch_semaphore_t sem = dispatch_semaphore_create(0);
		NSURL *url = [NSURL URLWithString:@"http://captive.apple.com/hotspot-detect.html"];
		[[[NSURLSession sharedSession] dataTaskWithURL:url completionHandler:^(NSData *data, NSURLResponse *rsp, NSError *err) {
			long code = [rsp isKindOfClass:NSHTTPURLResponse.class] ? (long)[(NSHTTPURLResponse *)rsp statusCode] : -1;
			say("en1 NSURLSession (default route): status=%ld bytes=%lu err=%s",
			    code, (unsigned long)data.length, err ? err.localizedDescription.UTF8String : "none");
			dispatch_semaphore_signal(sem);
		}] resume];
		dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 6 * NSEC_PER_SEC));
		return true;
	}
	say("en1 4G probe (%s %s): no HTTP reply (%zd, err=%d)", host, ipbuf, got, errno);
	return false;
}

static void
xpc_set_cfstr(xpc_object_t d, const char *key, CFStringRef s)
{
	char buf[128] = "";

	if (d == NULL || key == NULL || s == NULL) {
		return;
	}
	if (CFStringGetCString(s, buf, sizeof(buf), kCFStringEncodingUTF8)) {
		xpc_dictionary_set_string(d, key, buf);
	}
}

static const char *
cell_operator_name(const struct lmi_cell_state *c, char *buf, size_t bufsz)
{
	if (c->registered != 1) {
		return "";
	}
	if (c->mcc != 0xffffffffu && c->mnc != 0xffffffffu) {
		const char *nm = hk_known_carrier_name(c->mcc, c->mnc);
		if (nm != NULL) return nm;
	}
	if (c->operator_len > 0 && c->operator[0] != 0) {
		size_t n = c->operator_len < sizeof(c->operator) ? c->operator_len : sizeof(c->operator) - 1;
		if (n >= bufsz) {
			n = bufsz - 1;
		}
		memcpy(buf, c->operator, n);
		buf[n] = 0;
		return buf;
	}
	return "LTE";
}

#define MAX_NOTIFY_PEERS 16
static xpc_connection_t g_notify_peers[MAX_NOTIFY_PEERS];
static size_t g_notify_peer_count;
static dispatch_queue_t g_xpc_q;

static void
hk_register_notify_peer(xpc_connection_t peer)
{
	if (peer == NULL) return;
	for (size_t i = 0; i < g_notify_peer_count; i++) {
		if (g_notify_peers[i] == peer) return;
	}
	if (g_notify_peer_count < MAX_NOTIFY_PEERS) {
		g_notify_peers[g_notify_peer_count++] = xpc_retain(peer);
	}
}

static int64_t
hk_notif_event_id(const char *notif_name)
{
	if (notif_name == NULL) return 0;
	if (strcmp(notif_name, "kCTCallStatusChangeNotification") == 0) return 1;
	if (strcmp(notif_name, "kCTSMSMessageReceivedNotification") == 0) return 23;
	if (strcmp(notif_name, "kCTSMSMessageSentNotification") == 0) return 24;
	if (strcmp(notif_name, "kCTMessageReceivedNotification") == 0) return 29;
	if (strcmp(notif_name, "kCTSMSReadyStateNotification") == 0) return 149;
	return 0;
}

static void
hk_push_notification(const char *notif_name, xpc_object_t (^make_payload)(void))
{
	if (g_xpc_q == NULL) return;
	int64_t ev_id = hk_notif_event_id(notif_name);
	dispatch_async(g_xpc_q, ^{
		if (g_notify_peer_count == 0) return;
		xpc_object_t payload = make_payload();
		if (payload == NULL) return;
		if (ev_id > 0) {
			xpc_object_t outer = xpc_dictionary_create(NULL, NULL, 0);
			if (outer != NULL) {
				xpc_dictionary_set_int64(outer, "kEvent", ev_id);
				xpc_dictionary_set_int64(outer, "kNotificationEvent", ev_id);
				xpc_dictionary_set_value(outer, "kNotificationDict", payload);
				for (size_t i = 0; i < g_notify_peer_count; i++) {
					xpc_connection_send_message(g_notify_peers[i], outer);
				}
				xpc_release(outer);
			}
		} else {
			xpc_dictionary_set_string(payload, "kNotification", notif_name);
			xpc_dictionary_set_string(payload, "kNotificationEvent", notif_name);
			for (size_t i = 0; i < g_notify_peer_count; i++) {
				xpc_connection_send_message(g_notify_peers[i], payload);
			}
		}
		say("push notif %s (ev=%lld) -> %zu peers", notif_name, (long long)ev_id, g_notify_peer_count);
		xpc_release(payload);
	});
}

/*
 * Dispatch CoreTelephonyClientSMSDelegateInternal selectors over NSXPC (g_ct_conns)
 * so imagent (SMS.imservice) receives SMS RX/TX/ready events on iOS 16+.
 */
static void
hk_push_ct_sms_delegate(int kind, uint64_t msg_id, bool ready_or_ok)
{
	if (g_ct_client_iface == nil || g_ct_conns == nil) return;
	struct lmi_cell_state cst;
	if (!cell_read(&cst)) return;
	id subCtx = hk_make_sub_ctx(&cst);
	if (subCtx == nil) return;
	Protocol *cp = g_ct_client_iface.protocol;
	[g_ct_conns_lock lock];
	NSArray<NSXPCConnection *> *peers = [g_ct_conns copy];
	[g_ct_conns_lock unlock];
	SEL sRx = sel_registerName("smsMessageReceived:msgID:");
	SEL sTx = sel_registerName("postSMSMessageSent:success:messageID:err1:err2:");
	SEL sRd = sel_registerName("smsReadyStateChanged:info:");
	SEL want = (kind == 0) ? sRx : (kind == 1 ? sTx : sRd);
	BOOL has = (hk_sig_from_proto(cp, want) != nil);
	NSUInteger sent_cnt = 0;
	for (NSXPCConnection *conn in peers) {
		@try {
			id proxy = [conn remoteObjectProxy];
			if (has) {
				if (kind == 0) {
					((void (*)(id, SEL, id, NSInteger))objc_msgSend)(proxy, sRx, subCtx, (NSInteger)msg_id);
				} else if (kind == 1) {
					((void (*)(id, SEL, id, BOOL, NSInteger, NSInteger, NSInteger))objc_msgSend)(
					    proxy, sTx, subCtx, ready_or_ok ? YES : NO, (NSInteger)msg_id, 0, 0);
				} else {
					((void (*)(id, SEL, id, BOOL))objc_msgSend)(proxy, sRd, subCtx, ready_or_ok ? YES : NO);
				}
				sent_cnt++;
			}
		} @catch (__unused NSException *ex) {}
	}
	say("ct sms nsxpc kind=%d id=%llu ok=%d has=%d sent=%lu/%lu",
	    kind, (unsigned long long)msg_id, ready_or_ok ? 1 : 0, has ? 1 : 0,
	    (unsigned long)sent_cnt, (unsigned long)peers.count);
}

static NSData *
hk_encode_deliver_pdu(const char *sender_c, const char *ts_c, const char *text_c)
{
	(void)ts_c;
	const char *s = (sender_c != NULL && sender_c[0] != 0) ? sender_c : "10000";
	const char *txt = (text_c != NULL) ? text_c : "";
	/*
	 * CTMMSEncoder decodeSmsFromData: parses CoreTelephony's SmiMessageParser
	 * wire format (not raw 3GPP TPDU): byte 0 = (0x80 | msgType), followed by
	 * four NUL-terminated UTF-8 strings: sender, text, serviceCenter, uuid.
	 */
	NSMutableData *buf = [NSMutableData dataWithCapacity:strlen(s) + strlen(txt) + 8];
	uint8_t hdr = 0x80u;
	uint8_t nul = 0x00u;
	[buf appendBytes:&hdr length:1];
	[buf appendBytes:s length:strlen(s) + 1];
	[buf appendBytes:txt length:strlen(txt) + 1];
	[buf appendBytes:&nul length:1]; /* serviceCenter = "" */
	[buf appendBytes:&nul length:1]; /* uniqueIdentifier = "" */
	return buf;
}

static void
hk_handle_c_xpc(xpc_connection_t peer, xpc_object_t msg, xpc_object_t reply)
{
	const char *req = xpc_dictionary_get_string(msg, "kRequest");
	struct lmi_cell_state c;
	bool have = cell_read(&c);
	bool reg = have && c.modem_ready != 0 && c.registered == 1;
	/* the switch turns the interface off even while the modem stays attached */
	bool data_up = reg && c.data_state == 1 && hk_data_allowed();
	char opbuf[64] = "";
	const char *op = have ? cell_operator_name(&c, opbuf, sizeof(opbuf)) : "";

	if (req == NULL) {
		return;
	}
	{
		static NSMutableSet *seenReq;
		static dispatch_once_t onceReq;
		dispatch_once(&onceReq, ^{ seenReq = [NSMutableSet new]; });
		NSString *rq = [NSString stringWithUTF8String:req];
		if (rq != nil && ![seenReq containsObject:rq]) {
			[seenReq addObject:rq];
			say("probe xpc %s", req);
		}
	}
	/*
	 * Read-only trace while the cellular-data switch is being brought up:
	 * the key names alone tell which request carries the user's choice.
	 */
	if (strcmp(req, "kPacketGetProperty") == 0 || strcmp(req, "kPacketSetProperty") == 0 ||
	    strstr(req, "Packet") != NULL || strstr(req, "Setting") != NULL) {
		static int traced;
		static char keys[256];
		if (traced < 40) {
			keys[0] = 0;
			xpc_dictionary_apply(msg, ^bool(const char *k, xpc_object_t v) {
				if (strcmp(k, "kRequest") != 0) {
					size_t n = strlen(keys);
					snprintf(keys + n, sizeof(keys) - n, " %s", k);
				}
				return true;
			});
			traced++;
			say("req %s keys:%s", req, keys);
		}
	}
	if (strcmp(req, "kRegisterNotification") == 0 || strcmp(req, "kCTMessageRegisterNotification") == 0) {
		hk_register_notify_peer(peer);
		say("notify reg pid=%d event=%lld (peers=%zu)", (int)xpc_connection_get_pid(peer),
		    (long long)xpc_dictionary_get_int64(msg, "kEvent"), g_notify_peer_count);
		if (reply != NULL) {
			xpc_dictionary_set_bool(reply, "kSuccess", true);
		}
		return;
	}
	if (reply == NULL) {
		return;
	}
	if (strcmp(req, "kPacketGetProperty") == 0) {
		/*
		 * iOS sends the switch as a boolean VALUE under the same key it
		 * queries with (kPacketGetProperty, kEnableCellularData=false).
		 * Treating that as read-only made Settings snap back to on, so a
		 * boolean value is persisted here and answered back.
		 */
		/*
		 * A boolean here is a QUERY by value, not the user's choice: at boot
		 * iOS asks with "false" before Settings has ever spoken. Persisting it
		 * turned data off on every boot, so the only writer is the explicit
		 * settings path below.
		 */
		/*
		 * Answer every data key the asker might read, whichever one it asked
		 * with: iOS queries kCellularDataEnabled here but reads both.
		 */
		const char *data_keys[] = {
			"kEnableCellularData", "kCellularDataEnabled", "kCellularDataCapable",
		};
		bool asked_data = false;
		for (unsigned i = 0; i < sizeof(data_keys) / sizeof(data_keys[0]); i++) {
			if (xpc_dictionary_get_value(msg, data_keys[i]) != NULL) {
				asked_data = true;
			}
		}
		if (asked_data) {
			bool allowed = hk_data_allowed();
			xpc_dictionary_set_bool(reply, "kEnableCellularData", allowed);
			xpc_dictionary_set_bool(reply, "kCellularDataEnabled", allowed);
			xpc_dictionary_set_bool(reply, "kCellularDataCapable", true);
			xpc_dictionary_set_bool(reply, "kCellularDataActive", allowed);
			say("reply cellular data %d", allowed ? 1 : 0);
		}
		if (xpc_dictionary_get_value(msg, "kAirplaneMode") != NULL) {
			xpc_object_t ap = xpc_dictionary_get_value(msg, "kAirplaneMode");

			/* a boolean here may be the user's new choice, not just a query */
			if (ap != NULL && xpc_get_type(ap) == &_xpc_type_bool) {
				hk_set_airplane(xpc_bool_get_value(ap));
			} else if (ap != NULL && xpc_get_type(ap) == &_xpc_type_int64) {
				hk_set_airplane(xpc_int64_get_value(ap) != 0);
			}
			xpc_dictionary_set_bool(reply, "kAirplaneMode", hk_airplane());
		}
		return;
	}
	if (strcmp(req, "kPacketSetPropertyWithReply") == 0 || strcmp(req, "kPacketSetProperty") == 0) {
		/* The switch's real write: Settings sends the new value under this key. */
		xpc_object_t asked = xpc_dictionary_get_value(msg, "kEnableCellularData");
		if (asked == NULL) {
			asked = xpc_dictionary_get_value(msg, "kCellularDataEnabled");
		}
		if (asked != NULL) {
			/*
			 * iOS sends the switch as int64 (0/1) here, not as a boolean:
			 * accepting only bools dropped every "off", so data could never
			 * be turned off.
			 */
			bool on = true;
			bool known = false;
			const void *type = xpc_get_type(asked);
			if (type == &_xpc_type_bool) {
				on = xpc_bool_get_value(asked);
				known = true;
			} else if (type == &_xpc_type_int64) {
				on = xpc_int64_get_value(asked) != 0;
				known = true;
			} else if (type == &_xpc_type_uint64) {
				on = xpc_uint64_get_value(asked) != 0;
				known = true;
			}
			if (known) {
				hk_data_set_allowed_from(on, "kPacketSetProperty");
				xpc_dictionary_set_bool(reply, "kSuccess", true);
				xpc_dictionary_set_bool(reply, "kEnableCellularData", hk_data_allowed());
				xpc_dictionary_set_bool(reply, "kCellularDataEnabled", hk_data_allowed());
			}
		}
		return;
	}
	if (strcmp(req, "kPacketContextName") == 0) {
		xpc_dictionary_set_string(reply, "kPacketContextName", "en1");
		xpc_dictionary_set_string(reply, "kInterfaceName", "en1");
		xpc_dictionary_set_string(reply, "kPacketContextInterfaceName", "en1");
		xpc_dictionary_set_bool(reply, "kContextActive", data_up);
		return;
	}
	if (strcmp(req, "kGetDataStatus") == 0) {
		xpc_dictionary_set_bool(reply, "kPacketDataActive", data_up);
		xpc_dictionary_set_bool(reply, "kCTRegistrationDataActive", data_up);
		xpc_dictionary_set_bool(reply, "kCTRegistrationDataAttached", reg);
		xpc_set_cfstr(reply, "kCTRegistrationDataStatus",
		    data_up ? kCTRegistrationDataStatusAttachedAndActive : kCTRegistrationDataStatusUnattached);
		xpc_dictionary_set_string(reply, "kInterfaceName", data_up ? "en1" : "");
		return;
	}
	if (strcmp(req, "kRegistrationGetProperty") == 0) {
		if (xpc_dictionary_get_value(msg, "kRegistrationStatus") != NULL) {
			xpc_set_cfstr(reply, "kRegistrationStatus",
			    reg ? kCTRegistrationStatusRegisteredHome : kCTRegistrationStatusSearching);
		}
		if (xpc_dictionary_get_value(msg, "kRegistrationRAT") != NULL) {
			xpc_set_cfstr(reply, "kRegistrationRAT",
			    (reg && c.radio_tech == 8) ? kCTRegistrationRadioAccessTechnologyLTE : CFSTR(""));
		}
		if (xpc_dictionary_get_value(msg, "kRegistrationOperatorName") != NULL) {
			xpc_dictionary_set_string(reply, "kRegistrationOperatorName", op);
		}
		return;
	}
	if (strcmp(req, "kRegistrationProviderName") == 0) {
		xpc_dictionary_set_string(reply, "kRegistrationProviderName", op);
		xpc_dictionary_set_string(reply, "kRegistrationOperatorName", op);
		return;
	}
	if (strcmp(req, "kCUPolicyGet") == 0) {
		bool allowed = hk_data_allowed();
		xpc_set_cfstr(reply, "kCUPolicy",
		    allowed ? kCTCellularDataUsagePolicyAlwaysAllow : kCTCellularDataUsagePolicyDeny);
		xpc_set_cfstr(reply, "kCUPolicyValue",
		    allowed ? kCTCellularDataUsagePolicyAlwaysAllow : kCTCellularDataUsagePolicyDeny);
		xpc_dictionary_set_bool(reply, "kCellularUsagePolicyDataAllowed", allowed);
		return;
	}
	if (strcmp(req, "kSubscriberGetDualSimCapability") == 0) {
		xpc_dictionary_set_int64(reply, "kSubscriberDualSimCapabilityKey", 0);
		xpc_dictionary_set_bool(reply, "kSubscriberGetDualSimCapability", false);
		xpc_dictionary_set_bool(reply, "kDualSimCapability", false);
		return;
	}
	if (strcmp(req, "kSubscriberGetMobileEquipmentInfo") == 0) {
		xpc_dictionary_set_string(reply, "IMEI", "860000000000001");
		xpc_dictionary_set_string(reply, "ICCID", "89860300000000000001");
		return;
	}
	if (strcmp(req, "kSmsIsMmsConfigured") == 0) {
		xpc_dictionary_set_bool(reply, "kSmsMmsIsConfigured", false);
		xpc_dictionary_set_bool(reply, "kSmsIsMmsConfigured", false);
		return;
	}
	if (strcmp(req, "kCTCopyCellularTransmitState") == 0) {
		xpc_dictionary_set_bool(reply, "kCTCopyCellularTransmitState", false);
		return;
	}
	if (strcmp(req, "kCUReliableNetworkFallbackGet") == 0) {
		xpc_dictionary_set_bool(reply, "kCUReliableNetworkFallbackGet", false);
		return;
	}
	if (strcmp(req, "kRadioModuleGetProperty") == 0) {
		xpc_dictionary_set_bool(reply, "kRadioModuleIsDead", false);
		return;
	}
	if (strcmp(req, "kSettingsModelGetPhoneNumber") == 0) {
		xpc_dictionary_set_string(reply, "kSettingsModelPhoneNumber", "+8613800000000");
		xpc_dictionary_set_string(reply, "kSettingsModelGetPhoneNumber", "+8613800000000");
		xpc_dictionary_set_string(reply, "kPhoneNumber", "+8613800000000");
		return;
	}
	if (strcmp(req, "kSubscriberHomeCountryList") == 0) {
		return;
	}
	if (strcmp(req, "kRegistrationSetProperty") == 0) {
		xpc_object_t enabled = xpc_dictionary_get_value(msg, "kRegistrationDataEnabled");
		if (enabled == NULL) {
			enabled = xpc_dictionary_get_value(msg, "kEnableCellularData");
		}
		if (enabled == NULL) {
			enabled = xpc_dictionary_get_value(msg, "kCellularDataEnabled");
		}
		if (enabled != NULL) {
			bool value = true;
			if (xpc_get_type(enabled) == &_xpc_type_bool) {
				value = xpc_bool_get_value(enabled);
			} else if (xpc_get_type(enabled) == &_xpc_type_int64) {
				value = xpc_int64_get_value(enabled) != 0;
			}
			hk_data_set_allowed_from(value, "kRegistrationSetProperty");
		}
		return;
	}
	if (strcmp(req, "kCallModelGetAllCallInfo") == 0) {
		struct lmi_voice_state v;
		xpc_object_t list = xpc_array_create(NULL, 0);

		if (voice_read(&v) && v.call_state != 0 && list != NULL) {
			xpc_object_t call = xpc_dictionary_create(NULL, NULL, 0);
			if (call != NULL) {
				xpc_dictionary_set_uint64(call, "kCTCallID", v.call_id ? v.call_id : 1);
				xpc_dictionary_set_uint64(call, "kCTCallStatus", v.call_state);
				xpc_dictionary_set_uint64(call, "kCTCallDirection", v.call_dir);
				xpc_dictionary_set_uint64(call, "kCTCallType", v.call_type);
				xpc_dictionary_set_string(call, "kCTCallAddress", v.number);
				xpc_array_append_value(list, call);
				xpc_release(call);
			}
			xpc_dictionary_set_uint64(reply, "kCallCount", 1);
		} else {
			xpc_dictionary_set_uint64(reply, "kCallCount", 0);
		}
		if (list != NULL) {
			xpc_dictionary_set_value(reply, "kCallList", list);
			xpc_release(list);
		}
		return;
	}
	if (strcmp(req, "kCallDial") == 0 || strcmp(req, "kCTCallDial") == 0 || strcmp(req, "kCallOriginateCall") == 0) {
		const char *num = xpc_dictionary_get_string(msg, "kCTCallAddress");
		if (num == NULL) num = xpc_dictionary_get_string(msg, "kDestination");
		if (num == NULL) num = xpc_dictionary_get_string(msg, "kNumber");
		if (num == NULL) num = xpc_dictionary_get_string(msg, "kAddress");
		if (num != NULL && num[0] != 0) {
			char cmd[64];
			snprintf(cmd, sizeof(cmd), "dial:%.50s", num);
			bool ok = voice_send_cmd(cmd);
			xpc_dictionary_set_bool(reply, "kSuccess", ok);
			xpc_dictionary_set_uint64(reply, "kCTCallID", 1);
		} else {
			xpc_dictionary_set_bool(reply, "kSuccess", false);
		}
		return;
	}
	if (strcmp(req, "kCallAnswer") == 0 || strcmp(req, "kCTCallAnswer") == 0) {
		xpc_dictionary_set_bool(reply, "kSuccess", voice_send_id_cmd("answer", msg));
		return;
	}
	if (strcmp(req, "kCallDisconnect") == 0 || strcmp(req, "kCallEnd") == 0 ||
	    strcmp(req, "kCallHangup") == 0 || strcmp(req, "kCTCallDisconnect") == 0) {
		xpc_dictionary_set_bool(reply, "kSuccess", voice_send_id_cmd("hangup", msg));
		return;
	}
	if (strcmp(req, "kCallSendDTMF") == 0 || strcmp(req, "kCallPlayDTMF") == 0) {
		const char *d = xpc_dictionary_get_string(msg, "kDTMF");
		if (d == NULL) d = xpc_dictionary_get_string(msg, "kDigit");
		if (d == NULL) d = xpc_dictionary_get_string(msg, "kDigits");
		if (d != NULL && d[0] != 0) {
			char cmd[16];
			snprintf(cmd, sizeof(cmd), "dtmf:%c", d[0]);
			xpc_dictionary_set_bool(reply, "kSuccess", voice_send_cmd(cmd));
		} else {
			xpc_dictionary_set_bool(reply, "kSuccess", false);
		}
		return;
	}
	if (strcmp(req, "kIMSGetRegistrationStatus") == 0) {
		struct lmi_voice_state v;
		bool have_v = voice_read(&v);
		xpc_dictionary_set_bool(reply, "kIMSRegistered", have_v && v.ims_registered == 1);
		xpc_dictionary_set_bool(reply, "kVoLTEAvailable", have_v && v.volte_available == 1);
		return;
	}
	if (strcmp(req, "kCallHold") == 0 || strcmp(req, "kCallResume") == 0 || strcmp(req, "kCallSwap") == 0) {
		const char *verb = (strcmp(req, "kCallHold") == 0) ? "hold" :
		    (strcmp(req, "kCallResume") == 0 ? "resume" : "swap");
		bool ok = strcmp(verb, "swap") == 0 ? voice_send_cmd("swap") : voice_send_id_cmd(verb, msg);
		xpc_dictionary_set_bool(reply, "kSuccess", ok);
		return;
	}
	if (strcmp(req, "kSmsGetIncomingMessageCount") == 0 || strcmp(req, "kSMSMessageCount") == 0) {
		struct lmi_sms_state st;
		bool ok = sms_read(&st);
		xpc_dictionary_set_uint64(reply, "kSmsIncomingMessageCount", ok ? st.unread_count : 0);
		xpc_dictionary_set_uint64(reply, "kSMSUnreadCount", ok ? st.unread_count : 0);
		xpc_dictionary_set_uint64(reply, "kSMSCount", ok ? st.count : 0);
		return;
	}
	if (strcmp(req, "kSmsGetRecievedMessageIds") == 0) {
		struct lmi_sms_state st;
		xpc_object_t sms_ids = xpc_array_create(NULL, 0);
		xpc_object_t mms_ids = xpc_array_create(NULL, 0);
		if (sms_read(&st) && sms_ids != NULL) {
			for (uint32_t i = 0; i < st.count && i < LMI_SMS_MAX; i++) {
				xpc_object_t u = xpc_uint64_create(st.entries[i].id);
				if (u) { xpc_array_append_value(sms_ids, u); xpc_release(u); }
			}
		}
		if (sms_ids) { xpc_dictionary_set_value(reply, "kSmsRecievedSmsMessageIds", sms_ids); xpc_release(sms_ids); }
		if (mms_ids) { xpc_dictionary_set_value(reply, "kSmsRecievedMmsMessageIds", mms_ids); xpc_release(mms_ids); }
		return;
	}
	if (strcmp(req, "kSmsRetrieveMessage") == 0) {
		uint64_t mid = xpc_dictionary_get_uint64(msg, "kSmsMessageID");
		struct lmi_sms_state st;
		bool found = false;
		if (sms_read(&st)) {
			for (uint32_t i = 0; i < st.count && i < LMI_SMS_MAX; i++) {
				if (st.entries[i].id == mid || (mid == 0 && i == 0)) {
					found = true;
					const struct lmi_sms_entry *e = &st.entries[i];
					NSData *encoded = hk_encode_deliver_pdu(e->sender, e->timestamp, e->text);
					if ([encoded isKindOfClass:[NSData class]] && encoded.length > 0) {
						xpc_dictionary_set_data(reply, "kSmsMessageBody", encoded.bytes, encoded.length);
					} else {
						xpc_dictionary_set_string(reply, "kSmsMessageBody", e->text);
					}
					xpc_dictionary_set_uint64(reply, "kSmsMessageID", e->id);
					xpc_dictionary_set_uint64(reply, "kSmsMessageType", 1);
					xpc_dictionary_set_int64(reply, "kSmsSubInstance", 1);
					xpc_dictionary_set_bool(reply, "kSmsMoreMessages", false);
					xpc_dictionary_set_bool(reply, "kSmsReplyEnabled", true);
					struct lmi_cell_state sms_cs;
					char mcc_buf[16] = "";
					if (cell_read(&sms_cs) && sms_cs.mcc != 0xffffffffu) snprintf(mcc_buf, sizeof(mcc_buf), "%u", sms_cs.mcc);
					xpc_dictionary_set_string(reply, "kSmsMobileCountryCode", mcc_buf);
					xpc_dictionary_set_bool(reply, "kSmsMessageIsMobileOriginated", false);
					xpc_dictionary_set_bool(reply, "kSmsMessageWasAcknowledged", false);
					say("xpc kSmsRetrieveMessage id=%llu found=1 enc=%zu from=\"%s\" len=%zu",
					    (unsigned long long)e->id,
					    (size_t)([encoded isKindOfClass:[NSData class]] ? encoded.length : 0),
					    e->sender, strlen(e->text));
					break;
				}
			}
		}
		if (!found) {
			say("xpc kSmsRetrieveMessage id=%llu found=0", (unsigned long long)mid);
		}
		xpc_dictionary_set_bool(reply, "kSmsMessageResult", found);
		return;
	}
	if (strcmp(req, "kSmsGetCharacterCountAndThresholdForMessage") == 0) {
		const char *txt = xpc_dictionary_get_string(msg, "kSmsMessageBody");
		size_t len = txt ? strlen(txt) : 0;
		xpc_dictionary_set_uint64(reply, "kSmsCharacterCount", len);
		xpc_dictionary_set_uint64(reply, "kSmsThreshold", 160);
		xpc_dictionary_set_bool(reply, "kSmsMessageResult", true);
		return;
	}
	if (strcmp(req, "kSMSGetMessages") == 0 || strcmp(req, "kCTMessageCenterCopyMessages") == 0) {
		struct lmi_sms_state st;
		xpc_object_t arr = xpc_array_create(NULL, 0);
		if (sms_read(&st) && arr != NULL) {
			for (uint32_t i = 0; i < st.count && i < LMI_SMS_MAX; i++) {
				xpc_object_t d = xpc_dictionary_create(NULL, NULL, 0);
				if (d != NULL) {
					xpc_dictionary_set_uint64(d, "kMessageID", st.entries[i].id);
					xpc_dictionary_set_uint64(d, "kMessageStatus", st.entries[i].status);
					xpc_dictionary_set_string(d, "kSMSMessageOriginator", st.entries[i].sender);
					xpc_dictionary_set_string(d, "kSMSMessageTimestamp", st.entries[i].timestamp);
					xpc_dictionary_set_string(d, "kSMSMessageBody", st.entries[i].text);
					xpc_array_append_value(arr, d);
					xpc_release(d);
				}
			}
			xpc_dictionary_set_uint64(reply, "kSMSUnreadCount", st.unread_count);
			xpc_dictionary_set_uint64(reply, "kSMSCount", st.count);
		}
		if (arr != NULL) {
			xpc_dictionary_set_value(reply, "kMessages", arr);
			xpc_release(arr);
		}
		return;
	}
	if (strcmp(req, "kSmsSendMessage") == 0 || strcmp(req, "kSMSSendMessage") == 0 || strcmp(req, "kCTMessageSend") == 0) {
		char dstbuf[64] = "", bodybuf[256] = "";
		const char *num = xpc_dictionary_get_string(msg, "kSmsDestinationAddress");
		if (num == NULL) num = xpc_dictionary_get_string(msg, "kDestination");
		if (num == NULL) num = xpc_dictionary_get_string(msg, "kAddress");
		if (num == NULL) num = xpc_dictionary_get_string(msg, "kRecipient");
		if (num != NULL) strlcpy(dstbuf, num, sizeof(dstbuf));
		const char *body = xpc_dictionary_get_string(msg, "kSmsMessageBody");
		if (body == NULL) body = xpc_dictionary_get_string(msg, "kMessageBody");
		if (body == NULL) body = xpc_dictionary_get_string(msg, "kText");
		if (body == NULL) body = xpc_dictionary_get_string(msg, "kBody");
		if (body != NULL) strlcpy(bodybuf, body, sizeof(bodybuf));

		size_t dlen = 0;
		const void *dbytes = xpc_dictionary_get_data(msg, "kSmsMessageBody", &dlen);
		if (dbytes != NULL && dlen > 2 && dstbuf[0] == 0) {
			const uint8_t *bp = (const uint8_t *)dbytes;
			size_t off = (bp[0] & 0x80u) ? 1 : (size_t)(1 + (bp[0] & 0x7fu));
			if (off < dlen) {
				const uint8_t *s1 = bp + off;
				const void *z1 = memchr(s1, 0, dlen - off);
				if (z1 != NULL) {
					size_t l1 = (size_t)((const uint8_t *)z1 - s1);
					if (l1 > 0 && l1 < sizeof(dstbuf)) {
						memcpy(dstbuf, s1, l1);
						dstbuf[l1] = 0;
					}
					size_t off2 = off + l1 + 1;
					if (off2 < dlen) {
						const uint8_t *s2 = bp + off2;
						const void *z2 = memchr(s2, 0, dlen - off2);
						size_t l2 = z2 ? (size_t)((const uint8_t *)z2 - s2) : (dlen - off2);
						if (l2 > 0 && l2 < sizeof(bodybuf)) {
							memcpy(bodybuf, s2, l2);
							bodybuf[l2] = 0;
						}
					}
				}
			}
			say("sms wire decode len=%zu dst=\"%s\" body_len=%zu", dlen, dstbuf, strlen(bodybuf));
		}
		if (dbytes != NULL && dlen > 0 && (dstbuf[0] == 0 || bodybuf[0] == 0)) {
			@try {
				NSData *nsd = [NSData dataWithBytes:dbytes length:dlen];
				Class encCls = NSClassFromString(@"CTMMSEncoder");
				id cm = nil;
				SEL s1 = sel_registerName("decodeSmsFromData:data:");
				SEL s2 = sel_registerName("decodeSmsFromData:");
				if (encCls && [encCls respondsToSelector:s1]) {
					cm = ((id (*)(id, SEL, id, id))objc_msgSend)(encCls, s1, nsd, nil);
				} else if (encCls && [encCls respondsToSelector:s2]) {
					cm = ((id (*)(id, SEL, id))objc_msgSend)(encCls, s2, nsd);
				}
				say("sms decode len=%zu -> cm=%s", dlen, cm ? class_getName([cm class]) : "nil");
				if (cm != nil) {
					NSArray *recips = nil;
					@try { recips = [cm valueForKey:@"recipients"]; } @catch (__unused NSException *e) {}
					for (id r in recips) {
						NSString *rs = nil;
						@try { rs = [r valueForKey:@"digits"]; } @catch (__unused NSException *e) {}
						if (!rs) @try { rs = [r valueForKey:@"address"]; } @catch (__unused NSException *e) {}
						if (!rs && [r respondsToSelector:@selector(encodedString)]) rs = [r performSelector:@selector(encodedString)];
						if (!rs && [r respondsToSelector:@selector(canonicalFormat)]) rs = [r performSelector:@selector(canonicalFormat)];
						if ([rs isKindOfClass:[NSString class]] && rs.length > 0) {
							strlcpy(dstbuf, rs.UTF8String, sizeof(dstbuf));
							break;
						}
					}
					NSArray *items = nil;
					@try { items = [cm valueForKey:@"items"]; } @catch (__unused NSException *e) {}
					for (id it in items) {
						NSData *pdata = nil;
						@try { pdata = [it valueForKey:@"data"]; } @catch (__unused NSException *e) {}
						if ([pdata isKindOfClass:[NSData class]] && pdata.length > 0) {
							NSString *t = [[NSString alloc] initWithData:pdata encoding:NSUTF8StringEncoding];
							if (!t) t = [[NSString alloc] initWithData:pdata encoding:NSUTF16StringEncoding];
							if (t && t.length > 0) {
								strlcpy(bodybuf, t.UTF8String, sizeof(bodybuf));
								break;
							}
						}
					}
				}
			} @catch (NSException *ex) {
				say("sms decode ex: %s", ex.reason.UTF8String ?: "?");
			}
		}

		uint64_t mid = (uint64_t)xpc_dictionary_get_int64(msg, "kSmsMessageID");
		if (mid == 0) mid = xpc_dictionary_get_uint64(msg, "kSmsMessageID");
		if (mid == 0) mid = 1;
		bool ok = false;
		if (dstbuf[0] != 0 && bodybuf[0] != 0) {
			char numclean[32], cmd[224];
			size_t k = 0;
			for (size_t i = 0; dstbuf[i] != 0 && k + 1 < sizeof(numclean); i++) {
				if (dstbuf[i] != ':' && dstbuf[i] != '\n' && dstbuf[i] != '\r') numclean[k++] = dstbuf[i];
			}
			numclean[k] = 0;
			if (numclean[0] != 0) {
				snprintf(cmd, sizeof(cmd), "send:%s:%.160s", numclean, bodybuf);
				ok = sms_send_cmd(cmd);
			}
		}
		say("xpc kSmsSendMessage id=%llu dst=\"%s\" len=%zu ok=%d", (unsigned long long)mid, dstbuf, strlen(bodybuf), ok);
		xpc_dictionary_set_bool(reply, "kSmsMessageResult", ok);
		xpc_dictionary_set_bool(reply, "kSuccess", ok);
		xpc_dictionary_set_uint64(reply, "kSmsMessageID", mid);
		if (ok) {
			hk_push_notification("kCTSMSMessageSentNotification", ^{
				xpc_object_t d = xpc_dictionary_create(NULL, NULL, 0);
				if (d) {
					xpc_dictionary_set_uint64(d, "kSmsMessageID", mid);
					xpc_dictionary_set_bool(d, "kSmsMessageResult", true);
				}
				return d;
			});
			hk_push_ct_sms_delegate(1, mid, true);
		}
		return;
	}
	if (strcmp(req, "kSmsAcknowledgeMessage") == 0 || strcmp(req, "kSmsAcknowledgeIncomingMessage") == 0 ||
	    strcmp(req, "kSMSMarkRead") == 0 || strcmp(req, "kSMSClearUnread") == 0 ||
	    strcmp(req, "kSMSDeleteMessage") == 0) {
		bool ok = sms_send_cmd("clear");
		xpc_dictionary_set_bool(reply, "kSmsMessageResult", ok);
		xpc_dictionary_set_bool(reply, "kSmsMessageWasAcknowledged", ok);
		xpc_dictionary_set_bool(reply, "kSuccess", ok);
		return;
	}
}

static void
hk_init_ct_iface(void)
{
	Class ccCls = NSClassFromString(@"CoreTelephonyClient");
	id cl = ccCls ? [[ccCls alloc] init] : nil;

	if (cl != nil) {
		unsigned int ic = 0;
		Ivar *iv = class_copyIvarList(ccCls, &ic);
		for (unsigned int i = 0; i < ic && g_ct_iface == nil; i++) {
			const char *type = ivar_getTypeEncoding(iv[i]);
			if (!type || type[0] != '@') continue;
			id sub = object_getIvar(cl, iv[i]);
			if (!sub) continue;
			if ([sub isKindOfClass:[NSXPCConnection class]]) {
				g_ct_iface = [(NSXPCConnection *)sub remoteObjectInterface];
				g_ct_client_iface = [(NSXPCConnection *)sub exportedInterface];
				[(NSXPCConnection *)sub setInvalidationHandler:nil];
				[(NSXPCConnection *)sub setInterruptionHandler:nil];
				[(NSXPCConnection *)sub invalidate];
			} else {
				unsigned int sc = 0;
				Ivar *siv = class_copyIvarList([sub class], &sc);
				for (unsigned int j = 0; j < sc && g_ct_iface == nil; j++) {
					const char *st = ivar_getTypeEncoding(siv[j]);
					if (!st || st[0] != '@') continue;
					id obj = object_getIvar(sub, siv[j]);
					if (obj && [obj isKindOfClass:[NSXPCConnection class]]) {
						g_ct_iface = [(NSXPCConnection *)obj remoteObjectInterface];
						g_ct_client_iface = [(NSXPCConnection *)obj exportedInterface];
						[(NSXPCConnection *)obj setInvalidationHandler:nil];
						[(NSXPCConnection *)obj setInterruptionHandler:nil];
						[(NSXPCConnection *)obj invalidate];
					}
				}
				if (siv) free(siv);
			}
		}
		if (iv) free(iv);
	}
	if (g_ct_iface != nil) {
		g_ct_proto = g_ct_iface.protocol;
		Protocol *cproto = g_ct_client_iface ? g_ct_client_iface.protocol : NULL;
		say("ct nsxpc iface ready: proto=%s client_proto=%s",
		    g_ct_proto ? protocol_getName(g_ct_proto) : "(nil)",
		    cproto ? protocol_getName(cproto) : "(nil)");
		return;
	}
	unsigned int pc = 0;
	Protocol * __unsafe_unretained *plist = objc_copyProtocolList(&pc);
	for (unsigned int i = 0; i < pc; i++) {
		const char *pn = protocol_getName(plist[i]);
		if (pn && strstr(pn, "CTXPC")) {
			say("ct proto: %s", pn);
		}
	}
	if (plist) free(plist);
}

static void
hk_verify_coretelephony(void)
{
	CTTelephonyNetworkInfo *ni = [[CTTelephonyNetworkInfo alloc] init];
	CTCellularData *cd = [[CTCellularData alloc] init];
	Boolean data_en = false;
	typedef CFTypeRef (*ct_srv_create_fn)(CFAllocatorRef, CFStringRef, void *, void *);
	typedef int64_t (*ct_srv_get_en_fn)(CFTypeRef, Boolean *);
	ct_srv_create_fn f_create = (ct_srv_create_fn)dlsym(RTLD_DEFAULT, "_CTServerConnectionCreate");
	ct_srv_get_en_fn f_get_en = (ct_srv_get_en_fn)dlsym(RTLD_DEFAULT, "_CTServerConnectionGetCellularDataIsEnabled");
	int64_t ct_err = -1;
	if (f_create && f_get_en) {
		CFTypeRef srv = f_create(kCFAllocatorDefault, CFSTR("hk_selfcheck"), NULL, NULL);
		if (srv) {
			ct_err = f_get_en(srv, &data_en);
			CFRelease(srv);
		}
	}
	say("ct selfcheck: dataSvc=%s rat=%s carriers=%s restricted=%lu ct_en=%d(err=%lld)",
	    ni.dataServiceIdentifier ? ni.dataServiceIdentifier.UTF8String : "(nil)",
	    ni.serviceCurrentRadioAccessTechnology ? ni.serviceCurrentRadioAccessTechnology.description.UTF8String : "(nil)",
	    ni.serviceSubscriberCellularProviders ? ni.serviceSubscriberCellularProviders.description.UTF8String : "(nil)",
	    (unsigned long)cd.restrictedState, data_en ? 1 : 0, (long long)ct_err);
	@try {
		void *mg = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_LAZY);
		Boolean (*f_mgbool)(CFStringRef) = mg ? (Boolean (*)(CFStringRef))dlsym(mg, "MGGetBoolAnswer") : NULL;
		CFTypeRef (*f_mgcopy)(CFStringRef) = mg ? (CFTypeRef (*)(CFStringRef))dlsym(mg, "MGCopyAnswer") : NULL;
		int mg_sms = f_mgbool ? (int)f_mgbool(CFSTR("sms")) : -1;
		int mg_mms = f_mgbool ? (int)f_mgbool(CFSTR("mms")) : -1;
		CFTypeRef mg_dc = f_mgcopy ? f_mgcopy(CFSTR("DeviceClass")) : NULL;
		NSString *dcStr = [(__bridge id)mg_dc description];
		void *ft = dlopen("/System/Library/PrivateFrameworks/FTServices.framework/FTServices", RTLD_LAZY);
		Class ftCls = NSClassFromString(@"FTDeviceSupport");
		id ftds = (ftCls && [ftCls respondsToSelector:sel_registerName("sharedInstance")]) ?
		    ((id (*)(id, SEL))objc_msgSend)(ftCls, sel_registerName("sharedInstance")) : nil;
		BOOL ft_sms = ftds && [ftds respondsToSelector:sel_registerName("supportsSMS")] ?
		    ((BOOL (*)(id, SEL))objc_msgSend)(ftds, sel_registerName("supportsSMS")) : NO;
		BOOL ft_mms = ftds && [ftds respondsToSelector:sel_registerName("supportsMMS")] ?
		    ((BOOL (*)(id, SEL))objc_msgSend)(ftds, sel_registerName("supportsMMS")) : NO;
		NSInteger ft_dt = ftds && [ftds respondsToSelector:sel_registerName("deviceType")] ?
		    ((NSInteger (*)(id, SEL))objc_msgSend)(ftds, sel_registerName("deviceType")) : -1;
		NSString *ft_num = ftds && [ftds respondsToSelector:sel_registerName("telephoneNumber")] ?
		    ((id (*)(id, SEL))objc_msgSend)(ftds, sel_registerName("telephoneNumber")) : nil;
		(void)ft;
		dlopen("/System/Library/PrivateFrameworks/IMSharedUtilities.framework/IMSharedUtilities", RTLD_LAZY);
		Class imsuCls = NSClassFromString(@"IMCTSubscriptionUtilities");
		id imsu = (imsuCls && [imsuCls respondsToSelector:sel_registerName("sharedInstance")]) ?
		    ((id (*)(id, SEL))objc_msgSend)(imsuCls, sel_registerName("sharedInstance")) : nil;
		NSString *ct_pn = imsu && [imsu respondsToSelector:sel_registerName("ctPhoneNumber")] ?
		    ((id (*)(id, SEL))objc_msgSend)(imsu, sel_registerName("ctPhoneNumber")) : nil;
		id ct_sids = imsu && [imsu respondsToSelector:sel_registerName("registeredSIMIDs")] ?
		    ((id (*)(id, SEL))objc_msgSend)(imsu, sel_registerName("registeredSIMIDs")) : nil;
		id ct_info = imsu && [imsu respondsToSelector:sel_registerName("ctSubscriptionInfo")] ?
		    ((id (*)(id, SEL))objc_msgSend)(imsu, sel_registerName("ctSubscriptionInfo")) : nil;
		NSArray *ct_subs = ct_info && [ct_info respondsToSelector:sel_registerName("subscriptions")] ?
		    ((id (*)(id, SEL))objc_msgSend)(ct_info, sel_registerName("subscriptions")) : nil;
		id ct_pref = ct_info && [ct_info respondsToSelector:sel_registerName("preferredOrDefaultSubscriptionContext")] ?
		    ((id (*)(id, SEL))objc_msgSend)(ct_info, sel_registerName("preferredOrDefaultSubscriptionContext")) : nil;
		BOOL im_has = ct_info && [ct_info respondsToSelector:sel_registerName("__im_containsPhoneNumber:")] ?
		    ((BOOL (*)(id, SEL, id))objc_msgSend)(ct_info, sel_registerName("__im_containsPhoneNumber:"), @"+8613800000000") : NO;
		Class mmsEncCls = NSClassFromString(@"CTMMSEncoder");
		say("sms selfcheck: mg(sms=%d mms=%d dc=%s) ft(sms=%d mms=%d dt=%ld tel=%s) imsu(pn=%s sids=%s subs=%lu pref=%s hasPN=%d enc=%d)",
		    mg_sms, mg_mms, dcStr ? dcStr.UTF8String : "(nil)",
		    ft_sms ? 1 : 0, ft_mms ? 1 : 0, (long)ft_dt, ft_num ? ft_num.UTF8String : "(nil)",
		    ct_pn ? ct_pn.UTF8String : "(nil)", ct_sids ? [ct_sids description].UTF8String : "(nil)",
		    (unsigned long)ct_subs.count, ct_pref ? "yes" : "nil", im_has ? 1 : 0,
		    (mmsEncCls && [mmsEncCls respondsToSelector:sel_registerName("encodeSms:")]) ? 1 : 0);
		if (mg_dc) CFRelease(mg_dc);
	} @catch (NSException *ex) {
		say("sms selfcheck ex: %s", ex.reason.UTF8String ?: "?");
	}
}

int
main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	@autoreleasepool {
		char args[1024] = "";
		size_t len = sizeof(args) - 1;
		struct lmi_cell_state c;

		if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0) {
			const char *at = strstr(args, "hk_telephony_log=");

			if (at != NULL) {
				log_level = atoi(at + strlen("hk_telephony_log="));
			}
		}
		if (argc > 1 && strcmp(argv[1], "--list") == 0) {
			print_state();
			return 0;
		}
		if (argc > 1 && strcmp(argv[1], "--voice") == 0) {
			struct lmi_voice_state v;
			if (!voice_read(&v)) {
				printf("kern.hakios.voice_state: not available\n");
				return 1;
			}
			printf("voice_ready=%u imsa_ready=%u ims_reg=%u volte=%u call_id=%u state=%u dir=%u type=%u cause=%u num=\"%s\"\n",
			    v.voice_ready, v.imsa_ready, v.ims_registered, v.volte_available,
			    v.call_id, v.call_state, v.call_dir, v.call_type, v.end_cause, v.number);
			return 0;
		}
		if (argc > 2 && strcmp(argv[1], "--dial") == 0) {
			char cmd[64];
			snprintf(cmd, sizeof(cmd), "dial:%.50s", argv[2]);
			return voice_send_cmd(cmd) ? 0 : 1;
		}
		if (argc > 1 && strcmp(argv[1], "--answer") == 0) {
			return voice_send_cmd("answer") ? 0 : 1;
		}
		if (argc > 1 && strcmp(argv[1], "--hangup") == 0) {
			return voice_send_cmd("hangup") ? 0 : 1;
		}
		if (argc > 1 && strcmp(argv[1], "--hold") == 0) {
			return voice_send_cmd("hold") ? 0 : 1;
		}
		if (argc > 1 && strcmp(argv[1], "--resume") == 0) {
			return voice_send_cmd("resume") ? 0 : 1;
		}
		if (argc > 1 && strcmp(argv[1], "--swap") == 0) {
			return voice_send_cmd("swap") ? 0 : 1;
		}
		if (argc > 1 && strcmp(argv[1], "--sms") == 0) {
			struct lmi_sms_state st;
			if (!sms_read(&st)) {
				printf("kern.hakios.sms_state: not available\n");
				return 1;
			}
			printf("wms_ready=%u unread=%u total_rx=%u count=%u last_tx_res=%u ref=%u\n",
			    st.wms_ready, st.unread_count, st.total_received, st.count, st.last_send_res, st.last_send_ref);
			for (uint32_t i = 0; i < st.count && i < LMI_SMS_MAX; i++) {
				printf("  [%u] id=%u status=%u peer=\"%s\" ts=\"%s\" text=\"%s\"\n",
				    i, st.entries[i].id, st.entries[i].status, st.entries[i].sender, st.entries[i].timestamp, st.entries[i].text);
			}
			return 0;
		}
		if (argc > 3 && strcmp(argv[1], "--send-sms") == 0) {
			char cmd[224];
			snprintf(cmd, sizeof(cmd), "send:%.28s:%.160s", argv[2], argv[3]);
			return sms_send_cmd(cmd) ? 0 : 1;
		}
		if (!cell_read(&c)) {
			say("kern.hakios.cell_state is not there: no modem in this kernel; nothing to do");
			return 0;
		}
		if (!c.modem_ready) {
			/*
			 * launchd starts this daemon while the kernel's modem thread is still working (its Sahara
			 * conversation takes half a minute), so a modem that is not up yet is waited for rather than
			 * given up on: the services are registered at once -- a client that asks early must find them
			 * -- and the answers say "unknown" until the structure fills in.
			 */
			say("the modem is not in mission mode yet (mdm_step=5/6 needed); waiting, answering either way");
		}
		static xpc_connection_t xpc_listeners[24];
		static NSMutableArray *ns_listeners;
		ns_listeners = [NSMutableArray array];
		const size_t n = sizeof(services) / sizeof(services[0]);
		static NSMutableSet *seen_xpc;
		seen_xpc = [NSMutableSet set];
		dispatch_queue_t xpc_q = dispatch_queue_create("com.hakios.telephony.xpc", DISPATCH_QUEUE_SERIAL);
		g_xpc_q = xpc_q;

		hk_init_ct_iface();
		hk_init_tu_ifaces();
		for (size_t i = 0; i < n && i < 24; i++) {
			NSString *svc_name = services[i];
			if ([svc_name isEqualToString:@"com.apple.commcenter.coretelephony.xpc"] && g_ct_iface != nil) {
				NSXPCListener *nl = [[NSXPCListener alloc] hk_initWithMachServiceName:svc_name];
				if (nl != nil) {
					HKTelephonyListener *del = [HKTelephonyListener new];
					del.name = svc_name;
					nl.delegate = del;
					[nl resume];
					[ns_listeners addObject:del];
					[ns_listeners addObject:nl];
					say("nsxpc listener armed: %s", svc_name.UTF8String);
					continue;
				}
			}
			if ([svc_name hasPrefix:@"com.apple.telephonyutilities.callservicesdaemon."]) {
				NSXPCListener *nl = [[NSXPCListener alloc] hk_initWithMachServiceName:svc_name];
				if (nl != nil) {
					HKTUListener *del = [HKTUListener new];
					del.name = svc_name;
					if ([svc_name hasSuffix:@"callcapabilities"]) {
						del.srvIface = g_tu_cap_srv;
						del.cliIface = g_tu_cap_cli;
					} else if ([svc_name hasSuffix:@"callprovidermanager"]) {
						del.srvIface = g_tu_prov_srv;
						del.cliIface = g_tu_prov_cli;
					} else if ([svc_name hasSuffix:@"callstatecontroller"]) {
						del.srvIface = g_tu_cs_srv;
						del.cliIface = g_tu_cs_cli;
					} else if ([svc_name hasSuffix:@"neighborhood-activities"]) {
						del.srvIface = g_tu_na_srv;
						del.cliIface = g_tu_na_cli;
					} else if ([svc_name hasSuffix:@"conversationmanager"]) {
						del.srvIface = g_tu_cm_srv;
						del.cliIface = g_tu_cm_cli;
					}
					nl.delegate = del;
					[nl resume];
					[ns_listeners addObject:del];
					[ns_listeners addObject:nl];
					say("tu nsxpc listener armed: %s", svc_name.UTF8String);
					continue;
				}
			}
			xpc_connection_t listener = xpc_connection_create_mach_service(svc_name.UTF8String, xpc_q, 1);

			if (listener == NULL) {
				say("%s: xpc_connection_create_mach_service failed", svc_name.UTF8String);
				continue;
			}
			xpc_listeners[i] = listener;
			xpc_connection_set_event_handler(listener, ^(xpc_object_t obj) {
				if (xpc_get_type(obj) != &_xpc_type_connection) {
					if (xpc_get_type(obj) == &_xpc_type_error) {
						char *edesc = xpc_copy_description(obj);
						say("xpc[%s] listener error: %s", svc_name.UTF8String, edesc ? edesc : "?");
						if (edesc) free(edesc);
					}
					return;
				}
				xpc_connection_t peer = xpc_retain(obj);
				pid_t pid = xpc_connection_get_pid(peer);
				char pcomm[32] = "";
				hk_pid_name(pid, pcomm, sizeof(pcomm));
				bool is_diag_xpc = hk_is_diag_proc(pcomm);
				__block bool peer_released = false;
				say("xpc client on %s: pid %d (%s)", svc_name.UTF8String, pid, pcomm[0] ? pcomm : "?");
				xpc_connection_set_event_handler(peer, ^(xpc_object_t msg) {
					if (xpc_get_type(msg) == &_xpc_type_error) {
						char *edesc = xpc_copy_description(msg);
						if (edesc && strstr(edesc, "invalid") != NULL && !peer_released) {
							peer_released = true;
							xpc_release(peer);
						}
						if (edesc) free(edesc);
						return;
					}
					if (xpc_get_type(msg) != &_xpc_type_dictionary) {
						return;
					}
					char *desc = xpc_copy_description(msg);
					const char *kreq = xpc_dictionary_get_string(msg, "kRequest");
					bool interesting = is_diag_xpc || (kreq && (strncmp(kreq, "kSms", 4) == 0 || strncmp(kreq, "kSMS", 4) == 0 || strncmp(kreq, "kCall", 5) == 0));
					NSString *key = [NSString stringWithFormat:@"%s:%d:%s", svc_name.UTF8String, pid, kreq ? kreq : "(raw)"];
					if (log_level >= 2 || interesting) {
						say("xpc[%s] pid=%d req=%s: %.800s", svc_name.UTF8String, pid,
						    kreq ? kreq : "(none)", desc ? desc : "(null)");
					} else if (seen_xpc.count < 240 && ![seen_xpc containsObject:key]) {
						[seen_xpc addObject:key];
						say("xpc[%s] pid=%d req=%s: %.800s", svc_name.UTF8String, pid,
						    kreq ? kreq : "(none)", desc ? desc : "(null)");
					}
					if (desc) {
						free(desc);
					}
					xpc_object_t reply = xpc_dictionary_create_reply(msg);
					if ([svc_name isEqualToString:@"com.apple.commcenter.xpc"]) {
						hk_handle_c_xpc(peer, msg, reply);
					}
					if (reply != NULL) {
						xpc_connection_send_message(peer, reply);
						xpc_release(reply);
					}
				});
				xpc_connection_resume(peer);
			});
			xpc_connection_resume(listener);
		}
		say("up: %lu listeners armed (nsxpc=%lu)", (unsigned long)n, (unsigned long)(ns_listeners.count / 2));
	static dispatch_source_t voice_timer;
	voice_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, g_calls);
	dispatch_source_set_timer(voice_timer, DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC, 25 * NSEC_PER_MSEC);
	dispatch_source_set_event_handler(voice_timer, ^{
		@autoreleasepool {
			static uint32_t seq;
			static bool sampled;
			struct lmi_voice_state vst;
			if (!voice_read(&vst) || (sampled && vst.seq == seq)) return;
			seq = vst.seq;
			sampled = true;
			say("voice: ready=%u imsa=%u ims=%u volte=%u call=%u state=%u dir=%u hasNumber=%d cause=%u",
			    vst.voice_ready, vst.imsa_ready, vst.ims_registered, vst.volte_available,
			    vst.call_id, vst.call_state, vst.call_dir, vst.number[0] != 0, vst.end_cause);
			hk_sync_leg(&vst);
			hk_push_notification("kCTCallStatusChangeNotification", ^{
				xpc_object_t d = xpc_dictionary_create(NULL, NULL, 0);
				if (d) {
					xpc_dictionary_set_uint64(d, "kCTCallID", vst.call_id);
					xpc_dictionary_set_uint64(d, "kCTCallStatus", vst.call_state);
					xpc_dictionary_set_uint64(d, "kCTCallDirection", vst.call_dir);
					xpc_dictionary_set_uint64(d, "kCTCallType", vst.call_type);
					xpc_dictionary_set_string(d, "kCTCallAddress", vst.number);
				}
				return d;
			});
		}
	});
	dispatch_resume(voice_timer);
	[NSThread detachNewThreadWithBlock:^{
		@autoreleasepool {
			double last_dhcp_try = 0;
			uint32_t last_addr = 0;
			uint32_t last_ims_pdn = UINT32_MAX;
			unsigned probe_tries = 0;
			bool probe_ok = false;
			bool ct_checked = false;
			uint32_t last_sms_seq = UINT32_MAX;
			uint32_t last_sms_rx = 0;

			for (;;) {
				struct lmi_cell_state st;
				struct lmi_sms_state sst;
				unsigned idx = if_nametoindex("en1");

				if (sms_read(&sst) && sst.seq != last_sms_seq) {
					static uint32_t last_sms_ready = 0;
					last_sms_seq = sst.seq;
					say("sms: ready=%u unread=%u total_rx=%u count=%u tx_res=%u",
					    sst.wms_ready, sst.unread_count, sst.total_received, sst.count, sst.last_send_res);
					if (sst.wms_ready == 1 && !last_sms_ready) {
						last_sms_ready = 1;
						notify_post("kCTSMSReadyStateNotification");
						hk_push_notification("kCTSMSReadyStateNotification", ^{
							xpc_object_t d = xpc_dictionary_create(NULL, NULL, 0);
							if (d) xpc_dictionary_set_bool(d, "kCTSMSReadyState", true);
							return d;
						});
						hk_push_ct_sms_delegate(2, 0, true);
					}
					if (sst.total_received > last_sms_rx && sst.count > 0) {
						last_sms_rx = sst.total_received;
						struct lmi_sms_entry top = sst.entries[0];
						const char *both[2] = {
							"kCTSMSMessageReceivedNotification",
							"kCTMessageReceivedNotification"
						};
						for (int ni = 0; ni < 2; ni++) {
							hk_push_notification(both[ni], ^{
								xpc_object_t d = xpc_dictionary_create(NULL, NULL, 0);
								if (d) {
									xpc_dictionary_set_uint64(d, "kSmsMessageID", top.id);
									xpc_dictionary_set_uint64(d, "kSmsMessageType", 1);
									xpc_dictionary_set_int64(d, "kSmsSubInstance", 1);
									xpc_dictionary_set_uint64(d, "kMessageID", top.id);
									xpc_dictionary_set_uint64(d, "kCTMessageIdKey", top.id);
									xpc_dictionary_set_uint64(d, "kCTMessageTypeKey", 1);
									xpc_dictionary_set_string(d, "kSMSMessageOriginator", top.sender);
									xpc_dictionary_set_string(d, "kSMSMessageTimestamp", top.timestamp);
									xpc_dictionary_set_string(d, "kSMSMessageBody", top.text);
								}
								return d;
							});
						}
						hk_push_ct_sms_delegate(0, top.id, true);
					}
				}

				static bool sim_reg_notified = false;
				bool have_cell = cell_read(&st);
				if (have_cell && st.registered == 1) {
					static uint32_t last_log_mcc = 0xffffffffu, last_log_mnc = 0xffffffffu;
					if (st.mcc != last_log_mcc || st.mnc != last_log_mnc) {
						last_log_mcc = st.mcc;
						last_log_mnc = st.mnc;
						NSString *dn = hk_carrier_display_name(&st, @"LTE");
						NSString *bn = hk_carrier_bundle_ns(&st);
						NSString *ic = hk_current_iso_country(&st);
						say("carrier: mcc=%u mnc=%u op=\"%.*s\" name=\"%s\" iso=\"%s\" bundle=\"%s\"",
						    st.mcc, st.mnc, (int)strnlen(st.operator, sizeof(st.operator)), st.operator,
						    dn.UTF8String ?: "?", ic.UTF8String ?: "", bn.UTF8String ?: "?");
					}
				}
				if (have_cell && !sim_reg_notified && st.modem_ready != 0 && st.sim_present != 0 && st.registered == 1) {
					sim_reg_notified = true;
					notify_post("kCTSubscriptionInfoChangedNotification");
					notify_post("CTRegistrationDisplayStatusChanged");
					if (g_ct_client_iface != nil && g_ct_conns != nil) {
						id subCtx = hk_make_sub_ctx(&st);
						Protocol *cp = g_ct_client_iface.protocol;
						[g_ct_conns_lock lock];
						NSArray<NSXPCConnection *> *peers = [g_ct_conns copy];
						[g_ct_conns_lock unlock];
						SEL sSub = sel_registerName("subscriptionInfoDidChange");
						SEL sAct = sel_registerName("activeSubscriptionsDidChange");
						SEL sSim = sel_registerName("simStatusDidChange:status:");
						SEL sCb = sel_registerName("carrierBundleChange:");
						BOOL hasSub = hk_sig_from_proto(cp, sSub) != nil;
						BOOL hasAct = hk_sig_from_proto(cp, sAct) != nil;
						BOOL hasSim = subCtx && hk_sig_from_proto(cp, sSim) != nil;
						BOOL hasCb = subCtx && hk_sig_from_proto(cp, sCb) != nil;
						for (NSXPCConnection *conn in peers) {
							@try {
								id proxy = [conn remoteObjectProxy];
								if (hasSub) ((void (*)(id, SEL))objc_msgSend)(proxy, sSub);
								if (hasAct) ((void (*)(id, SEL))objc_msgSend)(proxy, sAct);
								if (hasSim) ((void (*)(id, SEL, id, id))objc_msgSend)(proxy, sSim, subCtx, (__bridge id)kCTSIMSupportSIMStatusReady);
								if (hasCb) ((void (*)(id, SEL, id))objc_msgSend)(proxy, sCb, subCtx);
							} @catch (__unused NSException *ex) {}
						}
						say("ct nsxpc notify: peers=%lu (sub=%d act=%d sim=%d cb=%d)",
						    (unsigned long)peers.count, hasSub ? 1 : 0, hasAct ? 1 : 0, hasSim ? 1 : 0, hasCb ? 1 : 0);
					}
				}
				if (have_cell && st.ims_data_state != last_ims_pdn) {
					last_ims_pdn = st.ims_data_state;
					say("ims_pdn: state=%u ip=%u.%u.%u.%u", st.ims_data_state,
					    st.ims_data_address >> 24, (st.ims_data_address >> 16) & 0xff,
					    (st.ims_data_address >> 8) & 0xff, st.ims_data_address & 0xff);
				}
				if (have_cell && st.data_state == 1 && st.data_address != 0 && idx != 0 &&
				    hk_data_allowed()) {
					char addr[64] = "";

					if (st.data_address != last_addr) {
						last_addr = st.data_address;
						probe_tries = 0;
						probe_ok = false;
					}
					if (!en1_ipv4(addr, sizeof(addr))) {
						double now = CFAbsoluteTimeGetCurrent();

						if (now - last_dhcp_try >= 5.0) {
							last_dhcp_try = now;
							en1_request_dhcp();
						}
					} else if (!probe_ok && probe_tries < 3) {
						if (probe_tries == 0) {
							say("en1 UP addr=%s (mtu=%u)", addr, st.data_mtu);
						}
						probe_tries++;
						probe_ok = en1_probe_http(idx);
						if (probe_ok && !ct_checked) {
							ct_checked = true;
							hk_verify_coretelephony();
						}
						if (!probe_ok) {
							sleep(2);
						}
					}
				}
				hk_poll_airplane();
				sleep(1);
			}
		}
	}];

	say("log level %d", log_level);
	/*
	 * The gate lives in the kernel and starts open on every boot, so the
	 * saved switch has to be pushed once here: otherwise "off" survives only
	 * in the preference file while traffic flows freely.
	 */
	if (hk_airplane()) {
		hk_modem_park(true);
	}
	hk_cellular_gate(hk_data_allowed() && !hk_airplane());
	if (!hk_data_allowed() || hk_airplane()) {
		hku_data_session(false);
	}
		[[NSRunLoop mainRunLoop] run];
	}
	return 0;
}
