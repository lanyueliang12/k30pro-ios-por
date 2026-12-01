#ifndef _HAKIOS_HFS_COMPAT_H_
#define _HAKIOS_HFS_COMPAT_H_

#include <TargetConditionals.h>
#ifndef TARGET_OS_IPHONE
#define TARGET_OS_IPHONE 1
#endif
#ifndef TARGET_OS_SIMULATOR
#define TARGET_OS_SIMULATOR 0
#endif

/* Built-in XNU integration without external kext / AppleKeyStore */
#define CONFIG_PROTECT 0
#define QUOTA 0
#define CONFIG_SECLUDED_RENAME 1
#define HFS_COMPRESSION 0
#define OSKextGetCurrentLoadTag() 0
#define ubc_create_upl ubc_create_upl_external
#include <sys/types.h>
#include <stddef.h>
#include <sys/decmpfs.h>

#define hfs_file_is_compressed(cp, nolock) (0)
#define VTOCMP(vp) ((void *)0)
#define decmpfs_cnode_cmp_type(cmp) (0U)
#ifndef DATALESS_CMPFS_TYPE
#define DATALESS_CMPFS_TYPE (1U)
#endif
#define decmpfs_update_attributes(vp, vap) (0)

extern int kernel_sysctlbyname(const char *name, void *oldp, size_t *oldlenp,
    void *newp, size_t newlen);
#define sysctlbyname kernel_sysctlbyname

#endif /* _HAKIOS_HFS_COMPAT_H_ */
