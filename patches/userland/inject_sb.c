/*
 * libredwood-sb.dylib: code of ours inside SpringBoard (see inject.c for how it gets there).
 *
 *   - The phone is "activated". SpringBoard asks mobileactivationd, which is not running (and
 *     could not talk to Apple anyway); without an answer it treats the device as bricked and
 *     shows the first-boot setup ("hello") instead of the lock screen.
 *   - The setup assistant is never needed, whatever the reason: nobody is going to go through
 *     it here.
 *   - SpringBoard starts a few seconds late where the kernel's boot-args say so (sb_delay=N;
 *     "xl run" does for the phone). /private/var is empty at every boot, so the applications
 *     are registered anew each time, one after another; one that is registered after
 *     SpringBoard has laid out the home screen ends up on a later page, and which one that is
 *     differs from boot to boot. On the phone that happens; under QEMU, where everything takes
 *     five times as long, it does not -- and there the delay is harmful: for a reason not yet
 *     found the window server then never takes our touch screen service for its own.
 *     (A wrapper program in the launchd job would be the obvious way to wait; launchd panics
 *     the system when a system job runs anything that is not Apple's.)
 *   - The picture SpringBoard keeps of an application that leaves the screen (for the application
 *     switcher and the next launch) is saved as JPEG or PNG, not as an ASTC texture: see
 *     snapshot_output_format().
 *   - Where CoreAnimation draws with its software renderer (QEMU; the phone without gpu=1) the
 *     "vibrant" views draw their content as it is: see plain_vibrancy().
 *   - A press of the side button that is long over is not taken for a long press (Siri) because
 *     SpringBoard was busy waking the display: see lock_long_press().
 *   - A long press on the lock screen's wallpaper does not open the poster switcher, which the
 *     window server here shows as a black screen: see poster_switcher_allowed().
 *   - Darwin notifications as a remote control, for scripts (rwtouch notify NAME):
 *       com.redwood.unlock      what the lock screen does after "swipe up to open"
 *       com.redwood.layers      write down the layers SpringBoard has on the screen: see layers()
 *       com.redwood.switcher    open the switcher of running applications: see switcher()
 *     In any other program given this library (INJECT in build.sh) only the last of them is
 *     answered, with that program's layers.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <spawn.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

/* where what is said goes: the standard error, which is the console's for SpringBoard (an application's is nowhere) */
static int say_fd = 2;

static void
say(const char *format, ...)
{
	char line[1280];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = sizeof(line) - 1;
	}
	write(say_fd, line, (size_t)n);
}

/*
 * Boot-arg touch_lat=1: a line for every turn of SpringBoard's main run loop -- when it woke up (a
 * touch, a timer, the display link ...), when CoreAnimation's commit of what that turn changed
 * began and when it was done (our observers just before and after its own, of order 2000000), in
 * microseconds of mach_absolute_time, as the other "tl:" lines (tools/latency.py, tools/frames.py):
 *   tl: a WOKE COMMIT DONE
 * (a commit with nothing in it takes some microseconds; one that sends changes, a good deal more)
 */
#define CA_COMMIT_ORDER 2000000
static uint64_t main_woke, commit_began;
static mach_timebase_info_data_t timebase;

static uint64_t
now_us(void)
{
	return mach_absolute_time() * timebase.numer / timebase.denom / 1000;
}

#ifdef LMI_INPUT_TRACE
typedef struct __IOHIDEvent *LMIHIDEventRef;
extern uint32_t IOHIDEventGetType(LMIHIDEventRef event);
extern uint64_t IOHIDEventGetTimeStamp(LMIHIDEventRef event);
extern uint64_t IOHIDEventGetSenderID(LMIHIDEventRef event);
static void (*input_enqueue_original)(id, SEL, LMIHIDEventRef);
static void (*input_handle_original)(id, SEL, LMIHIDEventRef);
static unsigned input_enqueue_count, input_handle_count;

static void
input_uikit_line(const char *stage, unsigned *count, LMIHIDEventRef event)
{
	if (event == NULL || IOHIDEventGetType(event) != 11) {
		return;
	}
	unsigned n = __sync_add_and_fetch(count, 1);
	if (n <= 192) {
		say("LMI_UIKIT_INPUT stage=%s n=%u posted_us=%llu observed_us=%llu sender=%llu\n", stage, n,
		    IOHIDEventGetTimeStamp(event) * timebase.numer / timebase.denom / 1000,
		    now_us(), IOHIDEventGetSenderID(event));
	}
}

static void
input_enqueue(id self, SEL cmd, LMIHIDEventRef event)
{
	input_uikit_line("enqueue", &input_enqueue_count, event);
	input_enqueue_original(self, cmd, event);
}

static void
input_handle(id self, SEL cmd, LMIHIDEventRef event)
{
	input_uikit_line("handle", &input_handle_count, event);
	input_handle_original(self, cmd, event);
}

/* Optional observation at the recipient, always forwarding to the resolved
 * original implementation. Refuse any selector whose runtime ABI differs from
 * void(id, SEL, IOHIDEventRef); no events are created, changed or suppressed. */
static void
input_uikit_watch(void)
{
	Class cls = objc_getClass("UIApplication");
	const char *names[] = { "_enqueueHIDEvent:", "_handleHIDEvent:" };
	IMP wrappers[] = { (IMP)input_enqueue, (IMP)input_handle };
	for (unsigned i = 0; i < 2; i++) {
		Method method = cls ? class_getInstanceMethod(cls, sel_registerName(names[i])) : NULL;
		char *result = method ? method_copyReturnType(method) : NULL;
		char *argument = method && method_getNumberOfArguments(method) == 3 ? method_copyArgumentType(method, 2) : NULL;
		bool valid = result && strcmp(result, "v") == 0 && argument && argument[0] == '^' &&
		    strstr(argument, "__IOHIDEvent") != NULL;
		free(result);
		free(argument);
		if (!valid) {
			say("LMI_UIKIT_INPUT_HOOK selector=%s unavailable_or_abi_mismatch\n", names[i]);
			continue;
		}
		IMP original = method_getImplementation(method);
		if (i == 0) input_enqueue_original = (void (*)(id, SEL, LMIHIDEventRef))original;
		else input_handle_original = (void (*)(id, SEL, LMIHIDEventRef))original;
		method_setImplementation(method, wrappers[i]);
		say("LMI_UIKIT_INPUT_HOOK selector=%s observing_original=%p\n", names[i], original);
	}
}
#endif

static void
main_loop_turn(__unused CFRunLoopObserverRef observer, CFRunLoopActivity activity, void *info)
{
	if (activity == kCFRunLoopAfterWaiting) {
		main_woke = now_us();
	} else if (activity == kCFRunLoopBeforeWaiting && info == NULL) {
		commit_began = now_us();
	} else if (activity == kCFRunLoopBeforeWaiting && main_woke != 0) {
		say("tl: a %llu %llu %llu\n", main_woke, commit_began, now_us());
		main_woke = 0;
	}
}

static void
watch_main_loop(void)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	const char *arg;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 || (arg = strstr(args, "touch_lat=1")) == NULL ||
	    (arg != args && arg[-1] != ' ')) {
		return;
	}
	mach_timebase_info(&timebase);
	CFRunLoopAddObserver(CFRunLoopGetMain(), CFRunLoopObserverCreate(NULL, kCFRunLoopAfterWaiting, true, LONG_MIN,
	    main_loop_turn, NULL), kCFRunLoopCommonModes);
	CFRunLoopAddObserver(CFRunLoopGetMain(), CFRunLoopObserverCreate(NULL, kCFRunLoopBeforeWaiting, true, CA_COMMIT_ORDER - 1,
	    main_loop_turn, NULL), kCFRunLoopCommonModes);
	{
		CFRunLoopObserverContext after = { .info = (void *)1 };

		CFRunLoopAddObserver(CFRunLoopGetMain(), CFRunLoopObserverCreate(NULL, kCFRunLoopBeforeWaiting, true,
		    CA_COMMIT_ORDER + 1, main_loop_turn, &after), kCFRunLoopCommonModes);
	}
}

/* ---- methods of SpringBoard's classes, replaced --------------------------------------------------- */

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define CACHE_BASE 0x180000000UL                /* where the cache was built to be, before the slide */

static uintptr_t slide;

/*
 * Replace -[CLASS SELECTOR] (or +[CLASS SELECTOR]: `kind` is that first character), whose code must now
 * be at the unslid address `expected` (iOS 16.5, 20F66: what a replacement does depends on what the
 * original did). Returns the original.
 * (dyld interposing of the C functions underneath does not reach calls made from inside the
 * shared cache: there one library branches straight into the other.)
 */
static IMP
replace_method_of_kind(char kind, const char *class_name, const char *selector, uintptr_t expected, IMP replacement)
{
	Class cls = objc_getClass(class_name);
	Method method = cls == NULL ? NULL : kind == '+' ? class_getClassMethod(cls, sel_registerName(selector)) :
	    class_getInstanceMethod(cls, sel_registerName(selector));
	IMP original = method ? method_getImplementation(method) : NULL;

	if (original == NULL || (uintptr_t)original != expected + slide) {
		say("redwood: %c[%s %s]: found %#lx, expected %#lx; left alone\n", kind, class_name, selector,
		    original ? (uintptr_t)original - slide : 0, expected);
		return NULL;
	}
	method_setImplementation(method, replacement);
	return original;
}

static IMP
replace_method(const char *class_name, const char *selector, uintptr_t expected, IMP replacement)
{
	return replace_method_of_kind('-', class_name, selector, expected, replacement);
}

/*
 * -[SBLockdownManager _setupActivationState] asks MobileActivation and keeps the answer in the
 * int at +8: 2 = activated, 1 = not, 3 = unknown; it stays 0 when there is no answer.
 */
#define LOCKDOWN_STATE(manager)         (*(int *)((char *)(manager) + 8))
#define LOCKDOWN_ACTIVATED              2

static void
setup_activation_state(id self, __unused SEL selector)
{
	LOCKDOWN_STATE(self) = LOCKDOWN_ACTIVATED;
}

/* -[SBSetupManager _setSetupRequiredReason:]: 0 = no need for the setup assistant */
static void (*original_set_setup_required_reason)(id self, SEL selector, long reason);

static void
set_setup_required_reason(id self, SEL selector, long reason)
{
	if (reason != 0) {
		say("redwood: SpringBoard wants the setup assistant (reason %ld); not here\n", reason);
	}
	original_set_setup_required_reason(self, selector, 0);
}

/*
 * +[XBApplicationSnapshotManifestImpl _outputFormatForSnapshot:] chooses the file format of the picture
 * SpringBoard takes of an application that leaves the screen: 0 = PNG, 1 and 2 = ATX (an ASTC texture),
 * 3 = JPEG. A device with a wide colour display that can decode ASTC gets ATX, and iOS compresses it on
 * the processor: fast with the vector code of Apple's cores, but here it takes one core more than ten
 * seconds per picture (under QEMU; seconds on the phone) -- and all that time the application waits for
 * the answer, until the watchdog for scene updates (10 s, there is no setting to scale it) kills it:
 * no application survived going to the background. JPEG takes a fraction of a second; it has no
 * transparency, so a picture that needs it becomes a PNG (which is what iOS itself does on a device
 * without ASTC).
 */
#define SNAPSHOT_FORMAT_PNG             0
#define SNAPSHOT_FORMAT_JPEG            3

static long
snapshot_output_format(__unused id self, __unused SEL selector, id snapshot)
{
	SEL opaque = sel_registerName("isImageOpaque");

	if (snapshot != NULL && class_getInstanceMethod(object_getClass(snapshot), opaque) != NULL &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(snapshot, opaque)) {
		return SNAPSHOT_FORMAT_JPEG;
	}
	return SNAPSHOT_FORMAT_PNG;
}

/* ---- battery state from redwood's Qualcomm charger stack ----------------------------------------- */

/*
 * iOS reads battery level through UIDevice.batteryLevel and UIDevice.batteryState; SpringBoard's
 * status bar reads it the same way via SBBatteryController. Where the battery has no power source
 * of its own in the kernel (battery=1, the loader's way through Qualcomm's UEFI charger protocols),
 * we hook the UIDevice accessors to return what XNU publishes as kern.redwood.battery_soc (0..100)
 * and kern.redwood.battery_charging.
 * When the sysctl is missing (battery=1 not in boot-args, or the driver never started) we hand
 * back the value the real implementation computed; the status bar then shows whatever iOS last
 * knew, which is better than crashing.
 * With adsp=1 the battery is a power source (the service RedwoodBattery, an IOPMPowerSource:
 * iokit/Kernel/RedwoodBattery.cpp), which powerd reads like an iPhone's own, and from it iOS knows
 * everything by itself; once that service is there, the hooks hand everything to iOS's own code.
 */
static float  (*original_battery_level)(id self, SEL sel);
static long   (*original_battery_state)(id self, SEL sel);
static BOOL   (*original_battery_view_shows_percentage)(id self, SEL sel);
static void   (*original_battery_view_set_shows_percentage)(id self, SEL sel, BOOL shows);
static BOOL   (*original_battery_view_should_show_bolt)(id self, SEL sel);
static double (*original_battery_view_charge_percent)(id self, SEL sel);
static void   (*original_battery_view_set_charge_percent)(id self, SEL sel, double p);
static double (*original_ring_charging_level)(id self, SEL sel);

static int
sysctl_int(const char *name)
{
	int value = -1;
	size_t size = sizeof(value);

	sysctlbyname(name, &value, &size, NULL, 0);
	return value;
}

/* Is the battery a power source that iOS reads by itself (see above)? Once it is, it stays one. */
static bool
battery_power_source(void)
{
	static bool found;
	io_service_t service;

	if (!found && (service = IOServiceGetMatchingService(0, IOServiceMatching("RedwoodBattery"))) != 0) {
		IOObjectRelease(service);
		found = true;
	}
	return found;
}

/* UIDevice.batteryLevel: 0.0..1.0; -1.0 if monitoring not enabled */
static float
battery_level(id self, SEL sel)
{
	int soc = sysctl_int("kern.redwood.battery_soc");

	if (soc < 0 || soc > 100 || battery_power_source()) {
		return original_battery_level ? original_battery_level(self, sel) : -1.0f;
	}
	return (float)soc / 100.0f;
}

/* UIDevice.batteryState: 0=unknown 1=unplugged 2=charging 3=full */
static long
battery_state(id self, SEL sel)
{
	int charging = sysctl_int("kern.redwood.battery_charging");
	int present = sysctl_int("kern.redwood.battery_present");
	int plugged = sysctl_int("kern.redwood.battery_charger_present");
	int soc = sysctl_int("kern.redwood.battery_soc");

	if (charging == -1 || present == -1 || plugged == -1 || soc < 0 || soc > 100 || battery_power_source()) {
		return original_battery_state ? original_battery_state(self, sel) : 0;
	}
	if (!present) return 0;
	if (plugged && soc >= 100) return 3;
	return charging ? 2 : 1;
}

/*
 * UIKitCore's status-bar view has its own presentation policy, separate from UIDevice. With the power
 * source it is iOS's own again: the switch Battery Percentage in Settings > Battery, which the image
 * turns on (SBShowBatteryPercentage in userland/var/mobile/Library/Preferences/com.apple.springboard.plist).
 */
static BOOL
battery_view_shows_percentage(id self, SEL sel)
{
	int soc = sysctl_int("kern.redwood.battery_soc");

	if (soc >= 0 && soc <= 100 && !battery_power_source()) return YES;
	return original_battery_view_shows_percentage ? original_battery_view_shows_percentage(self, sel) : NO;
}

static void
battery_view_set_shows_percentage(id self, SEL sel, BOOL shows)
{
	int soc = sysctl_int("kern.redwood.battery_soc");

	original_battery_view_set_shows_percentage(self, sel, (soc >= 0 && soc <= 100 && !battery_power_source()) ? YES : shows);
}

static BOOL
battery_view_should_show_bolt(id self, SEL sel)
{
	int charging = sysctl_int("kern.redwood.battery_charging");
	int present = sysctl_int("kern.redwood.battery_present");
	int plugged = sysctl_int("kern.redwood.battery_charger_present");

	if (charging != -1 && present != -1 && plugged != -1 && !battery_power_source()) return charging && present && plugged;
	return original_battery_view_should_show_bolt ? original_battery_view_should_show_bolt(self, sel) : NO;
}

/*
 * The actual number the status bar draws. _UIBatteryView keeps the fill fraction (0.0..1.0) in
 * chargePercent; it is set through setChargePercent: and read back for layout. iOS feeds it from
 * BatteryCenter / IOPowerSources, which is empty on this phone, so without us it sits near zero
 * (the "1%" the user saw). We override both sides: setChargePercent: so the stored value is ours
 * no matter who writes it, and the getter so any layout path that reads it agrees.
 */
static double
battery_view_charge_percent(id self, SEL sel)
{
	int soc = sysctl_int("kern.redwood.battery_soc");

	if (soc >= 0 && soc <= 100 && !battery_power_source()) return (double)soc / 100.0;
	return original_battery_view_charge_percent ? original_battery_view_charge_percent(self, sel) : 0.0;
}

static void
battery_view_set_charge_percent(id self, SEL sel, double p)
{
	int soc = sysctl_int("kern.redwood.battery_soc");

	original_battery_view_set_charge_percent(self, sel, (soc >= 0 && soc <= 100 && !battery_power_source()) ? (double)soc / 100.0 : p);
}

/* The big charging ring on the lock screen (CoverSheet) reads its fill level the same way. */
static double
ring_charging_level(id self, SEL sel)
{
	int soc = sysctl_int("kern.redwood.battery_soc");

	if (soc >= 0 && soc <= 100 && !battery_power_source()) return (double)soc / 100.0;
	return original_ring_charging_level ? original_ring_charging_level(self, sel) : 0.0;
}

/* Keep SpringBoard's normal battery observers awake while the XNU cache changes. */
static void
battery_post_notifications(void)
{
	Class uidev = objc_getClass("UIDevice");
	Class notification_center = objc_getClass("NSNotificationCenter");
	id device = uidev ? ((id (*)(Class, SEL))objc_msgSend)(uidev, sel_registerName("currentDevice")) : nil;
	id center = notification_center ? ((id (*)(Class, SEL))objc_msgSend)(notification_center,
	    sel_registerName("defaultCenter")) : nil;

	if (center != nil && !battery_power_source()) {
		SEL post = sel_registerName("postNotificationName:object:");
		((void (*)(id, SEL, id, id))objc_msgSend)(center, post,
		    (id)CFSTR("UIDeviceBatteryLevelDidChangeNotification"), device);
		((void (*)(id, SEL, id, id))objc_msgSend)(center, post,
		    (id)CFSTR("UIDeviceBatteryStateDidChangeNotification"), device);
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		battery_post_notifications();
	});
}

/* ---- the lock screen's clock without a GPU ------------------------------------------------------- */

#define REDWOOD_GL "/redwood/lib/libredwood-gl.dylib"

/* Does the window server draw with OpenGL ES? The same question, asked the same way, as opengl_es() in inject.c. */
static bool
gpu_draws(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	const char *argument;
	io_service_t gpu;

	if (access(REDWOOD_GL, R_OK) != 0) {
		return false;
	}
	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
		for (argument = arguments; (argument = strstr(argument, "gl=")) != NULL; argument += 3) {
			if (argument == arguments || argument[-1] == ' ') {
				return argument[3] != '0';
			}
		}
	}
	gpu = IOServiceGetMatchingService(0, IOServiceMatching("RedwoodGPU"));
	if (gpu != 0) {
		IOObjectRelease(gpu);
	}
	return gpu != 0;
}

/*
 * The clock of the lock screen is a "vibrant" view (BSUIVibrancyEffectView in BaseBoardUI): its
 * digits are not drawn, they are a mask -- a copy of them through a colour matrix that keeps red
 * as alpha -- through which the filter vibrantColorMatrix lets the wallpaper behind come out
 * lighter; and a gradient over the whole screen, red at the top, tones the wallpaper down the
 * same way. On the GPU that is what is seen (eagl.c draws the two filters). CoreAnimation's
 * software renderer shows neither: the digits come out red, and the top of the wallpaper as it
 * was. Why was not found out; that renderer is in QuartzCore, not here.
 * Such views have a switch, the user default BSUIVibrancyEffectViewDisabled: with it they show
 * their content as it is drawn, the clock in plain white. It is set for this run of SpringBoard
 * alone (nothing is written), and only where the software renderer draws.
 */
static void
plain_vibrancy(void)
{
	if (gpu_draws()) {
		return;
	}
	CFPreferencesSetAppValue(CFSTR("BSUIVibrancyEffectViewDisabled"), kCFBooleanTrue, kCFPreferencesCurrentApplication);
	say("redwood: SpringBoard: no GPU draws, vibrant views are plain (the lock screen's clock is white)\n");
}

/* ---- the side button's long press ---------------------------------------------------------------- */

/*
 * -[SBLockHardwareButton longPress:] is what the side button's long press recognizer calls: Siri
 * (here, its "turn on Siri" sheet, nobody having turned it on). The recognizer is a timer of
 * SpringBoard's own: started when the main thread sees the press, stopped when it sees the release
 * -- and a release it has not got round to is no release. A press of the side button with the
 * display off wakes the display from inside the handling of that very press, which on an iPhone
 * takes no time. Here it takes as long as the software renderer needs for the first picture of the
 * lock screen: a tenth of a second on the phone, a second under QEMU. That is longer than a long
 * press, so there every wake by the button (and by a tap, which is a press of that button made in
 * inject.c) ended with Siri's sheet over the lock screen, however short the press had been.
 * Where the button's events come from -- inject.c, in backboardd -- it is known whether the button
 * is still held; a long press of a button that is not is dropped here.
 */
#define GESTURE_BEGAN                   1       /* UIGestureRecognizerState */
#define GESTURE_ENDED                   3       /* and cancelled, failed after it */

static void (*original_lock_long_press)(id self, SEL selector, id recognizer);

static bool
lock_button_held(void)
{
	static int token = NOTIFY_TOKEN_INVALID;
	uint64_t state = 0;

	if (token == NOTIFY_TOKEN_INVALID && notify_register_check("com.redwood.button.lock", &token) != NOTIFY_STATUS_OK) {
		token = NOTIFY_TOKEN_INVALID;
		return true;
	}
	/* 1 = released; held, or not known: as SpringBoard has it */
	return notify_get_state(token, &state) != NOTIFY_STATUS_OK || state != 1;
}

static void
lock_long_press(id self, SEL selector, id recognizer)
{
	static bool dropping;
	SEL state_selector = sel_registerName("state");
	long state = recognizer != NULL && class_getInstanceMethod(object_getClass(recognizer), state_selector) != NULL ?
	    ((long (*)(id, SEL))objc_msgSend)(recognizer, state_selector) : 0;

	if (state == GESTURE_BEGAN) {
		dropping = !lock_button_held();
		if (dropping) {
			say("redwood: SpringBoard: a long press of the side button, which was released long ago: dropped\n");
		}
	}
	if (dropping) {
		if (state >= GESTURE_ENDED) {
			dropping = false;
		}
		return;
	}
	original_lock_long_press(self, selector, recognizer);
}

/* ---- remote control ------------------------------------------------------------------------------ */

#define UNLOCK_SOURCE_COVER_SHEET       24      /* what the lock screen itself passes */

static void
unlock(void)
{
	Class cls = objc_getClass("SBLockScreenManager");
	SEL shared = sel_registerName("sharedInstance"), locked = sel_registerName("isUILocked");
	SEL unlock_ui = sel_registerName("unlockUIFromSource:withOptions:");
	id manager;

	if (cls == NULL || class_getClassMethod(cls, shared) == NULL || class_getInstanceMethod(cls, locked) == NULL ||
	    class_getInstanceMethod(cls, unlock_ui) == NULL) {
		say("redwood: unlock: SBLockScreenManager is not what it was\n");
		return;
	}
	manager = ((id (*)(Class, SEL))objc_msgSend)(cls, shared);
	if (manager == NULL) {
		say("redwood: unlock: no lock screen manager yet\n");
	} else if (!((BOOL (*)(id, SEL))objc_msgSend)(manager, locked)) {
		say("redwood: unlock: not locked\n");
	} else {
		BOOL done = ((BOOL (*)(id, SEL, long, id))objc_msgSend)(manager, unlock_ui, UNLOCK_SOURCE_COVER_SHEET, NULL);

		say("redwood: unlock: asked, answer %d\n", done);
	}
}

/*
 * The poster switcher: on iOS 16 a long press on the lock screen's wallpaper shrinks it into a
 * row of posters to choose from or customize. The row is PosterBoard's, an application scene of
 * that process which the lock screen hosts (CSPosterSwitcherViewController, a CALayerHost of the
 * context of PosterBoard's window over an opaque black layer). PosterBoard does lay it out -- its
 * window has the posters, "Customize" and "+", the hosted context is that window's, the scene is
 * in the foreground -- but the window server draws nothing of that context, with either
 * renderer, so what is left is the black layer under it, until a swipe up takes the switcher
 * away. Why is not known: the display is not in secure mode, SpringBoard counts the user as
 * authenticated, the same nesting of hosted contexts works for the wallpaper itself.
 * Until it is, the switcher is not offered, the way SpringBoard itself withholds it where it has
 * none (an iPad, Guided Access): its policy says the capability is not there, and the long press
 * does nothing.
 */
static BOOL
poster_switcher_allowed(__unused id self, __unused SEL selector, id *explanation)
{
	if (explanation != NULL) {
		*explanation = (id)CFSTR("the poster switcher is not shown here (see inject_sb.c)");
	}
	return NO;
}

/*
 * What SpringBoard has put on the screen, as CoreAnimation has it: every layer of every window, a
 * line each -- class and name, place, opacity, what it shows (an image, a colour, another
 * process's layers), and what is done to it: its filters by type with their inputs, in order,
 * the compositing filter, the mask. That is where a picture that comes out wrong on one renderer
 * and right on another is described: the same description goes to both.
 */
#define SEND(type, object, name)        ((type (*)(id, SEL))objc_msgSend)((id)(object), sel_registerName(name))
#define SEND1(type, object, name, argument_type, argument) \
	((type (*)(id, SEL, argument_type))objc_msgSend)((id)(object), sel_registerName(name), argument)

static const char *layers_of = "";               /* in another program than SpringBoard: " of" and its name */

static const char *
text_of(id object)
{
	id text = object ? SEND(id, object, "description") : NULL;

	return text ? SEND(const char *, text, "UTF8String") : "-";
}

/*
 * The switcher of running applications lays a wash of wallpaper over every card behind the front
 * one, above the dimming: -[SBAppSwitcherPageView _createOrDestroyWallpaperOverlayView] makes it,
 * PaperBoardUI fills it from the image provider of the wallpaper, and the result is drawn at about
 * fifteen per cent (the layer tree: SBWallpaperEffectView at opacity 0.1497 -> PBUIFakeBlurView ->
 * PBUIWallpaperView -> PBUISnapshotReplicaView -> a UIImageView).
 *
 * Here there is no picture of the wallpaper to put in it. The wallpaper itself is drawn live by
 * PosterBoard, in another process, and hosted into SpringBoard's layer tree; SpringBoard has no
 * bitmap of it, and nothing ever bakes one -- after three and a half minutes of an idle phone
 * /var/mobile/Library holds sixty directories and not one of them is PaperBoard, PosterBoard or
 * Wallpaper. So the provider hands over a placeholder: 846 x 1827 pixels of one colour,
 * (179, 77, 179), which CoreAnimation compresses to ASTC and draws over the two cards on the left
 * at 14.9 per cent. That is what made them purple instead of merely dimmed.
 *
 * The dimming itself is right and stays: two draws of a flat black at 11.4 per cent, which is the
 * shadow one expects to see. Only the wash is left out, because a wash of a colour that is not the
 * wallpaper's is worse than no wash at all. When something here can give PaperBoardUI a real
 * picture of the wallpaper, this hook is what should go -- and until then switcher_wallpaper=1
 * among the boot-args puts it back as iOS asks for it, so that whoever works on the wallpaper can
 * see at once whether their picture arrives, without rebuilding an image to find out.
 */
static void (*original_switcher_wallpaper_overlay)(id self, SEL selector);

static void
switcher_wallpaper_overlay(id self, SEL selector)
{
	static int wanted = -1;         /* boot-arg switcher_wallpaper=1: have it back, placeholder and all */
	static unsigned told;

	if (wanted < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;

		wanted = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 &&
		    (at = strstr(args, "switcher_wallpaper=1")) != NULL && (at == args || at[-1] == ' ');
	}
	if (told++ == 0) {
		say("redwood: the switcher's wash of wallpaper is %s\n", wanted ?
		    "drawn as iOS asks (switcher_wallpaper=1)" : "left out: there is no picture of the wallpaper for it");
	}
	if (wanted) {
		original_switcher_wallpaper_overlay(self, selector);
	}
}

/*
 * SIRI'S ORB, which is where SpringBoard dies on this port.
 *
 * -[SpringBoard applicationDidFinishLaunching:] builds the banner manager, which builds
 * SBAssistantController, which builds Siri's presentation controller, whose -prewarmOrbViewShaders
 * makes a SUICOrbView whose -_updateMetalTextureRasterSize: asks Metal for something Metal will not
 * give: _MTLReportFailure, then abort. 48 times in the boot of 21 October, every 8.3 seconds, with
 * backboardd alive throughout for the first time.
 *
 * The message Metal reported is in none of our logs -- SpringBoard's own os_log output never
 * reaches them, where backboardd's did -- so this stands one frame above the fall and says what the
 * process has to work with: whether MTLCreateSystemDefaultDevice() answers in SpringBoard at all,
 * and with which class. That one line separates two very different diseases: our device never
 * reaching this process, and our device reaching it and refusing something.
 *
 * With siri_orb=0 among the boot-args the prewarm is skipped. That fixes nothing and is not meant
 * to: it asks what SpringBoard does NEXT, which is the only way to see the wall behind this one
 * while this one still stands.
 */
static void (*original_prewarm_orb_view_shaders)(id self, SEL selector);

static bool
boot_arg_is_set(const char *word)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	const char *at;

	return sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 &&
	    (at = strstr(args, word)) != NULL && (at == args || at[-1] == ' ');
}

static id
sb_listener_init_queue(id self, SEL selector, dispatch_queue_t queue)
{
	Class internal = objc_getClass("MTLSharedEventListenerInternal");
	Ivar queue_ivar = class_getInstanceVariable(internal, "_dispatchQueue");
	Ivar port_ivar = class_getInstanceVariable(internal, "_notificationPort");
	struct objc_super above = { self, class_getSuperclass(internal) };
	IONotificationPortRef port;

	(void)selector;
	self = ((id (*)(struct objc_super *, SEL))objc_msgSendSuper)(&above, sel_registerName("init"));
	if (self == nil) {
		return nil;
	}
	if (queue == NULL || (port = IONotificationPortCreate(MACH_PORT_NULL)) == NULL) {
		((void (*)(id, SEL))objc_msgSend)(self, sel_registerName("release"));
		return nil;
	}
	*(IONotificationPortRef *)((char *)self + ivar_getOffset(port_ivar)) = port;
	*(dispatch_queue_t *)((char *)self + ivar_getOffset(queue_ivar)) =
	    (dispatch_queue_t)((id (*)(id, SEL))objc_msgSend)((id)queue, sel_registerName("retain"));
	IONotificationPortSetDispatchQueue(port, queue);
	return self;
}

static id
sb_listener_init(id self, SEL selector)
{
	dispatch_queue_t queue = dispatch_queue_create("MTLSharedEventListener", NULL);
	id made = sb_listener_init_queue(self, selector, queue);

	if (queue != NULL) {
		((void (*)(id, SEL))objc_msgSend)((id)queue, sel_registerName("release"));
	}
	return made;
}

static void
sb_enable_metal(void)
{
	static dispatch_once_t once;

	if (!boot_arg_is_set("sb_metal=1")) {
		return;
	}
	dispatch_once(&once, ^{
		void *metal = dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_NOW);
		id (*sysdef)(void) = metal ? (id (*)(void))dlsym(metal, "MTLCreateSystemDefaultDevice") : NULL;
		void (*add_dev)(id) = metal ? (void (*)(id))dlsym(metal, "MTLAddDevice") : NULL;
		id cur = sysdef ? sysdef() : nil;

		if (cur != nil) {
			say("redwood: sb_metal=1: default Metal device already present (%s)\n", object_getClassName(cur));
			((void (*)(id, SEL))objc_msgSend)(cur, sel_registerName("release"));
			return;
		}
		if (dlopen("/redwood/lib/libhakios.metal.dylib", RTLD_NOW) == NULL) {
			say("redwood: sb_metal=1: dlopen libhakios.metal.dylib failed: %s\n", dlerror() ?: "unknown");
			return;
		}
		Class cls = objc_getClass("AliothMetalDevice");
		io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching("IOAcceleratorES"));
		id dev = (cls && svc && add_dev) ? ((id (*)(id, SEL, unsigned))objc_msgSend)(
		    ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("alloc")),
		    sel_registerName("initWithAcceleratorPort:"), svc) : nil;
		if (svc) IOObjectRelease(svc);
		if (dev != nil) {
			add_dev(dev);
			say("redwood: sb_metal=1: registered AliothMetalDevice in SpringBoard\n");
		} else {
			say("redwood: sb_metal=1: failed to init AliothMetalDevice (cls=%p)\n", cls);
		}
	});
}

static void
sb_listener_fix(void)
{
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		(void)dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_NOW);
		Class internal = objc_getClass("MTLSharedEventListenerInternal");
		Method with_queue = internal ? class_getInstanceMethod(internal, sel_registerName("initWithDispatchQueue:")) : NULL;
		Method plain = internal ? class_getInstanceMethod(internal, sel_registerName("init")) : NULL;

		if (with_queue == NULL || plain == NULL ||
		    class_getInstanceVariable(internal, "_dispatchQueue") == NULL ||
		    class_getInstanceVariable(internal, "_notificationPort") == NULL) {
			return;
		}
		method_setImplementation(with_queue, (IMP)sb_listener_init_queue);
		method_setImplementation(plain, (IMP)sb_listener_init);
		say("redwood: SpringBoard MTLSharedEventListenerInternal fixed (avoiding e00002c7)\n");
	});
}

static void
prewarm_orb_view_shaders(id self, SEL selector)
{
	static int skip = -1;
	id (*create)(void) = (id (*)(void))dlsym(RTLD_DEFAULT, "MTLCreateSystemDefaultDevice");
	id device = create ? create() : nil;

	sb_listener_fix();
	if (skip < 0) {
		skip = boot_arg_is_set("siri_orb=0");
	}
	if (create == NULL) {
		say("redwood: Siri's orb: MTLCreateSystemDefaultDevice is not even a symbol here\n");
	} else {
		say("redwood: Siri's orb prewarms its shaders; MTLCreateSystemDefaultDevice() = %s\n",
		    device ? object_getClassName(device) : "nil");
	}
	if (skip) {
		say("redwood: Siri's orb: the prewarm is skipped (siri_orb=0), so what follows is the next wall\n");
		return;
	}
	original_prewarm_orb_view_shaders(self, selector);
	say("redwood: Siri's orb: the prewarm RETURNED -- it did not abort this time\n");
}

/*
 * SiriUIActivation arrives only when SpringBoard first wants Siri, which is after everything else
 * this library replaces at startup. So this waits for the class rather than for a named image: the
 * notifier runs once per image already loaded and once per image afterwards, and the first time the
 * class is there the replacement goes in.
 */
/* ---- flashlight capability for SpringBoard / Control Center when /dev/redwood-torch exists ---- */

static CFTypeRef (*real_sb_MGCopyAnswer)(CFStringRef key);
static BOOL (*real_sb_MGGetBoolAnswer)(CFStringRef key);
static BOOL (*orig_avfl_has_flashlight)(id self, SEL _cmd);
static bool sb_avfl_hooked;

static bool
torch_device_present(void)
{
	return access("/dev/redwood-torch", F_OK) == 0 || access("/dev/hakios-torch", F_OK) == 0;
}

static bool
is_flash_mg_key(CFStringRef key)
{
	return key != NULL && (CFStringCompare(key, CFSTR("camera-flash"), 0) == kCFCompareEqualTo ||
	    CFStringCompare(key, CFSTR("FlashlightCapability"), 0) == kCFCompareEqualTo);
}

static CFTypeRef
hook_sb_MGCopyAnswer(CFStringRef key)
{
	if (torch_device_present() && is_flash_mg_key(key)) {
		return CFRetain(kCFBooleanTrue);
	}
	return real_sb_MGCopyAnswer ? real_sb_MGCopyAnswer(key) : NULL;
}

static BOOL
hook_sb_MGGetBoolAnswer(CFStringRef key)
{
	if (torch_device_present() && is_flash_mg_key(key)) {
		return YES;
	}
	return real_sb_MGGetBoolAnswer ? real_sb_MGGetBoolAnswer(key) : NO;
}

static BOOL
hook_avfl_has_flashlight(id self, SEL _cmd)
{
	if (torch_device_present()) {
		return YES;
	}
	return orig_avfl_has_flashlight ? orig_avfl_has_flashlight(self, _cmd) : NO;
}

static void
sb_rebind_mg(const struct mach_header *mh, intptr_t img_slide)
{
	Dl_info dli = { 0 };
	if (dladdr(mh, &dli) && dli.dli_fname != NULL &&
	    (strstr(dli.dli_fname, "libredwood") || strstr(dli.dli_fname, "libhakios") ||
	     strstr(dli.dli_fname, "libMobileGestalt"))) {
		return;
	}
	if (mh == NULL || mh->magic != MH_MAGIC_64) {
		return;
	}
	const struct mach_header_64 *mh64 = (const struct mach_header_64 *)mh;
	uintptr_t cur = (uintptr_t)mh64 + sizeof(struct mach_header_64);
	const struct segment_command_64 *linkedit_seg = NULL;
	const struct symtab_command *symtab_cmd = NULL;
	const struct dysymtab_command *dysymtab_cmd = NULL;
	for (uint32_t i = 0; i < mh64->ncmds; i++) {
		const struct load_command *lc = (const struct load_command *)cur;
		if (lc->cmd == LC_SEGMENT_64) {
			const struct segment_command_64 *seg = (const struct segment_command_64 *)lc;
			if (strcmp(seg->segname, SEG_LINKEDIT) == 0) linkedit_seg = seg;
		} else if (lc->cmd == LC_SYMTAB) {
			symtab_cmd = (const struct symtab_command *)lc;
		} else if (lc->cmd == LC_DYSYMTAB) {
			dysymtab_cmd = (const struct dysymtab_command *)lc;
		}
		cur += lc->cmdsize;
	}
	if (!linkedit_seg || !symtab_cmd || !dysymtab_cmd || dysymtab_cmd->nindirectsyms == 0) {
		return;
	}
	uintptr_t linkedit_base = (uintptr_t)img_slide + linkedit_seg->vmaddr - linkedit_seg->fileoff;
	const struct nlist_64 *symtab = (const struct nlist_64 *)(linkedit_base + symtab_cmd->symoff);
	const char *strtab = (const char *)(linkedit_base + symtab_cmd->stroff);
	const uint32_t *indirect_symtab = (const uint32_t *)(linkedit_base + dysymtab_cmd->indirectsymoff);
	cur = (uintptr_t)mh64 + sizeof(struct mach_header_64);
	for (uint32_t i = 0; i < mh64->ncmds; i++) {
		const struct load_command *lc = (const struct load_command *)cur;
		if (lc->cmd == LC_SEGMENT_64) {
			const struct segment_command_64 *seg = (const struct segment_command_64 *)lc;
			if (strcmp(seg->segname, SEG_DATA) == 0 || strcmp(seg->segname, "__DATA_CONST") == 0 ||
			    strcmp(seg->segname, "__AUTH") == 0 || strcmp(seg->segname, "__AUTH_CONST") == 0) {
				const struct section_64 *secs =
				    (const struct section_64 *)((uintptr_t)seg + sizeof(struct segment_command_64));
				for (uint32_t s = 0; s < seg->nsects; s++) {
					uint32_t stype = secs[s].flags & SECTION_TYPE;
					if (stype != S_NON_LAZY_SYMBOL_POINTERS && stype != S_LAZY_SYMBOL_POINTERS) continue;
					const uint32_t *indirect_indices = indirect_symtab + secs[s].reserved1;
					void **bindings = (void **)((uintptr_t)img_slide + secs[s].addr);
					uint32_t count = (uint32_t)(secs[s].size / sizeof(void *));
					for (uint32_t j = 0; j < count; j++) {
						uint32_t symidx = indirect_indices[j];
						if (symidx == INDIRECT_SYMBOL_ABS || symidx == INDIRECT_SYMBOL_LOCAL ||
						    symidx == (INDIRECT_SYMBOL_LOCAL | INDIRECT_SYMBOL_ABS) ||
						    symidx >= symtab_cmd->nsyms) continue;
						const char *sname = strtab + symtab[symidx].n_un.n_strx;
						void *rep = NULL;
						if (real_sb_MGCopyAnswer && strcmp(sname, "_MGCopyAnswer") == 0) rep = (void *)hook_sb_MGCopyAnswer;
						else if (real_sb_MGGetBoolAnswer && strcmp(sname, "_MGGetBoolAnswer") == 0) rep = (void *)hook_sb_MGGetBoolAnswer;
						if (rep != NULL && bindings[j] != rep) {
							uintptr_t addr = (uintptr_t)&bindings[j];
							vm_protect(mach_task_self(), addr & ~(uintptr_t)0x3fff, 0x4000, FALSE,
							    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
							bindings[j] = rep;
						}
					}
				}
			}
		}
		cur += lc->cmdsize;
	}
}


static void
sb_install_torch_hooks(void)
{
	if (!sb_avfl_hooked) {
		Class avfl = objc_getClass("AVFlashlight");
		if (avfl != Nil) {
			Method m = class_getClassMethod(avfl, sel_registerName("hasFlashlight"));
			if (m != NULL) {
				orig_avfl_has_flashlight = (BOOL (*)(id, SEL))method_setImplementation(m, (IMP)hook_avfl_has_flashlight);
				sb_avfl_hooked = true;
				say("redwood: torch: +[AVFlashlight hasFlashlight] hooked (dev=%d)\n", torch_device_present());
			}
		}
	}
}

static void
image_added(const struct mach_header *header, intptr_t image_slide)
{
	static bool told;

	sb_rebind_mg(header, image_slide);
	sb_install_torch_hooks();
	if (original_prewarm_orb_view_shaders == NULL && objc_getClass("SiriPresentationViewController") != NULL) {
		original_prewarm_orb_view_shaders = (void (*)(id, SEL))replace_method("SiriPresentationViewController",
		    "prewarmOrbViewShaders", 0x1f0144c30UL, (IMP)prewarm_orb_view_shaders);
		if (!told++) {
			say("redwood: Siri's orb: the prewarm is %s\n",
			    original_prewarm_orb_view_shaders ? "watched" : "NOT watched (the address moved)");
		}
	}
}

static void
layer_filter(id filter, const char *what, int depth)
{
	static const char *const inputs[] = { "inputColorMatrix", "inputRadius", "inputAmount", "inputColor", "inputAngle",
		                              "inputPremultipliedValues", "inputNormalizeEdges", "inputReversed" };
	char line[1024];
	size_t n;

	if (!class_respondsToSelector(object_getClass(filter), sel_registerName("type"))) {
		say("redwood: layers%s: %*s  %s %s\n", layers_of, 2 * depth, "", what, text_of(filter));     /* a name alone */
		return;
	}
	n = (size_t)snprintf(line, sizeof(line), "%s %s \"%s\"%s", what, text_of(SEND(id, filter, "type")),
	    text_of(SEND(id, filter, "name")), SEND(BOOL, filter, "isEnabled") ? "" : " (disabled)");
	for (size_t i = 0; i < sizeof(inputs) / sizeof(inputs[0]) && n < sizeof(line); i++) {
		id key = SEND1(id, objc_getClass("NSString"), "stringWithUTF8String:", const char *, inputs[i]);
		id value = SEND1(id, filter, "valueForKey:", id, key);
		float m[20];

		if (value == NULL) {
			continue;
		}
		if (i == 0 && class_respondsToSelector(object_getClass(value), sel_registerName("CAColorMatrixValue"))) {
			SEND1(void, value, "getValue:", void *, m);
			n += (size_t)snprintf(line + n, sizeof(line) - n, " %s [%.3g %.3g %.3g %.3g %.3g | %.3g %.3g %.3g %.3g %.3g | "
			    "%.3g %.3g %.3g %.3g %.3g | %.3g %.3g %.3g %.3g %.3g]", inputs[i], m[0], m[1], m[2], m[3], m[4], m[5], m[6],
			    m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15], m[16], m[17], m[18], m[19]);
		} else {
			n += (size_t)snprintf(line + n, sizeof(line) - n, " %s %s", inputs[i], text_of(value));
		}
	}
	say("redwood: layers%s: %*s  %s\n", layers_of, 2 * depth, "", line);
}

static void
layer_line(id layer, const char *role, int depth)
{
	struct { double x, y, w, h; } frame = SEND(typeof(frame), layer, "frame");
	const char *class_name = object_getClassName(layer);
	id contents = SEND(id, layer, "contents"), filters = SEND(id, layer, "filters"), mask = SEND(id, layer, "mask");
	id compositing = SEND(id, layer, "compositingFilter"), sublayers = SEND(id, layer, "sublayers");
	id background = SEND(id, layer, "backgroundFilters");
	void *colour = SEND(void *, layer, "backgroundColor");
	char more[1024] = "";
	size_t n = 0;

	if (SEND(BOOL, layer, "isHidden")) {
		n += (size_t)snprintf(more + n, sizeof(more) - n, " HIDDEN");
	}
	if (contents != NULL) {
		id text = (id)CFCopyDescription((CFTypeRef)contents);
		const char *from = text_of(text);
		char flat[300];
		size_t k = 0;

		/*
		 * What a CGImage says about itself runs over several lines -- its colour space, how big
		 * it is, how its pixels are laid out -- and all of that is worth having on the one line,
		 * because the size and the colour space are the first things to look at when a picture
		 * comes out wrong. Every run of spaces and newlines becomes one space.
		 */
		while (from != NULL && *from != 0 && k + 1 < sizeof(flat)) {
			if (*from == ' ' || *from == '\n' || *from == '\t' || *from == '\r') {
				if (k > 0 && flat[k - 1] != ' ') {
					flat[k++] = ' ';
				}
				from++;
				continue;
			}
			flat[k++] = *from++;
		}
		flat[k] = 0;
		n += (size_t)snprintf(more + n, sizeof(more) - n, " contents %s", flat);
		CFRelease((CFTypeRef)text);
	}
	if (contents != NULL && class_respondsToSelector(object_getClass(layer), sel_registerName("contentsMultiplyColor")) &&
	    SEND(void *, layer, "contentsMultiplyColor") != NULL) {
		id text = (id)CFCopyDescription(SEND(void *, layer, "contentsMultiplyColor"));
		const char *numbers = strstr(text_of(text), "( ");

		n += (size_t)snprintf(more + n, sizeof(more) - n, " times %.40s", numbers ? numbers : "?");
		CFRelease((CFTypeRef)text);
	}
	if (colour != NULL) {
		id text = (id)CFCopyDescription(colour);
		const char *numbers = strstr(text_of(text), "( ");

		n += (size_t)snprintf(more + n, sizeof(more) - n, " colour %.40s", numbers ? numbers : "?");
		CFRelease((CFTypeRef)text);
	}
	if (strcmp(class_name, "CAPortalLayer") == 0) {
		n += (size_t)snprintf(more + n, sizeof(more) - n, " PORTAL of %p%s%s", (void *)SEND(id, layer, "sourceLayer"),
		    SEND(BOOL, layer, "hidesSourceLayer") ? " (hides it)" : "", SEND(BOOL, layer, "matchesOpacity") ? " (its opacity)" : "");
	} else if (strcmp(class_name, "CABackdropLayer") == 0) {
		n += (size_t)snprintf(more + n, sizeof(more) - n, " BACKDROP group \"%s\" scale %g%s", text_of(SEND(id, layer, "groupName")),
		    SEND(double, layer, "scale"), SEND(BOOL, layer, "captureOnly") ? " (capture only)" : "");
	} else if (strcmp(class_name, "CAGradientLayer") == 0) {
		struct { double x, y; } from = SEND(typeof(from), layer, "startPoint"), to = SEND(typeof(to), layer, "endPoint");
		id colours = SEND(id, layer, "colors");

		n += (size_t)snprintf(more + n, sizeof(more) - n, " GRADIENT %s from %g,%g to %g,%g at %.40s:", text_of(SEND(id, layer, "type")),
		    from.x, from.y, to.x, to.y, text_of(SEND(id, layer, "locations")));
		for (long i = 0; colours != NULL && i < SEND(long, colours, "count") && n < sizeof(more); i++) {
			id text = (id)CFCopyDescription((CFTypeRef)SEND1(id, colours, "objectAtIndex:", long, i));
			const char *numbers = strstr(text_of(text), "( ");

			n += (size_t)snprintf(more + n, sizeof(more) - n, " %.30s", numbers ? numbers : "?");
			CFRelease((CFTypeRef)text);
		}
	} else if (strcmp(class_name, "CAShapeLayer") == 0) {
		void *stroke = SEND(void *, layer, "strokeColor"), *fill = SEND(void *, layer, "fillColor");
		id text_stroke = stroke ? (id)CFCopyDescription(stroke) : NULL, text_fill = fill ? (id)CFCopyDescription(fill) : NULL;
		const char *ns = text_stroke ? strstr(text_of(text_stroke), "( ") : NULL, *nf = text_fill ? strstr(text_of(text_fill), "( ") : NULL;

		n += (size_t)snprintf(more + n, sizeof(more) - n, " SHAPE line %g stroke %.30s fill %.30s ends %g-%g", SEND(double, layer,
		    "lineWidth"), ns ? ns : "-", nf ? nf : "-", SEND(double, layer, "strokeStart"), SEND(double, layer, "strokeEnd"));
		if (text_stroke != NULL) {
			CFRelease((CFTypeRef)text_stroke);
		}
		if (text_fill != NULL) {
			CFRelease((CFTypeRef)text_fill);
		}
	} else if (strcmp(class_name, "CALayerHost") == 0) {
		n += (size_t)snprintf(more + n, sizeof(more) - n, " HOST of context %#x%s%s", SEND(unsigned, layer, "contextId"),
		    SEND(BOOL, layer, "inheritsSecurity") ? " (inherits security)" : "",
		    SEND(BOOL, layer, "rendersAsynchronously") ? " (asynchronously)" : "");
	}
	{
		/* the view a layer belongs to, which is the only thing that names a layer UIKit left
		   unnamed -- and the switcher's wash of wallpaper is such a layer */
		id delegate = SEND(id, layer, "delegate");

		if (delegate != NULL) {
			n += (size_t)snprintf(more + n, sizeof(more) - n, " of %s", object_getClassName(delegate));
		}
	}
	{
		id keys = SEND(id, layer, "animationKeys");

		if (SEND(BOOL, layer, "shouldRasterize")) {
			n += (size_t)snprintf(more + n, sizeof(more) - n, " RASTERIZED");
		}
		for (long i = 0; keys != NULL && i < SEND(long, keys, "count") && n < sizeof(more); i++) {
			n += (size_t)snprintf(more + n, sizeof(more) - n, "%s%s", i == 0 ? " ANIMATIONS " : ",",
			    text_of(SEND1(id, keys, "objectAtIndex:", long, i)));
		}
	}
	say("redwood: layers%s: %*s%s%s %p \"%s\" %g,%g %gx%g opacity %g%s\n", layers_of, 2 * depth, "", role, class_name, (void *)layer,
	    text_of(SEND(id, layer, "name")), frame.x, frame.y, frame.w, frame.h, (double)SEND(float, layer, "opacity"), more);
	for (long i = 0; filters != NULL && i < SEND(long, filters, "count"); i++) {
		layer_filter(SEND1(id, filters, "objectAtIndex:", long, i), "filter", depth);
	}
	for (long i = 0; background != NULL && i < SEND(long, background, "count"); i++) {
		layer_filter(SEND1(id, background, "objectAtIndex:", long, i), "background filter", depth);
	}
	if (compositing != NULL) {
		layer_filter(compositing, "compositing filter", depth);
	}
	if (mask != NULL) {
		layer_line(mask, "MASK ", depth + 1);
	}
	for (long i = 0; sublayers != NULL && i < SEND(long, sublayers, "count"); i++) {
		layer_line(SEND1(id, sublayers, "objectAtIndex:", long, i), "", depth + 1);
	}
}

/* Every WKWebView under a view: whether WebKit takes it for one in the background, its web process and whether that answers. */
static void
web_views(id view, int depth)
{
	Class web = objc_getClass("WKWebView");
	id subviews;
	bool is_web = false;

	if (view == NULL || depth > 40) {
		return;
	}

	for (Class c = object_getClass(view); web != NULL && c != NULL && !is_web; c = class_getSuperclass(c)) {
		is_web = c == web;
	}
	if (is_web) {
		SEL background = sel_registerName("_isBackground"), pid = sel_registerName("_webProcessIdentifier");
		SEL responsive = sel_registerName("_webProcessIsResponsive");

		say("redwood: layers%s: a WKWebView %p: in the background %s, web process %d, responsive %s, in a window %s, hidden %s\n",
		    layers_of, (void *)view, class_respondsToSelector(object_getClass(view), background) ?
		    (SEND(BOOL, view, "_isBackground") ? "YES" : "no") : "?", class_respondsToSelector(object_getClass(view), pid) ?
		    SEND(int, view, "_webProcessIdentifier") : -1, class_respondsToSelector(object_getClass(view), responsive) ?
		    (SEND(BOOL, view, "_webProcessIsResponsive") ? "yes" : "NO") : "?", SEND(id, view, "window") ? "yes" : "NO",
		    SEND(BOOL, view, "isHidden") ? "YES" : "no");
	}
	subviews = SEND(id, view, "subviews");
	for (long i = 0; subviews != NULL && i < SEND(long, subviews, "count"); i++) {
		web_views(SEND1(id, subviews, "objectAtIndex:", long, i), depth + 1);
	}
}

static void
layers(void)
{
	Class window = objc_getClass("UIWindow");
	SEL all = sel_registerName("allWindowsIncludingInternalWindows:onlyVisibleWindows:");
	id windows = window && class_getClassMethod(window, all) ? ((id (*)(Class, SEL, BOOL, BOOL))objc_msgSend)(window, all, 1, 1) : NULL;
	id application = SEND(id, objc_getClass("UIApplication"), "sharedApplication");
	id authentication = application && class_respondsToSelector(object_getClass(application),
	    sel_registerName("authenticationController")) ? SEND(id, application, "authenticationController") : NULL;

	say("redwood: layers%s: %ld windows\n", layers_of, windows ? SEND(long, windows, "count") : 0L);
	if (authentication != NULL) {
		say("redwood: layers: the user is %sauthenticated, %s passcode, the display %sin secure mode\n",
		    SEND(BOOL, authentication, "isAuthenticated") ? "" : "NOT ", SEND(BOOL, authentication, "hasPasscodeSet") ? "a" : "no",
		    SEND(BOOL, authentication, "inSecureDisplayMode") ? "" : "not ");
	}
	for (long i = 0; windows != NULL && i < SEND(long, windows, "count"); i++) {
		id w = SEND1(id, windows, "objectAtIndex:", long, i);
		id scene = class_respondsToSelector(object_getClass(w), sel_registerName("windowScene")) ? SEND(id, w, "windowScene") : NULL;
		id context = class_respondsToSelector(object_getClass(w), sel_registerName("_boundContext")) ? SEND(id, w, "_boundContext") : NULL;

		say("redwood: layers%s: window %s level %g, context %#x (%ssecure, %u commits), scene %s (activation state %ld)\n",
		    layers_of, object_getClassName(w), SEND(double, w, "windowLevel"), context ? SEND(unsigned, context, "contextId") : 0,
		    context && SEND(BOOL, context, "isSecure") ? "" : "not ", context ? (unsigned)SEND(unsigned long long, context, "commitId") : 0,
		    scene ? text_of(SEND(id, scene, "_persistenceIdentifier")) : "none", scene ? SEND(long, scene, "activationState") : -1L);
		layer_line(SEND(id, w, "layer"), "", 1);
	}
	if (application != NULL) {
		say("redwood: layers%s: the application's state %ld (0 active, 1 inactive, 2 in the background)\n", layers_of,
		    SEND(long, application, "applicationState"));
	}
	for (long i = 0; windows != NULL && i < SEND(long, windows, "count"); i++) {
		web_views(SEND1(id, windows, "objectAtIndex:", long, i), 0);
	}
	say("redwood: layers%s: end\n", layers_of);
}

/*
 * The switcher of running applications, on the notification com.redwood.switcher (rwtouch notify).
 * A drag up from the bottom edge is the way to it on a phone, but the touches a script puts in do
 * not reach iOS's system gestures -- nothing comes of such a drag, not even going home -- and two
 * presses of the home button only go home (there is no home button on a phone of this shape, and
 * what is sent as one goes home and no more). SpringBoard opens it itself for anything that is
 * not a gesture (a hardware keyboard, accessibility): SBMainSwitcherControllerCoordinator, which
 * is one for the whole program, takes "activate the main switcher not interactively, from this
 * source". The source is an analytics label; zero is "none", which is what the ones that have no
 * gesture behind them pass.
 * As it stands this is not enough: with three applications running it answers that it took the
 * request (source 0, animated and not animated alike) and the screen does not change -- the
 * application in front stays, and SpringBoard says nothing more. So the switcher still cannot be
 * reached from a script; what is left to try is the transition with a window scene
 * (_activateSwitcherValidatorWithEventLabel:animated:windowScene:), which is what its own
 * gestures use.
 */
static void
switcher(void)
{
	Class coordinator = objc_getClass("SBMainSwitcherControllerCoordinator");
	SEL activate = sel_registerName("activateMainSwitcherNoninteractivelyWithSource:animated:");
	id shared = coordinator != NULL ? SEND(id, coordinator, "sharedInstance") : NULL;
	Method method = shared != NULL ? class_getInstanceMethod(object_getClass(shared), activate) : NULL;

	if (method == NULL) {
		say("redwood: the switcher: %s has no %s\n",
		    coordinator != NULL ? "SBMainSwitcherControllerCoordinator" : "nothing", sel_getName(activate));
		return;
	}
	say("redwood: the switcher: opening it (%s, %s)\n", object_getClassName(shared),
	    method_getTypeEncoding(method) != NULL ? method_getTypeEncoding(method) : "?");
	/*
	 * It answers whether it took the request. The source is an analytics label and not every one
	 * of them is allowed from every state, so they are tried in turn until one is taken.
	 */
	/*
	 * Not animated: the animated one is taken and then nothing comes of it -- the transition it
	 * starts is the gesture's to carry, and there is no gesture here.
	 */
	for (long source = 0; source < 10; source++) {
		BOOL taken = ((BOOL (*)(id, SEL, long, BOOL))objc_msgSend)(shared, activate, source, NO);

		say("redwood: the switcher: from source %ld: %s\n", source, taken ? "taken" : "refused");
		if (taken) {
			return;
		}
	}
}

/*
 * Control Center's glyphs whole from its first frames. Its modules and their parts fade in as it
 * comes down: opacity animations, mostly springs that take up to a second to settle at 1. While a
 * layer's opacity is below 1, the window server's OpenGL ES renderer draws the vibrant glyphs in it
 * from a flattened copy that lacks the strokes composited against what is behind them, and draws them
 * whole only at full opacity: the strokes of the media controls, orientation lock, screen mirroring
 * and Focus came in only when the springs had settled, at the end of the presentation. (On an iPhone
 * they are whole all along.) So in Control Center's window an opacity animation is replaced with an
 * eased-out fade of cc_fade=MS between the same values: the modules still fade in and out, and are at
 * full opacity, glyphs whole, after a few frames. Off by default (iOS's own animations stay as they
 * are; the real fix belongs in the drawing, not in the animations): a workaround, for checks only.
 */
#define CC_FADE_MS      0
static void (*original_add_animation_cc)(id self, SEL selector, id animation, id key);
static double cc_fade_s = CC_FADE_MS / 1000.0;
static unsigned cc_fades;

static bool
in_control_center(id layer)
{
	for (int depth = 0; layer != NULL && depth < 64; depth++) {
		id delegate = SEND(id, layer, "delegate");

		if (delegate != NULL && strcmp(object_getClassName(delegate), "SBControlCenterWindow") == 0) {
			return true;
		}
		layer = SEND(id, layer, "superlayer");
	}
	return false;
}

static void
add_animation_cc(id self, SEL selector, id animation, id key)
{
	Class basic = objc_getClass("CABasicAnimation");
	id path = animation != NULL && class_respondsToSelector(object_getClass(animation), sel_registerName("keyPath")) ?
	    SEND(id, animation, "keyPath") : NULL;

	if (path != NULL && strcmp(text_of(path), "opacity") == 0 &&
	    class_respondsToSelector(object_getClass(animation), sel_registerName("fromValue")) && in_control_center(self)) {
		id fade = SEND1(id, basic, "animationWithKeyPath:", id, path);
		id ease = SEND1(id, objc_getClass("CAMediaTimingFunction"), "functionWithName:", id,
		    SEND1(id, objc_getClass("NSString"), "stringWithUTF8String:", const char *, "easeOut"));

		SEND1(void, fade, "setFromValue:", id, SEND(id, animation, "fromValue"));
		SEND1(void, fade, "setToValue:", id, SEND(id, animation, "toValue"));
		SEND1(void, fade, "setByValue:", id, SEND(id, animation, "byValue"));
		SEND1(void, fade, "setAdditive:", BOOL, SEND(BOOL, animation, "isAdditive"));
		SEND1(void, fade, "setBeginTime:", double, SEND(double, animation, "beginTime"));
		SEND1(void, fade, "setFillMode:", id, SEND(id, animation, "fillMode"));
		SEND1(void, fade, "setRemovedOnCompletion:", BOOL, SEND(BOOL, animation, "isRemovedOnCompletion"));
		SEND1(void, fade, "setDelegate:", id, SEND(id, animation, "delegate"));
		SEND1(void, fade, "setDuration:", double, cc_fade_s);
		SEND1(void, fade, "setTimingFunction:", id, ease);
		if (cc_fades++ < 3) {
			say("redwood: Control Center: an opacity animation of %.3f s (%s) made a fade of %.3f s\n",
			    SEND(double, animation, "duration"), object_getClassName(animation), cc_fade_s);
		}
		animation = fade;
	}
	original_add_animation_cc(self, selector, animation, key);
}

static void
control_center_fades(const char *arguments)
{
	const char *setting = strstr(arguments, "cc_fade=");
	Method add = class_getInstanceMethod(objc_getClass("CALayer"), sel_registerName("addAnimation:forKey:"));

	if (setting != NULL) {
		cc_fade_s = atof(setting + 8) / 1000.0;
	}
	if (cc_fade_s <= 0 || add == NULL) {
		return;
	}
	original_add_animation_cc = (void (*)(id, SEL, id, id))method_getImplementation(add);
	method_setImplementation(add, (IMP)add_animation_cc);
}

/*
 * Open the tweak loader of the package manager's prefix, when there is one. Nothing here depends on
 * it: without a prefix (or without ElleKit in it) the file is not there and this does nothing.
 */
#define REDWOOD_TWEAK_LOADER    "/redwood/lib/libredwood-tweaks.dylib"

static void
load_tweaks(void)
{
	struct stat st;

	if (stat("/var/jb/usr/lib/TweakInject", &st) != 0) {
		return;                 /* no package manager's prefix here, so no tweaks */
	}
	if (dlopen(REDWOOD_TWEAK_LOADER, RTLD_NOW | RTLD_GLOBAL) == NULL) {
		say("redwood: the tweak loader %s: %s\n", REDWOOD_TWEAK_LOADER, dlerror());
	} else {
		say("redwood: tweaks: %s opened\n", REDWOOD_TWEAK_LOADER);
	}
}


/* ---- disable tap-to-wake and background/notification auto-wake ----------------------------------- */

static volatile uint64_t last_power_button_ns;
static volatile bool display_turned_off_once;

static void
note_power_button_press(void)
{
	last_power_button_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static bool
power_wake_allowed(void)
{
	if (!display_turned_off_once) {
		return true;
	}
	uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	uint64_t last = last_power_button_ns;
	return last != 0 && now >= last && (now - last) <= 3000000000ULL;
}

static void (*orig_lock_button_down)(id self, SEL _cmd, id recognizer);
static void (*orig_lock_single_press)(id self, SEL _cmd, id recognizer);
static BOOL (*orig_is_tap_to_wake)(id self, SEL _cmd);
static void (*orig_note_digitizer)(id self, SEL _cmd, BOOL disabled, BOOL tap_to_wake, long mode);
static BOOL (*orig_should_turn_on)(id self, SEL _cmd, long source);
static void (*orig_turn_on_screen)(id self, SEL _cmd, long source);
static void (*orig_undim_from_source)(id self, SEL _cmd, long source);
static void (*orig_fade_out_lock)(id self, SEL _cmd, int source);
static void (*orig_set_bl_state)(id self, SEL _cmd, long state, long source);
static void (*orig_set_bl_state_anim)(id self, SEL _cmd, long state, long source, BOOL anim, id comp);
static BOOL (*orig_screen_is_on)(id self, SEL _cmd);
static long (*orig_bl_state_get)(id self, SEL _cmd);

static bool
sb_screen_is_off(id bl)
{
	return orig_screen_is_on != NULL ? !orig_screen_is_on(bl, sel_registerName("screenIsOn")) : false;
}

static void
hook_lock_button_down(id self, SEL _cmd, id recognizer)
{
	note_power_button_press();
	if (orig_lock_button_down) {
		orig_lock_button_down(self, _cmd, recognizer);
	}
}

static void
hook_lock_single_press(id self, SEL _cmd, id recognizer)
{
	note_power_button_press();
	if (orig_lock_single_press) {
		orig_lock_single_press(self, _cmd, recognizer);
	}
}

static BOOL
hook_is_tap_to_wake(__unused id self, __unused SEL _cmd)
{
	return NO;
}

static void
hook_note_digitizer(id self, SEL _cmd, BOOL disabled, __unused BOOL tap_to_wake, long mode)
{
	if (orig_note_digitizer) {
		orig_note_digitizer(self, _cmd, disabled, NO, mode);
	}
}

static BOOL
hook_should_turn_on(id self, SEL _cmd, long source)
{
	if (sb_screen_is_off(self) && !power_wake_allowed()) {
		say("redwood: blocked auto-wake shouldTurnOnScreenForBacklightSource(%ld)\n", source);
		return NO;
	}
	return orig_should_turn_on ? orig_should_turn_on(self, _cmd, source) : YES;
}

static void
hook_turn_on_screen(id self, SEL _cmd, long source)
{
	if (sb_screen_is_off(self) && !power_wake_allowed()) {
		say("redwood: blocked auto-wake turnOnScreenFullyWithBacklightSource(%ld)\n", source);
		return;
	}
	if (orig_turn_on_screen) {
		orig_turn_on_screen(self, _cmd, source);
	}
}

static void
hook_undim_from_source(id self, SEL _cmd, long source)
{
	if (sb_screen_is_off(self) && !power_wake_allowed()) {
		say("redwood: blocked auto-wake _undimFromSource(%ld)\n", source);
		return;
	}
	if (orig_undim_from_source) {
		orig_undim_from_source(self, _cmd, source);
	}
}

static void
hook_fade_out_lock(id self, SEL _cmd, int source)
{
	display_turned_off_once = true;
	if (orig_fade_out_lock) {
		orig_fade_out_lock(self, _cmd, source);
	}
}

static void
hook_set_bl_state(id self, SEL _cmd, long state, long source)
{
	/* SBBacklightState: 0=Unknown (forbidden), 1=On, 2=Dim, 3=Off, 4=OffSuspended */
	if (state >= 3) {
		display_turned_off_once = true;
	} else if ((state == 1 || state == 2) && sb_screen_is_off(self) && !power_wake_allowed()) {
		say("redwood: blocked auto-wake setBacklightState(%ld, source=%ld)\n", state, source);
		return;
	}
	if (orig_set_bl_state) {
		orig_set_bl_state(self, _cmd, state, source);
	}
}

static void
hook_set_bl_state_anim(id self, SEL _cmd, long state, long source, BOOL anim, id comp)
{
	if (state >= 3) {
		display_turned_off_once = true;
	} else if ((state == 1 || state == 2) && sb_screen_is_off(self) && !power_wake_allowed()) {
		say("redwood: blocked auto-wake setBacklightStateAnim(%ld, source=%ld, anim=%d)\n", state, source, anim);
		if (orig_set_bl_state_anim) {
			long cur = orig_bl_state_get ? orig_bl_state_get(self, sel_registerName("backlightState")) : 3;
			if (cur < 3) cur = 3;
			orig_set_bl_state_anim(self, _cmd, cur, source, NO, comp);
		}
		return;
	}
	if (orig_set_bl_state_anim) {
		orig_set_bl_state_anim(self, _cmd, state, source, anim, comp);
	}
}

static void
install_power_only_wake_hooks(void)
{
	int tok = 0;
	notify_register_dispatch("com.redwood.button.lock.down", &tok, dispatch_get_main_queue(), ^(__unused int t) {
		note_power_button_press();
	});
	Class lbtn = objc_getClass("SBLockHardwareButton");
	if (lbtn != Nil) {
		Method m_dn = class_getInstanceMethod(lbtn, sel_registerName("buttonDown:"));
		Method m_sp = class_getInstanceMethod(lbtn, sel_registerName("singlePress:"));
		if (m_dn) orig_lock_button_down = (void (*)(id, SEL, id))method_setImplementation(m_dn, (IMP)hook_lock_button_down);
		if (m_sp) orig_lock_single_press = (void (*)(id, SEL, id))method_setImplementation(m_sp, (IMP)hook_lock_single_press);
	}
	Class bl = objc_getClass("SBBacklightController");
	if (bl != Nil) {
		Method m_on = class_getInstanceMethod(bl, sel_registerName("screenIsOn"));
		if (m_on) orig_screen_is_on = (BOOL (*)(id, SEL))method_getImplementation(m_on);
		Method m_cur = class_getInstanceMethod(bl, sel_registerName("backlightState"));
		if (m_cur) orig_bl_state_get = (long (*)(id, SEL))method_getImplementation(m_cur);
		Method m_tap = class_getInstanceMethod(bl, sel_registerName("isTapToWakeEnabled"));
		Method m_dig = class_getInstanceMethod(bl, sel_registerName("_noteDigitizerDisabled:tapToWakeEnabled:disabledDigitizerMode:"));
		Method m_sh = class_getInstanceMethod(bl, sel_registerName("shouldTurnOnScreenForBacklightSource:"));
		Method m_to = class_getInstanceMethod(bl, sel_registerName("turnOnScreenFullyWithBacklightSource:"));
		Method m_ud = class_getInstanceMethod(bl, sel_registerName("_undimFromSource:"));
		Method m_fo = class_getInstanceMethod(bl, sel_registerName("_startFadeOutAnimationFromLockSource:"));
		Method m_st = class_getInstanceMethod(bl, sel_registerName("setBacklightState:source:"));
		Method m_sa = class_getInstanceMethod(bl, sel_registerName("setBacklightState:source:animated:completion:"));
		if (m_tap) orig_is_tap_to_wake = (BOOL (*)(id, SEL))method_setImplementation(m_tap, (IMP)hook_is_tap_to_wake);
		if (m_dig) orig_note_digitizer = (void (*)(id, SEL, BOOL, BOOL, long))method_setImplementation(m_dig, (IMP)hook_note_digitizer);
		if (m_sh) orig_should_turn_on = (BOOL (*)(id, SEL, long))method_setImplementation(m_sh, (IMP)hook_should_turn_on);
		if (m_to) orig_turn_on_screen = (void (*)(id, SEL, long))method_setImplementation(m_to, (IMP)hook_turn_on_screen);
		if (m_ud) orig_undim_from_source = (void (*)(id, SEL, long))method_setImplementation(m_ud, (IMP)hook_undim_from_source);
		if (m_fo) orig_fade_out_lock = (void (*)(id, SEL, int))method_setImplementation(m_fo, (IMP)hook_fade_out_lock);
		if (m_st) orig_set_bl_state = (void (*)(id, SEL, long, long))method_setImplementation(m_st, (IMP)hook_set_bl_state);
		if (m_sa) orig_set_bl_state_anim = (void (*)(id, SEL, long, long, BOOL, id))method_setImplementation(m_sa, (IMP)hook_set_bl_state_anim);
	}
	say("redwood: power-only wake & tap-to-wake-off hooks installed (bl=%p lbtn=%p)\n", bl, lbtn);
}

/* ---- cellular status bar & Control Center from kern.hakios.cell_state -------------------------- */

struct sb_cell_state {
	uint32_t version;
	uint32_t size;
	uint32_t modem_ready;
	uint32_t registered;
	uint32_t radio_tech;
	uint32_t dbm;
	uint32_t bars;
	uint32_t sim_present;
	uint32_t sim_ready;
	uint32_t data_state;
	uint32_t data_address;
	uint32_t data_gateway;
	uint32_t data_mtu;
	uint32_t mcc, mnc;
	uint32_t operator_len;
	char     operator[48];
	uint32_t sms_pending;
	uint32_t ims_data_state;
	uint32_t ims_data_address;
	uint32_t reserved[5];
};

struct sb_voice_state {
	uint32_t version, size, voice_ready, imsa_ready, ims_registered, volte_available;
	uint32_t call_id, call_state, call_dir, call_type, end_cause, seq, number_len;
	char     number[32];
	uint32_t reserved[4];
};

struct sb_sms_state {
	uint32_t version, size, wms_ready, unread_count, total_received, last_send_res, last_send_ref, seq, count;
};

static id   g_sb_aggregator = nil;
static id   g_tel_publisher = nil;
static id   g_tel_data_provider = nil;
static id   g_tel_state_provider = nil;
static id   g_last_tel_data = nil;
static BOOL g_cell_enums_probed = NO;
static BOOL g_domain_arg_is_obj = NO;
static BOOL g_domain_arg_is_tel_ptr = NO;
static uintptr_t g_last_tel_domain_id = UINTPTR_MAX;
static long g_svc_none = 0;
static long g_svc_searching = 1;
static long g_svc_registered = 2;
static long g_net_4g = -1;
static long g_net_lte = -1;

static BOOL (*orig_sb_tel_has_cellular)(id, SEL);
static BOOL (*orig_sb_tel_has_data)(id, SEL);
static BOOL (*orig_st_prov_has_cellular)(id, SEL);
static id   (*orig_st_dp_init)(id, SEL, id, id);
static void (*orig_sb_update_domain)(id, SEL, uintptr_t, id);
static void (*orig_st_pub_set_data_ctx)(id, SEL, id, id);
static void (*orig_st_pub_set_data)(id, SEL, id);

/* The kernel's data gate and its traffic activity (bsd/dev/hakios.cell.c). */
static bool
sb_cell_data_enabled(void)
{
	int value = 1;
	size_t size = sizeof(value);

	if (sysctlbyname("kern.hakios.cellular_data_enabled", &value, &size, NULL, 0) != 0 || size != sizeof(value)) {
		return true;            /* an older kernel: leave data as it was */
	}
	return value != 0;
}

static bool
sb_cell_data_active(void)
{
	int value = 0;
	size_t size = sizeof(value);

	if (sysctlbyname("kern.hakios.cellular_data_active", &value, &size, NULL, 0) != 0 || size != sizeof(value)) {
		return false;
	}
	return value != 0;
}

static bool
sb_cell_read(struct sb_cell_state *out)
{
	size_t sz = sizeof(*out);

	memset(out, 0, sizeof(*out));
	if (sysctlbyname("kern.hakios.cell_state", out, &sz, NULL, 0) != 0) {
		return false;
	}
	return sz >= 56;
}

static void
sb_cell_log_methods(const char *cls_name)
{
	Class c = objc_getClass(cls_name);
	unsigned int mc = 0;
	Method *ml = c ? class_copyMethodList(c, &mc) : NULL;
	char buf[768];
	size_t pos = 0;

	buf[0] = 0;
	for (unsigned int i = 0; i < mc && pos + 64 < sizeof(buf); i++) {
		const char *sn = sel_getName(method_getName(ml[i]));
		int w = snprintf(buf + pos, sizeof(buf) - pos, " %s", sn);
		if (w > 0) {
			pos += (size_t)w < sizeof(buf) - pos ? (size_t)w : sizeof(buf) - pos - 1;
		}
	}
	if (ml) {
		free(ml);
	}
	say("redwood: sb_cell %s (%u):%s\n", cls_name, mc, buf);
}

static void
sb_cell_discover_enums(void)
{
	if (g_cell_enums_probed) {
		return;
	}
	g_cell_enums_probed = YES;
	sb_cell_log_methods("STMutableTelephonyStatusDomainSIMInfo");
	sb_cell_log_methods("STStatusDomainPublisher");
	sb_cell_log_methods("STTelephonyStatusDomainDataProvider");
	sb_cell_log_methods("STTelephonyStatusDomain");
	say("redwood: sb_cell mg cellular-data=%d HasBaseband=%d telephony=%d\n",
	    real_sb_MGGetBoolAnswer ? real_sb_MGGetBoolAnswer(CFSTR("cellular-data")) : -1,
	    real_sb_MGGetBoolAnswer ? real_sb_MGGetBoolAnswer(CFSTR("HasBaseband")) : -1,
	    real_sb_MGGetBoolAnswer ? real_sb_MGGetBoolAnswer(CFSTR("telephony")) : -1);
	{
		Class agg = objc_getClass("SBStatusBarStateAggregator");
		unsigned int ic = 0;
		Ivar *iv = agg ? class_copyIvarList(agg, &ic) : NULL;
		char ibuf[512] = "";
		for (unsigned int i = 0; i < ic; i++) {
			const char *in = ivar_getName(iv[i]);
			if (in && (strstr(in, "tel") || strstr(in, "Tel") || strstr(in, "Domain") || strstr(in, "domain") || strstr(in, "data"))) {
				size_t cur = strlen(ibuf);
				if (cur + 48 < sizeof(ibuf)) snprintf(ibuf + cur, sizeof(ibuf) - cur, " %s", in);
			}
		}
		if (iv) free(iv);
		say("redwood: sb_cell agg ivars:%s\n", ibuf);
	}

	Class simCls = objc_getClass("STMutableTelephonyStatusDomainSIMInfo");
	if (simCls == Nil) {
		return;
	}
	id probe = ((id (*)(id, SEL))objc_msgSend)(((id (*)(id, SEL))objc_msgSend)((id)simCls, sel_registerName("alloc")),
	    sel_registerName("init"));
	if (probe == nil) {
		return;
	}
	SEL setSvc = sel_registerName("setServiceState:");
	SEL setNet = sel_registerName("setDataNetworkType:");
	SEL selDesc = sel_registerName("description");
	SEL selUtf8 = sel_registerName("UTF8String");
	SEL selRel = sel_registerName("release");
	char svcMap[256] = "";
	char netMap[384] = "";

	if (class_getInstanceMethod(simCls, setSvc)) {
		for (long s = 0; s <= 6; s++) {
			((void (*)(id, SEL, long))objc_msgSend)(probe, setSvc, s);
			id d = ((id (*)(id, SEL))objc_msgSend)(probe, selDesc);
			const char *u = d ? ((const char *(*)(id, SEL))objc_msgSend)(d, selUtf8) : "";
			const char *p = strstr(u, "serviceState");
			char tag[36] = "";
			if (p) {
				snprintf(tag, sizeof(tag), "%.32s", p);
				char *nl = strpbrk(tag, ";\n\r");
				if (nl) *nl = 0;
			}
			size_t cur = strlen(svcMap);
			snprintf(svcMap + cur, sizeof(svcMap) - cur, " %ld[%s]", s, tag);
			if (strstr(tag, "= Service]") || (strstr(tag, "Registered") && !strstr(tag, "WithoutCellular"))) {
				g_svc_registered = s;
			} else if (strstr(tag, "Searching")) {
				g_svc_searching = s;
			} else if (strstr(tag, "NoService") || strstr(tag, "None")) {
				g_svc_none = s;
			}
		}
	}
	if (class_getInstanceMethod(simCls, setNet)) {
		for (long t = 0; t <= 16; t++) {
			((void (*)(id, SEL, long))objc_msgSend)(probe, setNet, t);
			id d = ((id (*)(id, SEL))objc_msgSend)(probe, selDesc);
			const char *u = d ? ((const char *(*)(id, SEL))objc_msgSend)(d, selUtf8) : "";
			const char *p = strstr(u, "dataNetworkType");
			char tag[36] = "";
			if (p) {
				snprintf(tag, sizeof(tag), "%.32s", p);
				char *nl = strpbrk(tag, ";\n\r");
				if (nl) *nl = 0;
			}
			size_t cur = strlen(netMap);
			snprintf(netMap + cur, sizeof(netMap) - cur, " %ld[%s]", t, tag);
			if (strstr(tag, "4G")) {
				g_net_4g = t;
			} else if (strstr(tag, "LTE") && g_net_lte < 0) {
				g_net_lte = t;
			}
		}
	}
	((void (*)(id, SEL))objc_msgSend)(probe, selRel);
	say("redwood: sb_cell enums svc=%ld/%ld/%ld (%s) net=4g:%ld lte:%ld (%s)\n",
	    g_svc_none, g_svc_searching, g_svc_registered, svcMap, g_net_4g, g_net_lte, netMap);
}

static void
sb_set_bool(id obj, const char *selname, BOOL v)
{
	SEL s = sel_registerName(selname);
	if (obj && class_getInstanceMethod(object_getClass(obj), s)) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(obj, s, v);
	}
}

static void
sb_set_long(id obj, const char *selname, long v)
{
	SEL s = sel_registerName(selname);
	if (obj && class_getInstanceMethod(object_getClass(obj), s)) {
		((void (*)(id, SEL, long))objc_msgSend)(obj, s, v);
	}
}

static void
sb_set_obj(id obj, const char *selname, id v)
{
	SEL s = sel_registerName(selname);
	if (obj && class_getInstanceMethod(object_getClass(obj), s)) {
		((void (*)(id, SEL, id))objc_msgSend)(obj, s, v);
	}
}

static id
sb_cell_make_sim_info(const struct sb_cell_state *st)
{
	Class simCls = objc_getClass("STMutableTelephonyStatusDomainSIMInfo");
	id sim = simCls ? ((id (*)(id, SEL))objc_msgSend)(((id (*)(id, SEL))objc_msgSend)((id)simCls,
	    sel_registerName("alloc")), sel_registerName("init")) : nil;
	if (sim == nil) {
		return nil;
	}
	bool up = (st->modem_ready != 0 && st->registered == 1);
	bool data_up = (up && st->data_state == 1);
	long svc = up ? g_svc_registered : g_svc_searching;
	unsigned long max_bars = 4;
	unsigned long bars = 0;

	if (up && st->bars != 0xffffffffu) {
		bars = st->bars >= 5 ? 4 : (unsigned long)st->bars;
	}
	long net = 0;
	if (data_up && st->radio_tech == 8) {
		net = (g_net_4g >= 0) ? g_net_4g : (g_net_lte >= 0 ? g_net_lte : 0);
	}
	CFStringRef op = NULL;
	CFStringRef sop = NULL;
	if (up) {
		if (st->mcc == 460 && st->mnc == 11) {
			op = CFSTR("中国电信");
			sop = CFSTR("电信");
			CFRetain(op);
			CFRetain(sop);
		} else if (st->operator_len > 0 && st->operator[0] != 0) {
			op = CFStringCreateWithCString(NULL, st->operator, kCFStringEncodingUTF8);
			if (op) {
				sop = op;
				CFRetain(sop);
			}
		}
		if (!op) {
			op = CFSTR("LTE");
			sop = CFSTR("LTE");
			CFRetain(op);
			CFRetain(sop);
		}
	} else {
		op = CFSTR("正在搜索");
		sop = CFSTR("搜索");
		CFRetain(op);
		CFRetain(sop);
	}

	sb_set_bool(sim, "setSIMPresent:", YES);
	sb_set_long(sim, "setServiceState:", svc);
	sb_set_long(sim, "setCellularServiceState:", svc);
	sb_set_long(sim, "setMaxSignalStrengthBars:", (long)max_bars);
	sb_set_long(sim, "setSignalStrengthBars:", (long)bars);
	sb_set_long(sim, "setDataNetworkType:", net);
	sb_set_bool(sim, "setPreferredForDataConnections:", YES);
	/*
	 * The icon's state is the user's switch: data being attached is not the
	 * same as the user allowing it, and SpringBoard used to redraw from the
	 * modem alone, which is why turning data off never held.
	 */
	bool allowed = sb_cell_data_enabled();

	sb_set_bool(sim, "setProvidingDataConnection", (data_up && allowed) ? YES : NO);
	/*
	 * The up/down arrows mean "packets moved just now". The kernel counts them
	 * (kern.hakios.cellular_data_active), so the item is driven by real traffic
	 * instead of being left unset -- which is why they never appeared.
	 */
	bool active = (data_up && allowed && sb_cell_data_active());
	sb_set_bool(sim, "setDataConnectionActive:", active ? YES : NO);
	sb_set_bool(sim, "setDataActive:", active ? YES : NO);
	sb_set_long(sim, "setDataConnectionActivityType:", active ? 1 : 0);
	sb_set_bool(sim, "setRegisteredWithoutCellular:", NO);
	sb_set_obj(sim, "setServiceDescription:", (id)op);
	sb_set_obj(sim, "setLabel:", (id)op);
	sb_set_obj(sim, "setShortLabel:", (id)sop);
	if (op) CFRelease(op);
	if (sop) CFRelease(sop);
	return sim;
}

static id
sb_cell_patch_domain_data(id data, const struct sb_cell_state *st)
{
	sb_cell_discover_enums();
	id mut = nil;
	if (data && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(data, sel_registerName("respondsToSelector:"),
	    sel_registerName("mutableCopy"))) {
		mut = ((id (*)(id, SEL))objc_msgSend)(data, sel_registerName("mutableCopy"));
	} else {
		Class domMutCls = objc_getClass("STMutableTelephonyStatusDomainData");
		if (domMutCls) {
			mut = ((id (*)(id, SEL))objc_msgSend)(((id (*)(id, SEL))objc_msgSend)((id)domMutCls,
			    sel_registerName("alloc")), sel_registerName("init"));
		}
	}
	if (mut == nil) {
		return nil;
	}
	id sim = sb_cell_make_sim_info(st);
	if (sim != nil) {
		sb_set_obj(mut, "setSIMOneInfo:", sim);
		((void (*)(id, SEL))objc_msgSend)(sim, sel_registerName("release"));
	}
	sb_set_bool(mut, "setCellularRadioCapabilityEnabled:", YES);
	sb_set_bool(mut, "setRadioModuleDead:", NO);
	sb_set_bool(mut, "setDualSIMEnabled:", NO);
	sb_set_bool(mut, "setInactiveSOSEnabled:", NO);
	return mut;
}

static BOOL hook_sb_tel_has_cellular(__unused id self, __unused SEL sel) { return YES; }
static BOOL hook_sb_tel_has_data(__unused id self, __unused SEL sel) { return YES; }
static BOOL hook_st_prov_has_cellular(__unused id self, __unused SEL sel) { return YES; }

static id
hook_st_dp_init(id self, SEL sel, id handle, id prov)
{
	id res = orig_st_dp_init ? orig_st_dp_init(self, sel, handle, prov) : nil;
	if (res != nil) {
		g_tel_data_provider = res;
		Ivar ivPub = class_getInstanceVariable(object_getClass(res), "_telephonyDomainPublisher");
		Ivar ivProv = class_getInstanceVariable(object_getClass(res), "_telephonyStateProvider");
		if (ivPub) g_tel_publisher = object_getIvar(res, ivPub);
		if (ivProv) g_tel_state_provider = object_getIvar(res, ivProv);
		say("redwood: sb_cell dp_init=%p pub=%p sp=%p\n", (void *)res, (void *)g_tel_publisher, (void *)g_tel_state_provider);
	}
	return res;
}

static void
hook_sb_update_domain(id self, SEL sel, uintptr_t arg0, id data)
{
	g_sb_aggregator = self;
	bool is_tel = false;
	static uintptr_t seen_dom[12];
	static unsigned seen_dom_n = 0;

	if (seen_dom_n < 12) {
		bool found = false;
		for (unsigned i = 0; i < seen_dom_n; i++) {
			if (seen_dom[i] == arg0) { found = true; break; }
		}
		if (!found) {
			seen_dom[seen_dom_n++] = arg0;
			say("redwood: sb_cell dom=%#lx -> %s\n", (unsigned long)arg0,
			    (data && (uintptr_t)data > 0x100000000ULL) ? class_getName(object_getClass(data)) : "nil");
		}
	}

	if (g_domain_arg_is_obj) {
		if (arg0 > 0x100000000ULL && CFEqual((CFTypeRef)arg0, CFSTR("telephony"))) {
			is_tel = true;
			g_domain_arg_is_tel_ptr = YES;
			g_last_tel_domain_id = arg0;
		}
	} else if (data != nil && (uintptr_t)data > 0x100000000ULL) {
		Class telDataCls = objc_getClass("STTelephonyStatusDomainData");
		if (telDataCls && ((BOOL (*)(id, SEL, Class))objc_msgSend)(data,
		    sel_registerName("isKindOfClass:"), telDataCls)) {
			is_tel = true;
			g_last_tel_domain_id = arg0;
		}
	}
	if (is_tel) {
		if (g_last_tel_data != data) {
			if (g_last_tel_data) {
				((void (*)(id, SEL))objc_msgSend)(g_last_tel_data, sel_registerName("release"));
			}
			g_last_tel_data = data ? ((id (*)(id, SEL))objc_msgSend)(data, sel_registerName("retain")) : nil;
		}
		struct sb_cell_state st;
		if (sb_cell_read(&st)) {
			id patched = sb_cell_patch_domain_data(data, &st);
			if (patched != nil) {
				if (orig_sb_update_domain) {
					orig_sb_update_domain(self, sel, arg0, patched);
				}
				((void (*)(id, SEL))objc_msgSend)(patched, sel_registerName("release"));
				return;
			}
		}
	}
	if (orig_sb_update_domain) {
		orig_sb_update_domain(self, sel, arg0, data);
	}
}

static void
hook_st_pub_set_data_ctx(id self, SEL sel, id data, id ctx)
{
	if (strcmp(class_getName(object_getClass(self)), "STTelephonyStatusDomainPublisher") == 0) {
		g_tel_publisher = self;
		struct sb_cell_state st;
		if (sb_cell_read(&st)) {
			id patched = sb_cell_patch_domain_data(data, &st);
			if (patched != nil) {
				if (orig_st_pub_set_data_ctx) {
					orig_st_pub_set_data_ctx(self, sel, patched, ctx);
				}
				((void (*)(id, SEL))objc_msgSend)(patched, sel_registerName("release"));
				return;
			}
		}
	}
	if (orig_st_pub_set_data_ctx) {
		orig_st_pub_set_data_ctx(self, sel, data, ctx);
	}
}

static void
hook_st_pub_set_data(id self, SEL sel, id data)
{
	if (strcmp(class_getName(object_getClass(self)), "STTelephonyStatusDomainPublisher") == 0) {
		g_tel_publisher = self;
		struct sb_cell_state st;
		if (sb_cell_read(&st)) {
			id patched = sb_cell_patch_domain_data(data, &st);
			if (patched != nil) {
				if (orig_st_pub_set_data) {
					orig_st_pub_set_data(self, sel, patched);
				}
				((void (*)(id, SEL))objc_msgSend)(patched, sel_registerName("release"));
				return;
			}
		}
	}
	if (orig_st_pub_set_data) {
		orig_st_pub_set_data(self, sel, data);
	}
}

static void
sb_install_cell_hooks(void)
{
	Class tm = objc_getClass("SBTelephonyManager");
	if (tm) {
		Method m1 = class_getInstanceMethod(tm, sel_registerName("hasCellularTelephony"));
		Method m2 = class_getInstanceMethod(tm, sel_registerName("hasCellularData"));
		if (m1) orig_sb_tel_has_cellular = (BOOL (*)(id, SEL))method_setImplementation(m1, (IMP)hook_sb_tel_has_cellular);
		if (m2) orig_sb_tel_has_data = (BOOL (*)(id, SEL))method_setImplementation(m2, (IMP)hook_sb_tel_has_data);
	}
	Class sp = objc_getClass("STTelephonyStateProvider");
	if (sp) {
		Method m3 = class_getInstanceMethod(sp, sel_registerName("hasCellularTelephony"));
		if (m3) orig_st_prov_has_cellular = (BOOL (*)(id, SEL))method_setImplementation(m3, (IMP)hook_st_prov_has_cellular);
	}
	Class agg = objc_getClass("SBStatusBarStateAggregator");
	const char *m4_enc = "?";
	if (agg) {
		Method m4 = class_getInstanceMethod(agg, sel_registerName("_updateStatusBarForSystemStatusDomainName:data:"));
		if (m4) {
			m4_enc = method_getTypeEncoding(m4);
			char *a2 = method_copyArgumentType(m4, 2);
			g_domain_arg_is_obj = (a2 != NULL && a2[0] == '@');
			if (a2) free(a2);
			orig_sb_update_domain = (void (*)(id, SEL, uintptr_t, id))method_setImplementation(m4, (IMP)hook_sb_update_domain);
		}
	}
	Class pub = objc_getClass("STTelephonyStatusDomainPublisher");
	const char *m5_enc = "?";
	const char *m6_enc = "?";
	if (pub) {
		Method m5 = class_getInstanceMethod(pub, sel_registerName("setData:withContext:"));
		Method m6 = class_getInstanceMethod(pub, sel_registerName("setData:"));
		if (m5) {
			m5_enc = method_getTypeEncoding(m5);
			char *a2 = method_copyArgumentType(m5, 2);
			if (a2 && a2[0] == '@') {
				orig_st_pub_set_data_ctx = (void (*)(id, SEL, id, id))method_setImplementation(m5, (IMP)hook_st_pub_set_data_ctx);
			}
			if (a2) free(a2);
		}
		if (m6) {
			m6_enc = method_getTypeEncoding(m6);
			char *a2 = method_copyArgumentType(m6, 2);
			if (a2 && a2[0] == '@') {
				orig_st_pub_set_data = (void (*)(id, SEL, id))method_setImplementation(m6, (IMP)hook_st_pub_set_data);
			}
			if (a2) free(a2);
		}
	}
	Class dp = objc_getClass("STTelephonyStatusDomainDataProvider");
	if (dp) {
		Method m7 = class_getInstanceMethod(dp, sel_registerName("initWithServerHandle:stateProvider:"));
		if (m7) orig_st_dp_init = (id (*)(id, SEL, id, id))method_setImplementation(m7, (IMP)hook_st_dp_init);
	}
	say("redwood: sb_cell hooks armed (tm=%p sp=%p agg=%p[%s] pub=%p[%s|%s] dp=%p)\n",
	    tm, sp, agg, m4_enc ? m4_enc : "?", pub, m5_enc ? m5_enc : "?", m6_enc ? m6_enc : "?", dp);
}

static void
sb_cell_watch(void)
{
	static uint64_t last_sig = UINT64_MAX;
	dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
	if (!timer) {
		return;
	}
	dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 1 * NSEC_PER_SEC), 1 * NSEC_PER_SEC, 200 * NSEC_PER_MSEC);
	static uint32_t last_vseq = UINT32_MAX, last_sseq = UINT32_MAX;
	dispatch_source_set_event_handler(timer, ^{
		struct sb_voice_state vst;
		size_t vsz = sizeof(vst);
		if (sysctlbyname("kern.hakios.voice_state", &vst, &vsz, NULL, 0) == 0 &&
		    vsz >= 44 && vst.version == 1 && vst.seq != last_vseq) {
			if (last_vseq != UINT32_MAX) {
				notify_post("com.hakios.call.state");
			}
			last_vseq = vst.seq;
		}
		struct sb_sms_state sst;
		size_t ssz = sizeof(sst);
		if (sysctlbyname("kern.hakios.sms_state", &sst, &ssz, NULL, 0) == 0 &&
		    ssz >= sizeof(sst) && sst.version == 1 && sst.seq != last_sseq) {
			if (last_sseq != UINT32_MAX && sst.unread_count > 0) {
				notify_post("com.hakios.sms.received");
			}
			last_sseq = sst.seq;
		}
		struct sb_cell_state st;
		if (!sb_cell_read(&st)) {
			return;
		}
		sb_cell_discover_enums();
		uint64_t sig = ((uint64_t)st.modem_ready << 40) | ((uint64_t)st.registered << 32) |
		    ((uint64_t)(st.radio_tech & 0xff) << 24) | ((uint64_t)(st.bars & 0xff) << 16) |
		    ((uint64_t)(st.data_state & 0xff) << 8) | (uint64_t)(st.sim_present & 0xff);
		if (sig == last_sig) {
			return;
		}
		last_sig = sig;
		say("redwood: sb_cell state -> ready=%u reg=%u tech=%u bars=%u data=%u op=\"%s\" agg=%p pub=%p dom=%#lx\n",
		    st.modem_ready, st.registered, st.radio_tech, st.bars, st.data_state,
		    st.operator, (void *)g_sb_aggregator, (void *)g_tel_publisher, (unsigned long)g_last_tel_domain_id);
		id patched = sb_cell_patch_domain_data(g_last_tel_data, &st);
		if (patched == nil) {
			return;
		}
		id imut = ((id (*)(id, SEL))objc_msgSend)(patched, sel_registerName("copy"));
		id sendObj = imut ? imut : patched;

		if (g_tel_publisher != nil && orig_st_pub_set_data != NULL) {
			orig_st_pub_set_data(g_tel_publisher, sel_registerName("setData:"), sendObj);
		} else if (g_tel_publisher != nil && orig_st_pub_set_data_ctx != NULL) {
			orig_st_pub_set_data_ctx(g_tel_publisher, sel_registerName("setData:withContext:"), sendObj, nil);
		}
		if (g_sb_aggregator != nil) {
			Ivar ivDom = class_getInstanceVariable(object_getClass(g_sb_aggregator), "_telephonyDomain");
			id telDom = ivDom ? object_getIvar(g_sb_aggregator, ivDom) : nil;
			if (telDom != nil) {
				Ivar ivBlkC = class_getInstanceVariable(object_getClass(telDom), "_dataChangedWithContextBlock");
				id blkC = ivBlkC ? object_getIvar(telDom, ivBlkC) : nil;
				Ivar ivBlk = class_getInstanceVariable(object_getClass(telDom), "_dataChangedBlock");
				id blk = ivBlk ? object_getIvar(telDom, ivBlk) : nil;
				if (blkC != nil) {
					((void (^)(id, id))blkC)(sendObj, nil);
				} else if (blk != nil) {
					((void (^)(id))blk)(sendObj);
				}
			}
			if (orig_sb_update_domain != NULL && g_last_tel_domain_id != UINTPTR_MAX) {
				orig_sb_update_domain(g_sb_aggregator, sel_registerName("_updateStatusBarForSystemStatusDomainName:data:"),
				    g_last_tel_domain_id, sendObj);
			}
		}
		if (imut) ((void (*)(id, SEL))objc_msgSend)(imut, sel_registerName("release"));
		((void (*)(id, SEL))objc_msgSend)(patched, sel_registerName("release"));
		if (st.data_state == 1) {
			static bool cell_test_woke = false;
			if (!cell_test_woke) {
				char bargs[1024] = "";
				size_t blen = sizeof(bargs) - 1;
				if (sysctlbyname("kern.bootargs", bargs, &blen, NULL, 0) == 0 && strstr(bargs, "cell_test=1") != NULL) {
					cell_test_woke = true;
					note_power_button_press();
					Class blc = objc_getClass("SBBacklightController");
					id bl = blc ? ((id (*)(id, SEL))objc_msgSend)((id)blc, sel_registerName("sharedInstance")) : nil;
					if (bl && orig_turn_on_screen) {
						orig_turn_on_screen(bl, sel_registerName("turnOnScreenFullyWithBacklightSource:"), 1);
					}
					unlock();
					dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC),
					    dispatch_get_global_queue(0, 0), ^{
						extern char **environ;
						char *argv[] = { "/redwood/bin/rwtouch", "swipe", "0.85", "0.02", "0.85", "0.45", "200", NULL };
						pid_t pid = 0;
						int rst = 0;
						if (posix_spawn(&pid, argv[0], NULL, NULL, argv, environ) == 0) {
							waitpid(pid, &rst, 0);
						}
						say("redwood: sb_cell test woke & pulled Control Center\n");
					});
				}
			}
		}
	});
	dispatch_resume(timer);
}

__attribute__((constructor))
static void
redwood_springboard_init(void)
{
	const char *name = getprogname();
	size_t length = 0;
	IMP activation, snapshot_format, battery_lvl, battery_st, poster_switcher;
	int token;

	if (name == NULL) {
		return;
	}
	if (strcmp(name, "SpringBoard") != 0) {
		static char who[64];

		snprintf(who, sizeof(who), " of %s", name);
		layers_of = who;
		if ((say_fd = open("/dev/console", O_WRONLY | O_NOCTTY)) < 0) {
			say_fd = 2;
		}
		say("redwood: in %s[%d]: its layers are said on the notification com.redwood.layers\n", name, getpid());
		notify_register_dispatch("com.redwood.layers", &token, dispatch_get_main_queue(), ^(__unused int t) {
			layers();
		});
		return;
	}
	/*
	 * Chinese, before anything else in SpringBoard reads a language.
	 *
	 * CFPreferences is what Foundation and SpringBoard ask for AppleLanguages, and the answer is
	 * cached the first time it is read -- by the time this constructor runs the process has
	 * already read it, and a file written now would only take effect on the next boot. So the
	 * search list is set in the process itself: everything SpringBoard creates from here on
	 * (its own bundles, the applications it launches through FrontBoard, alerts, the setup
	 * screens) resolves zh-Hans first and falls back to English.
	 *
	 * Both keys are written because the two are asked for separately: AppleLanguages for the
	 * strings, AppleLocale for dates, numbers and the 12/24-hour clock. Writing them here does
	 * not touch the plists in /var/mobile/Library/Preferences -- those carry the same values so
	 * that the next boot starts in Chinese too, and a user who changes the language in Settings
	 * overwrites them and is not fought by this.
	 */
	{
		/*
		 * zh_CN first: that is the name this build's bundles actually carry
		 * (zh_CN.lproj, thirty-three of them; there is no zh-Hans.lproj and no
		 * zh-Hans-CN anywhere in the system volume). Asking for a name that does
		 * not exist falls through to English for every one of them.
		 */
		CFStringRef languages[4] = {
			CFSTR("zh_CN"), CFSTR("zh-Hans"), CFSTR("en_GB"), CFSTR("en")
		};
		CFArrayRef list = CFArrayCreate(kCFAllocatorDefault, (const void **)languages, 4, &kCFTypeArrayCallBacks);

		if (list != NULL) {
			CFPreferencesSetValue(CFSTR("AppleLanguages"), list, kCFPreferencesCurrentApplication,
			    kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
			CFPreferencesSetValue(CFSTR("AppleLanguages"), list, CFSTR(".GlobalPreferences"),
			    kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
			CFRelease(list);
		}
		CFPreferencesSetValue(CFSTR("AppleLocale"), CFSTR("zh_CN"), kCFPreferencesCurrentApplication,
		    kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
		CFPreferencesSetValue(CFSTR("AppleLocale"), CFSTR("zh_CN"), CFSTR(".GlobalPreferences"),
		    kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
		CFPreferencesAppSynchronize(kCFPreferencesCurrentApplication);
		CFPreferencesAppSynchronize(CFSTR(".GlobalPreferences"));
		say("redwood: language: zh_CN first (AppleLocale zh_CN)\n");
	}
	/*
	 * The tweaks of the package manager's prefix, if one is installed: ElleKit's loader
	 * (/var/jb/usr/lib/TweakLoader.dylib) reads /var/jb/usr/lib/TweakInject and opens the tweaks
	 * whose Filter names this process. The kernel could insert it as well (etc/inject.conf), but
	 * only one inserted library per program is reliable here, and SpringBoard's is this one; so
	 * this one opens it, the way a jailbreak's own hook does.
	 */

	load_tweaks();
	/*
	 * Everything the Metal driver says, it says with printf, and SpringBoard's standard output
	 * goes nowhere -- so inside this process every refusal our driver prints has been invisible.
	 * That is not a small blindness: the boot of 22 October showed SpringBoard dying in Siri's
	 * orb with MTLCreateSystemDefaultDevice() answering RedwoodMetalDevice, which means our
	 * device was there and refused something, and the sentence naming what was written to a
	 * file descriptor that is closed. Pointing stdout at stderr, which IS the console here, is
	 * the whole fix and it costs nothing: the driver keeps its printf, and we get to read it.
	 */
	if (dup2(say_fd, 1) < 0) {
		say("redwood: stdout could not be pointed at the console; the driver's own lines stay lost\n");
	}
	/*
	 * And unbuffered, which is the half of this that is easy to leave out and would waste the
	 * boot it is meant to serve: stdio chose its buffering when stdout was still going nowhere,
	 * so it is fully buffered, and the process we are trying to hear from ABORTS -- the buffer
	 * would go with it, holding exactly the sentence we wanted.
	 */
	setvbuf(stdout, NULL, _IONBF, 0);
	slide = (uintptr_t)_dyld_get_shared_cache_range(&length) - CACHE_BASE;
	{
		void *mg = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_LAZY);
		if (mg != NULL) {
			real_sb_MGCopyAnswer = (CFTypeRef (*)(CFStringRef))dlsym(mg, "MGCopyAnswer");
			real_sb_MGGetBoolAnswer = (BOOL (*)(CFStringRef))dlsym(mg, "MGGetBoolAnswer");
		}
	}
	sb_listener_fix();
	sb_enable_metal();
	activation = replace_method("SBLockdownManager", "_setupActivationState", 0x1c4bc8dfcUL, (IMP)setup_activation_state);
	_dyld_register_func_for_add_image(image_added);         /* Siri's orb, whose framework comes late */
	original_set_setup_required_reason = (void (*)(id, SEL, long))replace_method("SBSetupManager",
	    "_setSetupRequiredReason:", 0x1c4cdd3a4UL, (IMP)set_setup_required_reason);
	snapshot_format = replace_method_of_kind('+', "XBApplicationSnapshotManifestImpl", "_outputFormatForSnapshot:",
	    0x1f1c91480UL, (IMP)snapshot_output_format);
	plain_vibrancy();
	original_lock_long_press = (void (*)(id, SEL, id))replace_method("SBLockHardwareButton", "longPress:", 0x1c4f6ab44UL,
	    (IMP)lock_long_press);
	poster_switcher = replace_method("SBMainDisplayPolicyAggregator", "_allowsCapabilityPosterSwitcherWithExplanation:",
	    0x1c507e0fcUL, (IMP)poster_switcher_allowed);
	install_power_only_wake_hooks();
	original_switcher_wallpaper_overlay = (void (*)(id, SEL))replace_method("SBAppSwitcherPageView",
	    "_createOrDestroyWallpaperOverlayView", 0x1c4af7860UL, (IMP)switcher_wallpaper_overlay);
	/*
	 * Battery hooks on UIDevice: these are the methods every app and SpringBoard itself calls, so
	 * hooking them here in the SpringBoard process covers both the status bar and any app that
	 * reads [UIDevice currentDevice].batteryLevel. The addresses are for iOS 16.5 (20F66).
	 */
	original_battery_level = (float (*)(id, SEL))replace_method("UIDevice", "batteryLevel", 0x1897021b0UL, (IMP)battery_level);
	original_battery_state = (long (*)(id, SEL))replace_method("UIDevice", "batteryState", 0x189209794UL, (IMP)battery_state);
	original_battery_view_shows_percentage = (BOOL (*)(id, SEL))replace_method("_UIBatteryView", "showsPercentage",
	    0x189a9370cUL, (IMP)battery_view_shows_percentage);
	original_battery_view_set_shows_percentage = (void (*)(id, SEL, BOOL))replace_method("_UIBatteryView", "setShowsPercentage:",
	    0x18926e150UL, (IMP)battery_view_set_shows_percentage);
	original_battery_view_should_show_bolt = (BOOL (*)(id, SEL))replace_method("_UIBatteryView", "_shouldShowBolt",
	    0x189203e28UL, (IMP)battery_view_should_show_bolt);
	original_battery_view_charge_percent = (double (*)(id, SEL))replace_method("_UIBatteryView", "chargePercent",
	    0x189a935d8UL, (IMP)battery_view_charge_percent);
	original_battery_view_set_charge_percent = (void (*)(id, SEL, double))replace_method("_UIBatteryView", "setChargePercent:",
	    0x18928d310UL, (IMP)battery_view_set_charge_percent);
	original_ring_charging_level = (double (*)(id, SEL))replace_method("CSBatteryChargingRingView", "batteryChargingLevel",
	    0x1c48c2cf4UL, (IMP)ring_charging_level);
	battery_lvl = (IMP)original_battery_level;
	battery_st  = (IMP)original_battery_state;
	say("redwood: SpringBoard: activation %s, setup assistant %s, application snapshots %s, the side button's long press %s, "
	    "battery level %s, battery state %s, poster switcher %s\n",
	    activation ? "answered here" : "NOT replaced", original_set_setup_required_reason ? "refused" : "NOT replaced",
	    snapshot_format ? "as JPEG" : "NOT changed", original_lock_long_press ? "checked" : "NOT checked",
	    battery_lvl ? "from QG" : "NOT replaced", battery_st ? "from QG" : "NOT replaced",
	    poster_switcher ? "not offered" : "NOT withheld");
	say("redwood: battery UI: shows%% %s, set-shows%% %s, bolt %s, chargePercent %s, setChargePercent %s, lockscreen ring %s\n",
	    original_battery_view_shows_percentage ? "ok" : "NO",
	    original_battery_view_set_shows_percentage ? "ok" : "NO",
	    original_battery_view_should_show_bolt ? "ok" : "NO",
	    original_battery_view_charge_percent ? "ok" : "NO",
	    original_battery_view_set_charge_percent ? "ok" : "NO",
	    original_ring_charging_level ? "ok" : "NO");
	sb_install_cell_hooks();
	{
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *delay;

		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (delay = strstr(args, "sb_delay=")) != NULL &&
		    (delay == args || delay[-1] == ' ')) {
			usleep((useconds_t)(atof(delay + 9) * 1e6));
		}
	}
	/*
	 * UIDevice won't call batteryLevel/batteryState unless monitoring is enabled. Flip it on once
	 * SpringBoard's run loop is running (the dispatch_after fires on the main queue, which means
	 * we are past UIApplication startup).
	 */
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
#ifdef LMI_INPUT_TRACE
		mach_timebase_info(&timebase);
		input_uikit_watch();
#endif
		Class uidev = objc_getClass("UIDevice");
		SEL current = sel_registerName("currentDevice");
		SEL monitoring = sel_registerName("setBatteryMonitoringEnabled:");
		id device = uidev ? ((id (*)(Class, SEL))objc_msgSend)(uidev, current) : nil;

		if (device && class_getInstanceMethod(object_getClass(device), monitoring)) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(device, monitoring, YES);
		}
		watch_main_loop();
		{
			char arguments[1024] = "";
			size_t size = sizeof(arguments) - 1;

			if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
				control_center_fades(arguments);
			}
		}
		say("redwood: battery: SOC=%d%% battery=%d charger=%d charging=%d\n",
		    sysctl_int("kern.redwood.battery_soc"), sysctl_int("kern.redwood.battery_present"),
		    sysctl_int("kern.redwood.battery_charger_present"), sysctl_int("kern.redwood.battery_charging"));
		battery_post_notifications();
		sb_install_torch_hooks();
		sb_cell_watch();
		extern void hk_incoming_start(void);
		hk_incoming_start();
		{
			Class avfl = objc_getClass("AVFlashlight");
			BOOL has = avfl ? ((BOOL (*)(id, SEL))objc_msgSend)((id)avfl, sel_registerName("hasFlashlight")) : NO;
			id fl = has ? ((id (*)(id, SEL))objc_msgSend)(((id (*)(id, SEL))objc_msgSend)((id)avfl, sel_registerName("alloc")), sel_registerName("init")) : nil;
			BOOL avail = fl ? ((BOOL (*)(id, SEL))objc_msgSend)(fl, sel_registerName("isAvailable")) : NO;
			Class sbfc = objc_getClass("SBUIFlashlightController");
			id sbf_inst = (sbfc && class_respondsToSelector(object_getClass((id)sbfc), sel_registerName("sharedInstance")))
			    ? ((id (*)(id, SEL))objc_msgSend)((id)sbfc, sel_registerName("sharedInstance")) : nil;
			BOOL sbf_supp = (sbfc && class_respondsToSelector(object_getClass((id)sbfc), sel_registerName("isFlashlightSupported")))
			    ? ((BOOL (*)(id, SEL))objc_msgSend)((id)sbfc, sel_registerName("isFlashlightSupported")) : NO;
			BOOL sbf_avail = (sbf_inst && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(sbf_inst, sel_registerName("respondsToSelector:"), sel_registerName("isAvailable")))
			    ? ((BOOL (*)(id, SEL))objc_msgSend)(sbf_inst, sel_registerName("isAvailable")) : NO;
			say("redwood: torch check: dev=%d mg=%d hasFlashlight=%d AVFlashlight=%p available=%d SBUIFlash(cls=%p supp=%d inst=%p avail=%d)\n",
			    torch_device_present(), real_sb_MGGetBoolAnswer ? real_sb_MGGetBoolAnswer(CFSTR("camera-flash")) : -1,
			    has, (void *)fl, avail, (void *)sbfc, sbf_supp, (void *)sbf_inst, sbf_avail);
		}
	});
	notify_register_dispatch("com.redwood.unlock", &token, dispatch_get_main_queue(), ^(__unused int t) {
		unlock();
	});
	notify_register_dispatch("com.redwood.layers", &token, dispatch_get_main_queue(), ^(__unused int t) {
		layers();
	});
	notify_register_dispatch("com.redwood.switcher", &token, dispatch_get_main_queue(), ^(__unused int t) {
		switcher();
	});
	/*
	 * Belt-and-suspenders unlock. The user can always swipe up to open the home screen -- that
	 * works fine when the touch driver is doing its job. But if touch is still probing, has
	 * failed, or the panel is a FocalTech and the firmware upload is still chewing through
	 * ~114 KB of SPI (that takes a hot second during bring-up), the user ends up staring at a
	 * dark lock screen with nothing to swipe. So we just forcibly dismiss it after 10 seconds
	 * so iOS always lands on the home screen even in the worst case. Harmless if touch is
	 * already working: the user just doesn't need to swipe themselves.
	 * With autounlock=0 among the kernel's arguments the lock screen stays until it is swiped away
	 * (to show the phone starting the way an iPhone does).
	 */
	{
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *arg;

		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (arg = strstr(args, "autounlock=0")) != NULL &&
		    (arg == args || arg[-1] == ' ')) {
			say("redwood: the lock screen stays until it is swiped away (autounlock=0)\n");
			return;
		}
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		unlock();
	});
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 14 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		Class is_cls = objc_getClass("ISIcon");
		Class desc_cls = objc_getClass("ISImageDescriptor");
		Class ws_cls = objc_getClass("LSApplicationWorkspace");
		id icon = nil, desc = nil, img = nil;
		BOOL ph = NO;
		if (is_cls && desc_cls) {
			icon = ((id (*)(id, SEL, id))objc_msgSend)(
			    ((id (*)(id, SEL))objc_msgSend)((id)is_cls, sel_registerName("alloc")),
			    sel_registerName("initWithBundleIdentifier:"), CFSTR("com.apple.mobilephone"));
			struct { double w, h; } sz = { 60.0, 60.0 };
			desc = ((id (*)(id, SEL, double, double, double))objc_msgSend)(
			    ((id (*)(id, SEL))objc_msgSend)((id)desc_cls, sel_registerName("alloc")),
			    sel_registerName("initWithSize:scale:"), sz.w, sz.h, 3.0);
			if (icon && desc && class_respondsToSelector(object_getClass(icon), sel_registerName("prepareImageForDescriptor:"))) {
				img = ((id (*)(id, SEL, id))objc_msgSend)(icon, sel_registerName("prepareImageForDescriptor:"), desc);
			}
			if (img && class_respondsToSelector(object_getClass(img), sel_registerName("placeholder"))) {
				ph = ((BOOL (*)(id, SEL))objc_msgSend)(img, sel_registerName("placeholder"));
			}
		}
		Class proxy_cls = objc_getClass("LSApplicationProxy");
		id proxy = (proxy_cls && class_respondsToSelector(object_getClass((id)proxy_cls), sel_registerName("applicationProxyForIdentifier:")))
		    ? ((id (*)(id, SEL, id))objc_msgSend)((id)proxy_cls, sel_registerName("applicationProxyForIdentifier:"), CFSTR("com.apple.mobilephone")) : nil;
		id icon_dict = (proxy && class_respondsToSelector(object_getClass(proxy), sel_registerName("boundIconsDictionary")))
		    ? ((id (*)(id, SEL))objc_msgSend)(proxy, sel_registerName("boundIconsDictionary")) : nil;
		id ws = ws_cls ? ((id (*)(id, SEL))objc_msgSend)((id)ws_cls, sel_registerName("defaultWorkspace")) : nil;
		id apps = (ws && class_respondsToSelector(object_getClass(ws), sel_registerName("allApplications")))
		    ? ((id (*)(id, SEL))objc_msgSend)(ws, sel_registerName("allApplications")) : nil;
		unsigned long acnt = apps ? ((unsigned long (*)(id, SEL))objc_msgSend)(apps, sel_registerName("count")) : 0;
		say("redwood: icon-probe: ISIcon=%p img=%p placeholder=%d proxy=%p dict=%p allApps=%lu\n",
		    (void *)icon, (void *)img, ph ? 1 : 0, (void *)proxy, (void *)icon_dict, acnt);
	});
	{
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *arg;
		int bench_sec = 0;

		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (arg = strstr(args, "cam_bench=")) != NULL &&
		    (arg == args || arg[-1] == ' ')) {
			bench_sec = atoi(arg + 10);
		}
		if (bench_sec > 0) {
			bool take_still = strstr(args, "cam_bench_still=1") != NULL;
			say("redwood: cam_bench=%d scheduled (still=%d)\n", bench_sec, take_still ? 1 : 0);
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 13LL * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
				Class ws = objc_getClass("LSApplicationWorkspace");
				id inst = ws ? ((id (*)(id, SEL))objc_msgSend)((id)ws, sel_registerName("defaultWorkspace")) : nil;
				BOOL ok = inst ? ((BOOL (*)(id, SEL, id))objc_msgSend)(inst,
				    sel_registerName("openApplicationWithBundleID:"), CFSTR("com.apple.camera")) : NO;
				say("redwood: cam_bench: open com.apple.camera -> %d\n", ok ? 1 : 0);
			});
			if (take_still && bench_sec >= 8) {
				dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(13 + bench_sec - 4) * NSEC_PER_SEC),
				    dispatch_get_global_queue(0, 0), ^{
					extern char **environ;
					char *argv[] = { "/redwood/bin/rwtouch", "tap", "0.5", "0.855", NULL };
					pid_t pid = 0;
					int st = 0;
					if (posix_spawn(&pid, argv[0], NULL, NULL, argv, environ) == 0) {
						waitpid(pid, &st, 0);
					}
					say("redwood: cam_bench: shutter tap done\n");
				});
			}
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(13 + bench_sec) * NSEC_PER_SEC),
			    dispatch_get_global_queue(0, 0), ^{
				extern char **environ;
				char *argv[] = { "/redwood/bin/rwtouch", "swipe", "0.5", "0.985", "0.5", "0.35", "200", NULL };
				pid_t pid = 0;
				int st = 0;
				if (posix_spawn(&pid, argv[0], NULL, NULL, argv, environ) == 0) {
					waitpid(pid, &st, 0);
				}
				say("redwood: cam_bench: swipe home sent\n");
			});
		}
	}
}
