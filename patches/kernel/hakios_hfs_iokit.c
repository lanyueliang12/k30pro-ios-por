#include <sys/param.h>
#include <sys/systm.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <pexpert/pexpert.h>

#include "core/hfs.h"
#include "core/hfs_dbg.h"
#include "core/hfs_cnode.h"
#include "core/hfs_iokit.h"

#ifndef panic_on_assert
bool panic_on_assert = false;
#endif
#if DEBUG
bool hfs_corruption_panics = true;
#endif

extern struct vnodeopv_desc hfs_vnodeop_opv_desc;
extern struct vnodeopv_desc hfs_specop_opv_desc;
#if FIFO
extern struct vnodeopv_desc hfs_fifoop_opv_desc;
#endif
extern const struct vfsops hfs_vfsops;

static vfstable_t hakios_hfs_vfs_handle;

int
hfs_is_ejectable(__unused const char *cdev_name)
{
	return 0;
}

void
hfs_iterate_media_with_content(__unused const char *content_uuid_cstring,
    __unused int (*func)(const char *bsd_name, const char *uuid_str, void *arg),
    __unused void *arg)
{
}

kern_return_t
hfs_get_platform_serial_number(__unused char *serial_number_str, __unused uint32_t len)
{
	return KERN_FAILURE;
}

void hakios_hfs_register(void);

void
hakios_hfs_register(void)
{
	if (hakios_hfs_vfs_handle != NULL) {
		return;
	}

#ifndef panic_on_assert
	panic_on_assert = (PE_i_can_has_kernel_configuration() & kPEICanHasAssertions) != 0;
#endif
#if DEBUG
	PE_parse_boot_argn("hfs_corruption_panics", &hfs_corruption_panics, sizeof(hfs_corruption_panics));
#endif

	struct vnodeopv_desc *op_descs[] = {
		&hfs_vnodeop_opv_desc,
		&hfs_specop_opv_desc,
#if FIFO
		&hfs_fifoop_opv_desc,
#endif
	};

#ifndef VFS_TBLVNOP_SECLUDE_RENAME
#define VFS_TBLVNOP_SECLUDE_RENAME 0
#endif

	struct vfs_fsentry vfe = {
		.vfe_vfsops = (struct vfsops *)(uintptr_t)&hfs_vfsops,
		.vfe_vopcnt = (int)(sizeof(op_descs) / sizeof(op_descs[0])),
		.vfe_opvdescs = op_descs,
		.vfe_fsname = "hfs",
		.vfe_flags = (VFS_TBLNOTYPENUM | VFS_TBLLOCALVOL | VFS_TBLREADDIR_EXTENDED
		              | VFS_TBL64BITREADY | VFS_TBLVNOP_PAGEOUTV2 | VFS_TBLVNOP_PAGEINV2
		              | VFS_TBLTHREADSAFE | VFS_TBLCANMOUNTROOT | VFS_TBLVNOP_SECLUDE_RENAME
		              | VFS_TBLNATIVEXATTR)
	};

	int ret = vfs_fsadd(&vfe, &hakios_hfs_vfs_handle);
	if (ret != 0) {
		printf("hakios_hfs: vfs_fsadd failed: %d\n", ret);
		hakios_hfs_vfs_handle = NULL;
		return;
	}

	hfs_init_zones();
	/* Built-in XNU already registers HFS SYSCTL_* nodes via __sysctl_set in sysctl_mib_init() */
	_hfs_max_origins = 16;
	_hfs_max_file_origins = 16;
	printf("hakios_hfs: built-in HFS+ registered (journaled + case-sensitive)\n");
}
