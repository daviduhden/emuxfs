/* mount.c */

/*
 * This file belongs to emuxfs, The Enhanced Multiplexed File System (see
 * NOTICE.md).
 *
 * emuxfs uses the FUSE implementation shipped with OpenBSD, through its
 * FUSE 2.6 high-level API.  fuse_setup(3) mounts and daemonizes;
 * fuse_loop(3) runs the single-threaded event loop; fuse_destroy(3) invokes
 * the destroy callback.  The FUSE device is opened and the filesystem is
 * mounted before any pledge(2)/unveil(2) policy is applied, and unmount(2) is
 * not called afterwards because it is not permitted under pledge(2); the
 * kernel detaches the filesystem when the process closes the FUSE device on
 * exit.  See SECURITY.md and RECOVERY.md.
 */

// clang-format off
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ds.h"
#include "emuxfs.h"
#include "ops.h"
#include "sandbox.h"
// clang-format on

static void
emuxfs_mount_usage(void)
{
	EMUXFS_TRACE("enter");
	fprintf(stderr, "usage: emuxfs mount [-f] mount_point directory ...\n");
}

static void
emuxfs_mount_teardown(struct fuse *fuse, char *mp)
{
	EMUXFS_TRACE("enter");
	/*
	 * fuse_destroy(3) invokes the destroy callback, which flushes any
	 * buffered write and detaches the array.  It does not unmount:
	 * unmount(2) is not covered by any pledge(2) promise, and the kernel
	 * detaches the filesystem when the FUSE device is closed as the
	 * process exits.  emuxfs_final() is idempotent and acts as a fallback.
	 */
	fuse_destroy(fuse);
	emuxfs_final();
	free(mp);
}

/*
 * Set up the FUSE mount, verify the array-wide sequence number, mount the
 * filesystem, and only then restrict visibility and system calls.  libfuse
 * performs mount(2) before pledge(2) is applied.  The single-threaded
 * fuse_loop() is deliberate: the transaction engine and global state are not
 * thread-safe.  Teardown runs on every exit path after fuse_setup succeeds.
 */
EMUXFS int
emuxfs_mount_main(int argc, char *argv[])
{
	EMUXFS_TRACE("enter");
	int	     n, rc;
	char	    *fuse_argv[8];
	char	    *mp;
	struct fuse *fuse;

	if (emuxfs_parse_args(argc, argv, 0)) {
		emuxfs_mount_usage();
		exit(1);
	}
	switch (emuxfs_paths_absolutize(&emuxfs_cmdline, true)) {
	case 0:
		break;
	case 2:
		fprintf(stderr,
		    "Error: the mount point and array directories "
		    "must not contain one another.\n");
		exit(1);
	default:
		fprintf(
		    stderr, "Error: Unable to resolve array directories.\n");
		exit(1);
	}

	if (emuxfs_init(0, 0))
		exit(-1);

	switch (emuxfs_dev_seq_check()) {
	case 0:
		break; /* Match. */
	case 1:
		emuxfs_final();
		exit(-1); /* Error. */
	case 2:
		/*
		 * emuxfs_init() marked every device mounted.  Finalize before
		 * exiting so a later mount is not refused because a previous
		 * attempt left 'mounted = 1' behind.
		 */
		emuxfs_final();
		exit(1); /* Mismatch.  Error message already printed. */
	default:
		emuxfs_final();
		exit(-1); /* Programming error. */
	}

	n = 0;
	fuse_argv[n++] = argv[0];
	if (emuxfs_cmdline.f)
		fuse_argv[n++] = "-f";
	fuse_argv[n++] = "-ouse_ino";
	fuse_argv[n++] = "-oallow_other";
	fuse_argv[n++] = emuxfs_cmdline.mp_path;

	mp = nullptr;
	fuse = fuse_setup(n, fuse_argv, &emuxfs_fuse_ops,
	    sizeof(emuxfs_fuse_ops), &mp, nullptr, nullptr);
	EMUXFS_TRACE("fuse_setup %s", fuse == nullptr ? "nullptr" : "ok");
	if (fuse == nullptr) {
		fprintf(stderr, "Error: Unable to mount %s.\n",
		    emuxfs_cmdline.mp_path);
		emuxfs_final();
		exit(1);
	}

	/*
	 * The FUSE device is open and the filesystem is mounted, so nothing
	 * outside the array directories needs to remain visible and no
	 * privileged syscalls need to remain available.
	 */
	if (emuxfs_sandbox_unveil_mirrors(&emuxfs_cmdline)) {
		EMUXFS_TRACE("unveil mirrors failed");
		fprintf(stderr,
		    "Error: Unable to restrict filesystem "
		    "visibility.\n");
		emuxfs_mount_teardown(fuse, mp);
		exit(1);
	}
	if (emuxfs_sandbox_unveil_lock()) {
		EMUXFS_TRACE("unveil lock failed");
		emuxfs_mount_teardown(fuse, mp);
		exit(1);
	}
	if (emuxfs_sandbox_pledge(EMUXFS_PLEDGE_MOUNT)) {
		EMUXFS_TRACE("pledge failed");
		fprintf(stderr, "Error: Unable to restrict system calls.\n");
		emuxfs_mount_teardown(fuse, mp);
		exit(1);
	}

	EMUXFS_TRACE("entering fuse_loop");
	rc = fuse_loop(fuse);
	EMUXFS_TRACE("fuse_loop returned %d", rc);
	emuxfs_mount_teardown(fuse, mp);

	return (rc == -1) ? 1 : 0;
}
