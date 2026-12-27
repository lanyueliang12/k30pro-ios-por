	case FSIOC_CAS_BSDFLAGS:
		return hfs_cas_bsdflags(hfsmp, vp, ap);

	/*
	 * APFS 'J' fsctls issued by FileProvider.framework on the HFS+ /private/var
	 * volume ("On My iPhone" and Safari Downloads). Returning ENOTTY here breaks
	 * directory resolution (_fpfs_openbyid_ext -> _fpfs_pkg_dirstat 0xc0284a20)
	 * as well as syncroot, evictability, and move/import operations.
	 *
	 * The default below stays ENOTTY so iOS dyld root-volume probing behaves as
	 * expected (see bsd/miscfs/apfs/apfs_vnops.c).
	 */
	case 0x40044a48: { /* _IOR('J', 72, uint32_t) - _fpfs_fget_syncroot */
		if (ap->a_data == NULL) {
			return EINVAL;
		}
		*(uint32_t *)ap->a_data = 0;
		return 0;
	}

	case 0x40084a4a:   /* _IOR('J', 74, uint64_t) - parent syncroot */
	case 0x40084a47:   /* _IOR('J', 71, uint64_t) - is_evictable */
	case 0xc0084a5e: { /* _IOWR('J', 94, uint64_t) - expects 0 or returns EBUSY */
		if (ap->a_data == NULL) {
			return EINVAL;
		}
		*(uint64_t *)ap->a_data = 0;
		return 0;
	}

	case 0xc0284a20: { /* _IOWR('J', 32, 40B) - _fpfs_pkg_dirstat */
		static int said_dirstat;
		if (ap->a_data == NULL) {
			return EINVAL;
		}
		if (!said_dirstat) {
			said_dirstat = 1;
			printf("hfs: 'J' pkg_dirstat returns ENOTSUP; StorageData falls back to getattrlistbulk\n");
		}
		/*
		 * HFS+ does not maintain a recursive directory size. Returning
		 * success with total_size = 0 makes StorageData's
		 * STMSizeOfFileTree trust a zero-byte app container, so every
		 * third-party app disappears into "System Data".  Report the
		 * unsupported operation instead: StorageData then sizes the tree
		 * with its getattrlistbulk walk, and FileProvider treats ENOTSUP
		 * as a demoted/unsupported package rather than a fatal error.
		 * See 12-hfs-pkg-dirstat-enotsup.patch.
		 */
		return ENOTSUP;
	}

	case 0xc0204a5f: { /* _IOWR('J', 95, 32B) */
		if (ap->a_data == NULL) {
			return EINVAL;
		}
		bzero(ap->a_data, 32);
		return 0;
	}

	case 0x80044a48:   /* _IOW('J', 72, uint32_t) - _fpfs_fset_syncroot */
	case 0x80084a02:   /* _IOW('J', 2, uint64_t) - _fpfs_pkg_enable_dirstat */
	case 0x80104a39:   /* _IOW('J', 57, 16B) */
	case 0x80204a4c:   /* _IOW('J', 76, 32B) */
	case 0xc0084a44:   /* _IOWR('J', 68, 8B) */
	case 0xc0184a4f:   /* _IOWR('J', 79, 24B) */
	case 0xc0204a45:   /* _IOWR('J', 69, 32B) */
		return 0;

	default:
		return (ENOTTY);
	}

	return 0;
}

/*
 * select
 */
int
hfs_vnop_select(__unused struct vnop_select_args *ap)
