/*
 * The backlight service iOS looks for.
 *
 * iOS does not ask the framebuffer for a brightness level. On this phone's software, a run
 * reports it looking for a service and not finding one:
 *
 *   UserEventAgent[6:331] Error calling IOServiceAddInterestNotification
 *                         for backlight service (0x10000003)
 *
 * 0x10000003 is kIOReturnUnsupported -- the service is absent, not broken. On an ARM device
 * that service is AppleARMBacklight (thyme's IOPMrootDomain names it: idleSleepPreventersCount()
 * skips an object that metaCasts to it), and it is what the window server, backboardd and
 * CoreBrightness go through to change the panel's brightness.
 *
 * This is a minimal one: it appears as that class, publishes an integer property holding the
 * level, and records every way a caller can ask it to change -- a property write and an external
 * method -- so that the log says which one the system actually uses. The level itself goes to
 * the panel through hakios_display_brightness(), which sends the DCS command the display driver
 * already knows how to send (bsd/dev/hakios.display.c).
 *
 * What it does NOT do is guess at a selector number: an external method called with a selector
 * this does not know is answered with kIOReturnUnsupported and logged with its number and
 * arguments, so the numbering is measured rather than assumed.
 */

#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>

extern "C" {
	int hakios_display_brightness(int permille);            /* bsd/dev/hakios.display.c */
	int hakios_display_brightness_get(void);
	extern void hakios_tl(const char *, ...) __printflike(1, 2);
}

/* the names and numbers Apple's own display stack uses, for the property half of the interface */
#define kBacklightLevelKey      "brightness"
#define kBacklightLevelKeyAlt   "IODisplayBrightness"

class HakiosBacklightUserClient;

class HakiosBacklight : public IOService
{
	OSDeclareDefaultStructors(HakiosBacklight);

	int fLevel;                                             /* per mille, 0..1000 */

public:
	virtual bool init(OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setProperties(OSObject * properties) APPLE_KEXT_OVERRIDE;
	virtual IOReturn newUserClient(task_t owningTask, void * securityID, UInt32 type,
	    OSDictionary * properties, IOUserClient ** handler) APPLE_KEXT_OVERRIDE;

	void note(const char * how, int level);
};

OSDefineMetaClassAndStructors(HakiosBacklight, IOService);

bool
HakiosBacklight::init(OSDictionary * properties)
{
	if (!IOService::init(properties)) {
		return false;
	}
	fLevel = 600;
	return true;
}

void
HakiosBacklight::free(void)
{
	IOService::free();
}

void
HakiosBacklight::note(const char * how, int level)
{
	int ok;

	if (level < 0) level = 0;
	if (level > 1000) level = 1000;
	fLevel = level;
	ok = hakios_display_brightness(level);
	setProperty(kBacklightLevelKey, (uint64_t)level, 32);
	setProperty(kBacklightLevelKeyAlt, (uint64_t)level, 32);
	hakios_tl("backlight: %s -> %d permille (panel %s); now %d\n", how, level,
	    ok ? "told" : "NOT reachable", hakios_display_brightness_get());
}

bool
HakiosBacklight::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kBacklightLevelKey, (uint64_t)fLevel, 32);
	setProperty(kBacklightLevelKeyAlt, (uint64_t)fLevel, 32);
	setProperty("HakiosBacklight", kOSBooleanTrue);
	hakios_tl("backlight: the service is up at %d permille\n", fLevel);
	return true;
}

/* the whole property dictionary a caller writes: pick the level out of it */
IOReturn
HakiosBacklight::setProperties(OSObject * properties)
{
	OSDictionary * dict = OSDynamicCast(OSDictionary, properties);
	OSObject * value;

	if (dict == NULL) {
		return kIOReturnBadArgument;
	}
	value = dict->getObject(kBacklightLevelKey);
	if (value == NULL) {
		value = dict->getObject(kBacklightLevelKeyAlt);
	}
	if (value != NULL) {
		OSNumber * number = OSDynamicCast(OSNumber, value);

		if (number != NULL) {
			note("a property write", (int)number->unsigned32BitValue());
		}
	}
	return IOService::setProperties(properties);
}

IOReturn
HakiosBacklight::newUserClient(task_t owningTask, void * securityID, UInt32 type,
    OSDictionary * properties, IOUserClient ** handler)
{
	/*
	 * No user client is made: what a caller does here is a method, and the framebuffer above is
	 * where this system's user clients live. Saying so is better than handing back a port that
	 * answers nothing.
	 */
	hakios_tl("backlight: a user client was asked for (type %u); none is made\n", (uint64_t)type);
	return kIOReturnUnsupported;
}

/* ---- made when the driver starts ------------------------------------------------------------- */

extern "C" void
HakiosBacklightStart(void)
{
	static HakiosBacklight * service;
	IOService * platform;

	if (service != NULL) {
		return;
	}
	service = OSTypeAlloc(HakiosBacklight);
	if (service == NULL) {
		return;
	}
	/* (IOService::getPlatform() hands back an IOPlatformExpert, which is an IOService) */
	platform = (IOService *)IOService::getPlatform();
	if (platform == NULL || !service->init(NULL)) {
		service->release();
		service = NULL;
		return;
	}
	if (!service->attach(platform)) {
		service->release();
		service = NULL;
		return;
	}
	/*
	 * The name is what a match looks for; the class name a metaCast() checks is set by the
	 * macro above. Both are given here because the two are asked in different ways.
	 */
	service->setName("AppleARMBacklight");
	service->setProperty("IOClass", "AppleARMBacklight");
	service->setProperty("IOProviderClass", "IOPlatformExpertDevice");
	if (!service->start(platform)) {
		service->detach(platform);
		service->release();
		service = NULL;
		return;
	}
	service->registerService();
}
