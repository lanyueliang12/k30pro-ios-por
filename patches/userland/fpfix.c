#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <unistd.h>

extern int ffsctl(int fd, unsigned long request, void *arg, unsigned int options);

#define DYLD_INTERPOSE(_replacement, _replacee) \
	__attribute__((used)) static struct { const void *replacement; const void *replacee; } \
	_interpose_##_replacee __attribute__((section("__DATA,__interpose"))) = { \
		(const void *)(unsigned long)&_replacement, \
		(const void *)(unsigned long)&_replacee \
	};

static void
say(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	int n;
	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n > (int)sizeof(buf) - 1) n = (int)sizeof(buf) - 1;
	if (n > 0) write(2, buf, (size_t)n);
}

static BOOL (*orig_isEligibleForFPFS)(id, SEL, const struct statfs *);
static BOOL
hook_isEligibleForFPFS(id self, SEL _cmd, const struct statfs *st)
{
	BOOL ret = orig_isEligibleForFPFS ? orig_isEligibleForFPFS(self, _cmd, st) : NO;
	if (st) {
		say("fpfix: isEligibleForFPFS mnt=%s from=%s type=%s flags=%#x -> orig=%d\n",
		    st->f_mntonname, st->f_mntfromname, st->f_fstypename, st->f_flags, ret);
		if (!ret && (st->f_flags & MNT_RDONLY) == 0 && (st->f_flags & MNT_LOCAL) != 0 &&
		    strcmp(st->f_fstypename, "hfs") == 0) {
			say("fpfix: allowing hfs local rw volume %s\n", st->f_mntonname);
			return YES;
		}
	} else {
		say("fpfix: isEligibleForFPFS st=NULL -> orig=%d\n", ret);
	}
	return ret;
}

static unsigned int (*orig_resolveRole)(id, SEL, const struct statfs *);
static unsigned int
hook_resolveRole(id self, SEL _cmd, const struct statfs *st)
{
	unsigned int r = orig_resolveRole ? orig_resolveRole(self, _cmd, st) : 0;
	if (st) {
		say("fpfix: resolveRole mnt=%s type=%s -> orig=%u\n",
		    st->f_mntonname, st->f_fstypename, r);
		if (r == 0 && strcmp(st->f_fstypename, "hfs") == 0 &&
		    strcmp(st->f_mntonname, "/private/var") == 0) {
			say("fpfix: forcing role=1 for /private/var\n");
			return 1;
		}
	}
	return r;
}

static id (*orig_fpVolumeUUID)(id, SEL);
static id
hook_fpVolumeUUID(id self, SEL _cmd)
{
	id res = orig_fpVolumeUUID ? orig_fpVolumeUUID(self, _cmd) : nil;
	id path = ((id(*)(id, SEL))objc_msgSend)(self, sel_registerName("path"));
	const char *ps = path ? ((const char *(*)(id, SEL))objc_msgSend)(path, sel_registerName("UTF8String")) : "?";
	id desc = res ? ((id(*)(id, SEL))objc_msgSend)(res, sel_registerName("description")) : nil;
	const char *ds = desc ? ((const char *(*)(id, SEL))objc_msgSend)(desc, sel_registerName("UTF8String")) : "<nil>";
	say("fpfix: fp_volumeUUID(%s) -> %s\n", ps ? ps : "?", ds ? ds : "<nil>");
	return res;
}

static BOOL (*orig_maintainDirstat)(id, SEL, id *);
static BOOL
hook_maintainDirstat(id self, SEL _cmd, id *err)
{
	id lerr = nil;
	BOOL r = orig_maintainDirstat ? orig_maintainDirstat(self, _cmd, err ? err : &lerr) : NO;
	say("fpfix: maintainDirstatWithError -> %d\n", r);
	return r;
}

static id (*orig_retrieveDirstat)(id, SEL, id *);
static id
hook_retrieveDirstat(id self, SEL _cmd, id *err)
{
	id lerr = nil;
	id r = orig_retrieveDirstat ? orig_retrieveDirstat(self, _cmd, err ? err : &lerr) : nil;
	say("fpfix: retrieveDirstatGenCountWithError -> %p\n", (void *)r);
	return r;
}

static BOOL (*orig_loadHomeVolume)(id, SEL);
static BOOL
hook_loadHomeVolume(id self, SEL _cmd)
{
	BOOL r = orig_loadHomeVolume ? orig_loadHomeVolume(self, _cmd) : NO;
	say("fpfix: loadHomeVolume -> %d\n", r);
	return r;
}

static void (*orig_serverSetup)(id, SEL);
static void
hook_serverSetup(id self, SEL _cmd)
{
	say("fpfix: FPDServer _setup called\n");
	if (orig_serverSetup) orig_serverSetup(self, _cmd);
}

static int
hook_ffsctl(int fd, unsigned long request, void *arg, unsigned int options)
{
	int r = ffsctl(fd, request, arg, options);
	if (r < 0) {
		int e = errno;
		if (e == ENOTTY || ((request >> 8) & 0xff) == 'J') {
			const char *pn = getprogname();
			say("fpfix[%s]: ffsctl(fd=%d req=%#lx) -> -1 errno=%d (%s)\n",
			    pn ? pn : "?", fd, request, e, strerror(e));
		}
		errno = e;
	}
	return r;
}
DYLD_INTERPOSE(hook_ffsctl, ffsctl)

__attribute__((constructor))
static void
fpfix_init(void)
{
	const char *name = getprogname();
	if (!name) return;
	if (strcmp(name, "fileproviderd") != 0 &&
	    strcmp(name, "LocalStorageFileProvider") != 0 &&
	    strcmp(name, "Files") != 0 &&
	    strcmp(name, "DesktopServicesHelper") != 0 &&
	    strcmp(name, "MobileSafari") != 0 &&
	    strcmp(name, "com.apple.DocumentManagerCore.Downloads") != 0 &&
	    strcmp(name, "dl_probe") != 0)
		return;
	setenv("OS_ACTIVITY_DT_MODE", "YES", 1);
	say("fpfix: loaded in %s pid=%d\n", name, getpid());

	Class cVol = objc_getClass("FPDVolume");
	if (cVol) {
		Method m = class_getInstanceMethod(cVol, sel_registerName("isEligibleForFPFS:"));
		if (m) {
			orig_isEligibleForFPFS = (BOOL(*)(id, SEL, const struct statfs *))method_getImplementation(m);
			method_setImplementation(m, (IMP)hook_isEligibleForFPFS);
			say("fpfix: hooked -[FPDVolume isEligibleForFPFS:]\n");
		}
		m = class_getInstanceMethod(cVol, sel_registerName("resolveRoleForVolume:"));
		if (m) {
			orig_resolveRole = (unsigned int(*)(id, SEL, const struct statfs *))method_getImplementation(m);
			method_setImplementation(m, (IMP)hook_resolveRole);
		}
	} else {
		say("fpfix: FPDVolume class NOT found\n");
	}

	Class cMgr = objc_getClass("FPDVolumeManager");
	if (cMgr) {
		Method m = class_getInstanceMethod(cMgr, sel_registerName("loadHomeVolume"));
		if (m) {
			orig_loadHomeVolume = (BOOL(*)(id, SEL))method_getImplementation(m);
			method_setImplementation(m, (IMP)hook_loadHomeVolume);
		}
	}

	Class cSrv = objc_getClass("FPDServer");
	if (cSrv) {
		Method m = class_getInstanceMethod(cSrv, sel_registerName("_setup"));
		if (m) {
			orig_serverSetup = (void(*)(id, SEL))method_getImplementation(m);
			method_setImplementation(m, (IMP)hook_serverSetup);
		}
	}

	Class cDet = objc_getClass("FPDSubtreeChangeDetector");
	if (cDet) {
		Method m = class_getInstanceMethod(cDet, sel_registerName("maintainDirstatWithError:"));
		if (m) {
			orig_maintainDirstat = (BOOL(*)(id, SEL, id *))method_getImplementation(m);
			method_setImplementation(m, (IMP)hook_maintainDirstat);
		}
		m = class_getInstanceMethod(cDet, sel_registerName("retrieveDirstatGenCountWithError:"));
		if (m) {
			orig_retrieveDirstat = (id(*)(id, SEL, id *))method_getImplementation(m);
			method_setImplementation(m, (IMP)hook_retrieveDirstat);
		}
	}

	Class cURL = objc_getClass("NSURL");
	if (cURL) {
		Method m = class_getInstanceMethod(cURL, sel_registerName("fp_volumeUUID"));
		if (m) {
			orig_fpVolumeUUID = (id(*)(id, SEL))method_getImplementation(m);
			method_setImplementation(m, (IMP)hook_fpVolumeUUID);
		}
	}
}
