/*
 * libhakios.tweaks.dylib: the tweak loader of this port.
 *
 * A tweak is a dylib that a package manager put in /var/jb/usr/lib/TweakInject, beside a property
 * list of the same name whose Filter says which programs it belongs in. Something has to be inside
 * every program to read that directory and open the tweaks that name it; on a jailbroken phone the
 * jailbreak's own hook does it, and ElleKit ships one (ellekit/libinjector.dylib). That one opens
 * here but loads nothing and says nothing about why, so this is ours, which says what it does.
 *
 * ElleKit is still what does the work a tweak asks for: the tweaks link against
 * /var/jb/usr/lib/libsubstrate.dylib (libhooker, CydiaSubstrate), which is ElleKit's libellekit,
 * and that is the engine that replaces functions and methods. Only the finding and opening is ours.
 *
 * It goes into a program either as the one library the kernel inserts (etc/inject.conf, see
 * src/init.c) or because a library of ours that is already there opens it (src/inject_sb.c does,
 * for SpringBoard). Loading it twice is harmless: the second time does nothing.
 *
 * A Filter says any of:
 *   Bundles       the identifier of the program's main bundle (com.apple.springboard)
 *   Executables   the file name of the program (SpringBoard)
 *   Classes       an Objective-C class the program has
 * and takes the tweak if any of them matches, unless Mode is "Any", where all must. A list with no
 * Filter at all belongs in every program, as it does on a phone.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <mach/mach.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <objc/message.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * Both places a package may put a tweak: the one ElleKit uses now, and the one Cydia Substrate used,
 * which is a symbolic link to it on a phone -- but a package unpacked on this machine can leave it a
 * real directory, and some packages still write there. Looking in both costs nothing.
 */
static const char *const tweak_dirs[] = {
	"/var/jb/usr/lib/TweakInject",
	"/var/jb/Library/MobileSubstrate/DynamicLibraries",
};

static void
say(const char *format, ...)
{
	char line[512];
	va_list args;
	int n, fd;

	va_start(args, format);
	n = vsnprintf(line, sizeof(line), format, args);
	va_end(args);
	if (n <= 0) {
		return;
	}
	fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		(void)write(fd, line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1));
		close(fd);
	}
}

/* The name this program was started as, and its bundle identifier when it has one yet. */
static const char *
executable_name(void)
{
	static char path[1024];
	uint32_t size = sizeof(path);
	char *slash;

	if (_NSGetExecutablePath(path, &size) != 0) {
		return NULL;
	}
	slash = strrchr(path, '/');
	return slash != NULL ? slash + 1 : path;
}

static bool
bundle_identifier(char *out, size_t size)
{
	CFBundleRef bundle = CFBundleGetMainBundle();
	CFStringRef identifier;

	if (bundle == NULL) {
		return false;
	}
	identifier = CFBundleGetIdentifier(bundle);
	return identifier != NULL && CFStringGetCString(identifier, out, (CFIndex)size, kCFStringEncodingUTF8);
}

/* Does this array of strings hold `want`? */
static bool
array_has(CFArrayRef array, const char *want)
{
	CFIndex count = array != NULL ? CFArrayGetCount(array) : 0;

	for (CFIndex i = 0; i < count; i++) {
		CFStringRef string = CFArrayGetValueAtIndex(array, i);
		char text[256];

		if (CFGetTypeID(string) == CFStringGetTypeID() &&
		    CFStringGetCString(string, text, sizeof(text), kCFStringEncodingUTF8) && strcmp(text, want) == 0) {
			return true;
		}
	}
	return false;
}

static bool
array_has_class(CFArrayRef array)
{
	CFIndex count = array != NULL ? CFArrayGetCount(array) : 0;

	for (CFIndex i = 0; i < count; i++) {
		CFStringRef string = CFArrayGetValueAtIndex(array, i);
		char text[256];

		if (CFGetTypeID(string) == CFStringGetTypeID() &&
		    CFStringGetCString(string, text, sizeof(text), kCFStringEncodingUTF8) && objc_getClass(text) != NULL) {
			return true;
		}
	}
	return false;
}

static CFArrayRef
filter_array(CFDictionaryRef filter, const char *key)
{
	CFStringRef name = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
	CFArrayRef array = NULL;

	if (name != NULL) {
		CFTypeRef value = CFDictionaryGetValue(filter, name);

		if (value != NULL && CFGetTypeID(value) == CFArrayGetTypeID()) {
			array = value;
		}
		CFRelease(name);
	}
	return array;
}

/* Whether the list at `path` names this program. */
static bool
wanted_here(const char *path, const char *name, const char *identifier)
{
	CFDictionaryRef plist, filter;
	CFArrayRef bundles, executables, classes;
	CFStringRef mode_key, filter_key;
	CFDataRef data;
	CFTypeRef mode;
	bool all, hits[3], wanted;
	int fd, used = 0;
	uint8_t buffer[65536];
	ssize_t n;

	fd = open(path, O_RDONLY);
	n = fd >= 0 ? read(fd, buffer, sizeof(buffer)) : -1;
	if (fd >= 0) {
		close(fd);
	}
	if (n <= 0) {
		return false;
	}
	data = CFDataCreate(NULL, buffer, (CFIndex)n);
	if (data == NULL) {
		return false;
	}
	plist = (CFDictionaryRef)CFPropertyListCreateWithData(NULL, data, kCFPropertyListImmutable, NULL, NULL);
	CFRelease(data);
	if (plist == NULL || CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
		if (plist != NULL) {
			CFRelease(plist);
		}
		say("hakios: tweaks: %s is not a property list\n", path);
		return false;
	}
	filter_key = CFSTR("Filter");
	filter = CFDictionaryGetValue(plist, filter_key);
	if (filter == NULL || CFGetTypeID(filter) != CFDictionaryGetTypeID()) {
		CFRelease(plist);                       /* no Filter: it belongs everywhere */
		return true;
	}
	bundles = filter_array(filter, "Bundles");
	executables = filter_array(filter, "Executables");
	classes = filter_array(filter, "Classes");
	hits[0] = bundles != NULL && identifier != NULL && array_has(bundles, identifier);
	hits[1] = executables != NULL && name != NULL && array_has(executables, name);
	hits[2] = classes != NULL && array_has_class(classes);
	/* Mode "Any" means every kind that is given has to match; by default one is enough. */
	mode_key = CFSTR("Mode");
	mode = CFDictionaryGetValue(filter, mode_key);
	all = mode != NULL && CFGetTypeID(mode) == CFStringGetTypeID() &&
	    CFStringCompare(mode, CFSTR("Any"), 0) == kCFCompareEqualTo;
	used = (bundles != NULL) + (executables != NULL) + (classes != NULL);
	if (used == 0) {
		wanted = true;
	} else if (all) {
		wanted = (bundles == NULL || hits[0]) && (executables == NULL || hits[1]) && (classes == NULL || hits[2]);
	} else {
		wanted = hits[0] || hits[1] || hits[2];
	}
	CFRelease(plist);
	return wanted;
}

static void
load_the_tweaks(void)
{
	char identifier[256];
	const char *name = executable_name();
	const char *who = bundle_identifier(identifier, sizeof(identifier)) ? identifier : NULL;
	int opened = 0, tried = 0;

	for (unsigned d = 0; d < sizeof(tweak_dirs) / sizeof(tweak_dirs[0]); d++) {
		const char *where = tweak_dirs[d];
		struct dirent *entry;
		struct stat st;
		DIR *dir;

		/* the second is usually a link to the first: then it is the same directory, done already */
		if (d > 0 && lstat(where, &st) == 0 && S_ISLNK(st.st_mode)) {
			continue;
		}
		dir = opendir(where);
		if (dir == NULL) {
			continue;                       /* no prefix, or no tweaks in it */
		}
		while ((entry = readdir(dir)) != NULL) {
			char plist[1024], dylib[1024];
			size_t length = strlen(entry->d_name);

			if (length < 7 || strcmp(entry->d_name + length - 6, ".plist") != 0) {
				continue;
			}
			snprintf(plist, sizeof(plist), "%s/%s", where, entry->d_name);
			snprintf(dylib, sizeof(dylib), "%s/%.*s.dylib", where, (int)(length - 6), entry->d_name);
			if (!wanted_here(plist, name, who)) {
				continue;
			}
			tried++;
			if (dlopen(dylib, RTLD_NOW | RTLD_GLOBAL) != NULL) {
				opened++;
				say("hakios: tweaks: %s\n", dylib);
			} else {
				say("hakios: tweaks: %s: %s\n", dylib, dlerror());
			}
		}
		closedir(dir);
	}
	if (tried > 0) {
		say("hakios: tweaks: %s (%s): %d of %d opened\n", name != NULL ? name : "?",
		    who != NULL ? who : "no bundle", opened, tried);
	}
}


static bool
compute_darwin_storage(uint64_t *out_mkt_total, uint64_t *out_var_free, uint64_t *out_var_total)
{
	struct statfs sf_var;

	if (statfs("/private/var", &sf_var) != 0) {
		return false;
	}
	if (strcmp(sf_var.f_fstypename, "hfs") != 0 ||
	    strstr(sf_var.f_mntfromname, "ufs_darwin_var") == NULL) {
		return false;
	}
	uint64_t var_total = (uint64_t)sf_var.f_blocks * (uint64_t)sf_var.f_bsize;
	uint64_t var_free = (uint64_t)sf_var.f_bavail * (uint64_t)sf_var.f_bsize;
	uint64_t darwin_bytes = var_total + (16ULL << 30);
	uint64_t darwin_gib = (darwin_bytes + (1ULL << 29)) >> 30;
	if (darwin_gib < 16) {
		return false;
	}
	*out_mkt_total = darwin_gib * 1000000000ULL;
	if (out_var_free) {
		*out_var_free = var_free;
	}
	if (out_var_total) {
		*out_var_total = var_total;
	}
	return true;
}

static long long (*orig_disk_device_size)(id self, SEL _cmd);
static id (*orig_disk_storage_space)(id self, SEL _cmd);
static long long (*orig_space_total_bytes)(id self, SEL _cmd);
static long long (*orig_space_free_bytes)(id self, SEL _cmd);
static long long (*orig_space_used_bytes)(id self, SEL _cmd);
static long long (*orig_space_avail_bytes)(id self, SEL _cmd);
static id (*orig_space_init)(id self, SEL _cmd, long long total, long long free_b, long long purge);
static bool storage_hooks_installed;

static long long
hook_disk_device_size(id self, SEL _cmd)
{
	long long orig_sz = orig_disk_device_size ? orig_disk_device_size(self, _cmd) : 0;
	uint64_t mkt = 0;

	if (compute_darwin_storage(&mkt, NULL, NULL) && orig_sz <= 4000000000LL) {
		return (long long)mkt;
	}
	return orig_sz;
}

static long long
hook_space_total_bytes(id self, SEL _cmd)
{
	long long orig_sz = orig_space_total_bytes ? orig_space_total_bytes(self, _cmd) : 0;
	uint64_t mkt = 0;

	if (compute_darwin_storage(&mkt, NULL, NULL) && orig_sz <= 4000000000LL) {
		return (long long)mkt;
	}
	return orig_sz;
}

static long long
hook_space_free_bytes(id self, SEL _cmd)
{
	long long orig_tot = orig_space_total_bytes ? orig_space_total_bytes(self, sel_registerName("totalBytes")) : 0;
	long long orig_free = orig_space_free_bytes ? orig_space_free_bytes(self, _cmd) : 0;
	uint64_t mkt = 0, var_free = 0;

	if (compute_darwin_storage(&mkt, &var_free, NULL) && orig_tot <= 4000000000LL && orig_free == 0) {
		return (long long)var_free;
	}
	return orig_free;
}

static long long
hook_space_avail_bytes(id self, SEL _cmd)
{
	long long orig_tot = orig_space_total_bytes ? orig_space_total_bytes(self, sel_registerName("totalBytes")) : 0;
	long long orig_av = orig_space_avail_bytes ? orig_space_avail_bytes(self, _cmd) : 0;
	uint64_t mkt = 0, var_free = 0;

	if (compute_darwin_storage(&mkt, &var_free, NULL) && orig_tot <= 4000000000LL && orig_av == 0) {
		return (long long)var_free;
	}
	return orig_av;
}

static long long
hook_space_used_bytes(id self, SEL _cmd)
{
	long long orig_tot = orig_space_total_bytes ? orig_space_total_bytes(self, sel_registerName("totalBytes")) : 0;
	long long orig_used = orig_space_used_bytes ? orig_space_used_bytes(self, _cmd) : 0;
	uint64_t mkt = 0, var_free = 0;

	if (compute_darwin_storage(&mkt, &var_free, NULL) && orig_tot <= 4000000000LL) {
		return (long long)(mkt > var_free ? mkt - var_free : 0);
	}
	return orig_used;
}

static id
hook_space_init(id self, SEL _cmd, long long total, long long free_b, long long purge)
{
	uint64_t mkt = 0, var_free = 0;

	if (compute_darwin_storage(&mkt, &var_free, NULL) && total <= 4000000000LL) {
		total = (long long)mkt;
		if (free_b <= 0 || free_b > total) {
			free_b = (long long)var_free;
		}
	}
	return orig_space_init ? orig_space_init(self, _cmd, total, free_b, purge) : self;
}

static id
hook_disk_storage_space(id self, SEL _cmd)
{
	id sp = orig_disk_storage_space ? orig_disk_storage_space(self, _cmd) : nil;
	uint64_t mkt = 0, var_free = 0;

	if (!compute_darwin_storage(&mkt, &var_free, NULL)) {
		return sp;
	}
	if (sp != nil) {
		long long cur = orig_space_total_bytes ? orig_space_total_bytes(sp, sel_registerName("totalBytes")) : 0;
		if (cur > 4000000000LL) {
			return sp;
		}
		long long cur_purge = ((long long (*)(id, SEL))objc_msgSend)(sp, sel_registerName("purgeableBytes"));
		Class sp_cls = objc_getClass("STStorageSpace");
		SEL s_init = sel_registerName("initWithTotal:free:purgeable:");
		if (sp_cls != Nil) {
			id allocd = ((id (*)(id, SEL))objc_msgSend)((id)sp_cls, sel_registerName("alloc"));
			if (allocd != nil) {
				return ((id (*)(id, SEL, long long, long long, long long))objc_msgSend)(
				    allocd, s_init, (long long)mkt, (long long)var_free, cur_purge);
			}
		}
	}
	return sp;
}

static bool (*orig_app_user_visible)(id self, SEL _cmd);
static bool (*orig_app_is_system_app)(id self, SEL _cmd);
static bool (*orig_app_is_user_app)(id self, SEL _cmd);
static bool (*orig_app_is_apple)(id self, SEL _cmd);
static bool app_vis_hooks_installed;
static char seen_vis_bids[64][128];
static unsigned seen_vis_count;

static bool
copy_cf_string(id obj, char *buf, size_t sz)
{
	if (obj == nil || buf == NULL || sz == 0) {
		return false;
	}
	if (CFGetTypeID((CFTypeRef)obj) != CFStringGetTypeID()) {
		return false;
	}
	return CFStringGetCString((CFStringRef)obj, buf, (CFIndex)sz, kCFStringEncodingUTF8);
}

static bool
is_container_third_party_app(id self, char *out_bid, size_t bid_sz, char *out_path, size_t path_sz)
{
	if (self == nil) {
		return false;
	}
	SEL s_rec = sel_registerName("appRecord");
	SEL s_url = sel_registerName("URL");
	SEL s_burl = sel_registerName("bundleURL");
	SEL s_path = sel_registerName("path");
	SEL s_bid = sel_registerName("bundleIdentifier");
	SEL s_resp = sel_registerName("respondsToSelector:");
	SEL s_apath = sel_registerName("appPath");

	typedef bool (*resp_fn)(id, SEL, SEL);
	typedef id (*id_fn)(id, SEL);

	id rec = nil;
	if (((resp_fn)objc_msgSend)(self, s_resp, s_rec)) {
		rec = ((id_fn)objc_msgSend)(self, s_rec);
	}

	/* The bundle identifier is the reliable discriminator when URL access is unavailable. */
	id ns_bid = nil;
	if (((resp_fn)objc_msgSend)(self, s_resp, s_bid)) {
		ns_bid = ((id_fn)objc_msgSend)(self, s_bid);
	}
	if (ns_bid == nil && rec != nil && ((resp_fn)objc_msgSend)(rec, s_resp, s_bid)) {
		ns_bid = ((id_fn)objc_msgSend)(rec, s_bid);
	}
	char bid_buf[160] = { 0 };
	(void)copy_cf_string(ns_bid, bid_buf, sizeof(bid_buf));
	if (out_bid != NULL && bid_sz > 0) {
		out_bid[0] = '\0';
		strncpy(out_bid, bid_buf, bid_sz - 1);
		out_bid[bid_sz - 1] = '\0';
	}

	/* STStorageApp knows its own .app path; fall back to the LS record URL. */
	id ns_path = nil;
	if (((resp_fn)objc_msgSend)(self, s_resp, s_apath)) {
		ns_path = ((id_fn)objc_msgSend)(self, s_apath);
	}
	if (ns_path == nil) {
		id url = nil;
		if (rec != nil) {
			if (((resp_fn)objc_msgSend)(rec, s_resp, s_burl)) {
				url = ((id_fn)objc_msgSend)(rec, s_burl);
			}
			if (url == nil && ((resp_fn)objc_msgSend)(rec, s_resp, s_url)) {
				url = ((id_fn)objc_msgSend)(rec, s_url);
			}
		}
		if (url == nil) {
			if (((resp_fn)objc_msgSend)(self, s_resp, s_burl)) {
				url = ((id_fn)objc_msgSend)(self, s_burl);
			}
			if (url == nil && ((resp_fn)objc_msgSend)(self, s_resp, s_url)) {
				url = ((id_fn)objc_msgSend)(self, s_url);
			}
		}
		if (url != nil && ((resp_fn)objc_msgSend)(url, s_resp, s_path)) {
			ns_path = ((id_fn)objc_msgSend)(url, s_path);
		}
	}
	char path_buf[512] = { 0 };
	bool got_path = copy_cf_string(ns_path, path_buf, sizeof(path_buf));
	if (!got_path && ns_path != nil && ((resp_fn)objc_msgSend)(ns_path, s_resp, s_path)) {
		id p = ((id_fn)objc_msgSend)(ns_path, s_path);
		got_path = copy_cf_string(p, path_buf, sizeof(path_buf));
	}
	if (out_path != NULL && path_sz > 0) {
		out_path[0] = '\0';
		if (got_path) {
			strncpy(out_path, path_buf, path_sz - 1);
			out_path[path_sz - 1] = '\0';
		}
	}
	if (got_path &&
	    (strncmp(path_buf, "/private/var/containers/Bundle/Application/", 43) == 0 ||
	     strncmp(path_buf, "/var/containers/Bundle/Application/", 35) == 0)) {
		return true;
	}
	/* Apple bundles are com.apple.*; anything else is a user-installed app. */
	if (bid_buf[0] != '\0' && strncmp(bid_buf, "com.apple.", 10) != 0) {
		return true;
	}
	return false;
}

static void
log_visible_override(id self, const char *bid, const char *path)
{
	if (bid == NULL || bid[0] == '\0') {
		return;
	}
	for (unsigned i = 0; i < seen_vis_count; i++) {
		if (strcmp(seen_vis_bids[i], bid) == 0) {
			return;
		}
	}
	if (seen_vis_count < 64) {
		strncpy(seen_vis_bids[seen_vis_count], bid, sizeof(seen_vis_bids[0]) - 1);
		seen_vis_bids[seen_vis_count][sizeof(seen_vis_bids[0]) - 1] = '\0';
		seen_vis_count++;
	}
	static bool in_log;
	if (in_log) {
		return;
	}
	in_log = true;
	long long st_sz = -1, dyn_sz = -1, sh_sz = -1;
	SEL s_resp = sel_registerName("respondsToSelector:");
	SEL s_st = sel_registerName("staticSize");
	SEL s_dyn = sel_registerName("dynamicSize");
	SEL s_sh = sel_registerName("sharedDataSize");
	if (((bool (*)(id, SEL, SEL))objc_msgSend)(self, s_resp, s_st)) {
		st_sz = ((long long (*)(id, SEL))objc_msgSend)(self, s_st);
	}
	if (((bool (*)(id, SEL, SEL))objc_msgSend)(self, s_resp, s_dyn)) {
		dyn_sz = ((long long (*)(id, SEL))objc_msgSend)(self, s_dyn);
	}
	if (((bool (*)(id, SEL, SEL))objc_msgSend)(self, s_resp, s_sh)) {
		sh_sz = ((long long (*)(id, SEL))objc_msgSend)(self, s_sh);
	}
	say("redwood: storage app visible: %s static=%lld dyn=%lld shared=%lld path=%s\n",
	    bid, st_sz, dyn_sz, sh_sz, path ? path : "?");
	in_log = false;
}

static bool
hook_app_user_visible(id self, SEL _cmd)
{
	bool orig = orig_app_user_visible ? orig_app_user_visible(self, _cmd) : false;
	if (orig) {
		return true;
	}
	char bid[128] = { 0 };
	char path[512] = { 0 };
	if (!is_container_third_party_app(self, bid, sizeof(bid), path, sizeof(path))) {
		return false;
	}
	typedef bool (*resp_fn)(id, SEL, SEL);
	SEL s_resp = sel_registerName("respondsToSelector:");
	SEL s_fh = sel_registerName("forceHidden");
	if (((resp_fn)objc_msgSend)(self, s_resp, s_fh) &&
	    ((bool (*)(id, SEL))objc_msgSend)(self, s_fh)) {
		return false;
	}
	SEL s_name = sel_registerName("name");
	SEL s_len = sel_registerName("length");
	if (((resp_fn)objc_msgSend)(self, s_resp, s_name)) {
		id nm = ((id (*)(id, SEL))objc_msgSend)(self, s_name);
		if (nm == nil || ((unsigned long (*)(id, SEL))objc_msgSend)(nm, s_len) == 0) {
			return false;
		}
	}
	log_visible_override(self, bid, path);
	return true;
}

static bool
hook_app_is_system_app(id self, SEL _cmd)
{
	if (is_container_third_party_app(self, NULL, 0, NULL, 0)) {
		return false;
	}
	return orig_app_is_system_app ? orig_app_is_system_app(self, _cmd) : false;
}

static bool
hook_app_is_user_app(id self, SEL _cmd)
{
	if (is_container_third_party_app(self, NULL, 0, NULL, 0)) {
		return true;
	}
	return orig_app_is_user_app ? orig_app_is_user_app(self, _cmd) : false;
}

static bool
hook_app_is_apple(id self, SEL _cmd)
{
	if (is_container_third_party_app(self, NULL, 0, NULL, 0)) {
		return false;
	}
	return orig_app_is_apple ? orig_app_is_apple(self, _cmd) : false;
}

static id (*orig_update_apps_fn)(id self, SEL _cmd, id previous, id usageBundles, id skipBlock);

static id
hook_update_apps_fn(id self, SEL _cmd, id previous, id usageBundles, id skipBlock)
{
	(void)skipBlock;
	bool (^keepAll)(id) = ^bool(id record) {
		(void)record;
		return false;
	};
	if (orig_update_apps_fn == NULL) {
		return nil;
	}
	return orig_update_apps_fn(self, _cmd, previous, usageBundles, (id)keepAll);
}

static void
try_install_app_visibility_hooks(void)
{
	if (app_vis_hooks_installed) {
		return;
	}
	Class cls = objc_getClass("STStorageApp");
	if (cls == Nil) {
		return;
	}
	Method m_uv = class_getInstanceMethod(cls, sel_registerName("userVisible"));
	Method m_sys = class_getInstanceMethod(cls, sel_registerName("isSystemApp"));
	Method m_usr = class_getInstanceMethod(cls, sel_registerName("isUserApp"));
	Method m_apl = class_getInstanceMethod(cls, sel_registerName("isApple"));

	if (m_uv != NULL) {
		orig_app_user_visible = (bool (*)(id, SEL))method_setImplementation(m_uv, (IMP)hook_app_user_visible);
	}
	if (m_sys != NULL) {
		orig_app_is_system_app = (bool (*)(id, SEL))method_setImplementation(m_sys, (IMP)hook_app_is_system_app);
	}
	if (m_usr != NULL) {
		orig_app_is_user_app = (bool (*)(id, SEL))method_setImplementation(m_usr, (IMP)hook_app_is_user_app);
	}
	if (m_apl != NULL) {
		orig_app_is_apple = (bool (*)(id, SEL))method_setImplementation(m_apl, (IMP)hook_app_is_apple);
	}
	if (m_uv == NULL) {
		return;
	}
	app_vis_hooks_installed = true;
	say("redwood: app visibility hooks installed (uv=%p sys=%p usr=%p apl=%p)\n",
	    orig_app_user_visible, orig_app_is_system_app, orig_app_is_user_app, orig_app_is_apple);

	Class dm = objc_getClass("STStorageDataManager");
	if (dm != Nil) {
		Method um = class_getClassMethod(dm,
		    sel_registerName("updateAppsWithPrevious:usageBundles:skipAppRecordBlock:"));
		if (um != NULL) {
			orig_update_apps_fn = (id (*)(id, SEL, id, id, id))method_setImplementation(
			    um, (IMP)hook_update_apps_fn);
			say("redwood: app-record skip hook installed orig=%p\n", orig_update_apps_fn);
		} else {
			say("redwood: app-record skip hook NOT FOUND\n");
		}
	}
}

static void
try_install_storage_hooks(void)
{
	try_install_app_visibility_hooks();
	if (storage_hooks_installed) {
		return;
	}
	Class mon = objc_getClass("STStorageDiskMonitor");
	Class sp = objc_getClass("STStorageSpace");
	if (mon == Nil || sp == Nil) {
		return;
	}
	Method m_dev = class_getInstanceMethod(mon, sel_registerName("deviceSize"));
	Method m_sp = class_getInstanceMethod(mon, sel_registerName("storageSpace"));
	Method m_tot = class_getInstanceMethod(sp, sel_registerName("totalBytes"));
	Method m_free = class_getInstanceMethod(sp, sel_registerName("freeBytes"));
	Method m_used = class_getInstanceMethod(sp, sel_registerName("usedBytes"));
	Method m_av = class_getInstanceMethod(sp, sel_registerName("availableBytes"));
	Method m_init = class_getInstanceMethod(sp, sel_registerName("initWithTotal:free:purgeable:"));

	if (m_dev != NULL) {
		char *rt = method_copyReturnType(m_dev);
		if (rt != NULL && (rt[0] == 'q' || rt[0] == 'Q' || rt[0] == 'l')) {
			orig_disk_device_size = (long long (*)(id, SEL))method_setImplementation(m_dev, (IMP)hook_disk_device_size);
		}
		free(rt);
	}
	if (m_sp != NULL) {
		orig_disk_storage_space = (id (*)(id, SEL))method_setImplementation(m_sp, (IMP)hook_disk_storage_space);
	}
	if (m_tot != NULL) {
		orig_space_total_bytes = (long long (*)(id, SEL))method_setImplementation(m_tot, (IMP)hook_space_total_bytes);
	}
	if (m_free != NULL) {
		orig_space_free_bytes = (long long (*)(id, SEL))method_setImplementation(m_free, (IMP)hook_space_free_bytes);
	}
	if (m_used != NULL) {
		orig_space_used_bytes = (long long (*)(id, SEL))method_setImplementation(m_used, (IMP)hook_space_used_bytes);
	}
	if (m_av != NULL) {
		orig_space_avail_bytes = (long long (*)(id, SEL))method_setImplementation(m_av, (IMP)hook_space_avail_bytes);
	}
	if (m_init != NULL) {
		orig_space_init = (id (*)(id, SEL, long long, long long, long long))method_setImplementation(
		    m_init, (IMP)hook_space_init);
	}
	storage_hooks_installed = true;
	say("redwood: storage hooks installed (dev=%p sp=%p tot=%p init=%p)\n",
	    orig_disk_device_size, orig_disk_storage_space, orig_space_total_bytes, orig_space_init);
}

static bool (*orig_bundle_load)(id self, SEL _cmd);
static bool (*orig_bundle_load_err)(id self, SEL _cmd, void *err);
static void (*orig_vc_appear)(id self, SEL _cmd, bool anim);

static bool
hook_bundle_load(id self, SEL _cmd)
{
	bool r = orig_bundle_load ? orig_bundle_load(self, _cmd) : false;
	try_install_storage_hooks();
	return r;
}

static bool
hook_bundle_load_err(id self, SEL _cmd, void *err)
{
	bool r = orig_bundle_load_err ? orig_bundle_load_err(self, _cmd, err) : false;
	try_install_storage_hooks();
	return r;
}

static void
hook_vc_appear(id self, SEL _cmd, bool anim)
{
	try_install_storage_hooks();
	if (orig_vc_appear) {
		orig_vc_appear(self, _cmd, anim);
	}
}

static CFTypeRef (*real_MGCopyAnswer)(CFStringRef key);

static CFTypeRef
hook_MGCopyAnswer(CFStringRef key)
{
	CFTypeRef orig = real_MGCopyAnswer ? real_MGCopyAnswer(key) : NULL;
	uint64_t mkt = 0;

	if (key != NULL && CFStringCompare(key, CFSTR("DiskUsage"), 0) == kCFCompareEqualTo &&
	    orig != NULL && CFGetTypeID(orig) == CFDictionaryGetTypeID() &&
	    compute_darwin_storage(&mkt, NULL, NULL)) {
		CFMutableDictionaryRef m = CFDictionaryCreateMutableCopy(NULL, 0, orig);
		if (m != NULL) {
			long long val = (long long)mkt;
			CFNumberRef num = CFNumberCreate(NULL, kCFNumberSInt64Type, &val);
			if (num != NULL) {
				CFDictionarySetValue(m, CFSTR("TotalDiskCapacity"), num);
				CFRelease(num);
			}
			CFRelease(orig);
			return m;
		}
	}
	return orig;
}

static void
storage_rebind_image(const struct mach_header *mh, intptr_t slide)
{
	try_install_storage_hooks();

	Dl_info dli = { 0 };
	if (dladdr(mh, &dli) && dli.dli_fname != NULL &&
	    (strstr(dli.dli_fname, "libredwood") || strstr(dli.dli_fname, "libhakios") ||
	     strstr(dli.dli_fname, "/usr/lib/"))) {
		return;
	}
	if (mh->magic != MH_MAGIC_64 || real_MGCopyAnswer == NULL) {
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
			if (strcmp(seg->segname, SEG_LINKEDIT) == 0) {
				linkedit_seg = seg;
			}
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
	uintptr_t linkedit_base = (uintptr_t)slide + linkedit_seg->vmaddr - linkedit_seg->fileoff;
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
					uint32_t st = secs[s].flags & SECTION_TYPE;
					if (st != S_NON_LAZY_SYMBOL_POINTERS && st != S_LAZY_SYMBOL_POINTERS) {
						continue;
					}
					const uint32_t *indirect_indices = indirect_symtab + secs[s].reserved1;
					void **bindings = (void **)((uintptr_t)slide + secs[s].addr);
					uint32_t count = (uint32_t)(secs[s].size / sizeof(void *));
					for (uint32_t j = 0; j < count; j++) {
						uint32_t symidx = indirect_indices[j];
						if (symidx == INDIRECT_SYMBOL_ABS || symidx == INDIRECT_SYMBOL_LOCAL ||
						    symidx == (INDIRECT_SYMBOL_LOCAL | INDIRECT_SYMBOL_ABS) ||
						    symidx >= symtab_cmd->nsyms) {
							continue;
						}
						const char *sname = strtab + symtab[symidx].n_un.n_strx;
						if (strcmp(sname, "_MGCopyAnswer") == 0 && bindings[j] != (void *)hook_MGCopyAnswer) {
							uintptr_t addr = (uintptr_t)&bindings[j];
							uintptr_t page = addr & ~(uintptr_t)0x3fff;
							vm_protect(mach_task_self(), page, 0x4000, FALSE,
							    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
							bindings[j] = (void *)hook_MGCopyAnswer;
						}
					}
				}
			}
		}
		cur += lc->cmdsize;
	}
}

static void
setup_preferences_storage_fix(void)
{
	const char *name = executable_name();
	char bid[256] = { 0 };
	bool is_prefs = (name != NULL && strcmp(name, "Preferences") == 0) ||
	    (bundle_identifier(bid, sizeof(bid)) && strcmp(bid, "com.apple.Preferences") == 0);

	if (!is_prefs) {
		return;
	}
	void *mg = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_LAZY);
	if (mg != NULL) {
		real_MGCopyAnswer = (CFTypeRef (*)(CFStringRef))dlsym(mg, "MGCopyAnswer");
	}
	Class nsbundle = objc_getClass("NSBundle");
	if (nsbundle != Nil) {
		Method m1 = class_getInstanceMethod(nsbundle, sel_registerName("load"));
		Method m2 = class_getInstanceMethod(nsbundle, sel_registerName("loadAndReturnError:"));
		if (m1) orig_bundle_load = (bool (*)(id, SEL))method_setImplementation(m1, (IMP)hook_bundle_load);
		if (m2) orig_bundle_load_err = (bool (*)(id, SEL, void *))method_setImplementation(m2, (IMP)hook_bundle_load_err);
	}
	Class uivc = objc_getClass("UIViewController");
	if (uivc != Nil) {
		Method m3 = class_getInstanceMethod(uivc, sel_registerName("viewWillAppear:"));
		if (m3) orig_vc_appear = (void (*)(id, SEL, bool))method_setImplementation(m3, (IMP)hook_vc_appear);
	}
	_dyld_register_func_for_add_image(storage_rebind_image);
	try_install_storage_hooks();
}

__attribute__((constructor))
static void
hakios_tweaks_init(void)
{
	static bool done;

	if (done) {
		return;
	}
	done = true;
	load_the_tweaks();
	setup_preferences_storage_fix();
}
