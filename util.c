/* util.c */

/*
 * This file belongs to emuxfs, The Enhanced Multiplexed File System (see
 * NOTICE.md).
 *
 * Shared filesystem primitives: path handling, directory walking, readback
 * verification, metadata recomputation for ancestors, restoration of
 * individual nodes and directories, and the restore-queue drain.  Validation
 * (emuxfs_readback and the desc.c checksum helpers) is deliberately separate
 * from repair (the emuxfs_restore_* functions) so validation can be tested
 * without writing.
 */

// clang-format off
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/syslimits.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "chk.h"
#include "ds.h"
#include "emuxfs.h"
#include "fault.h"
// clang-format on

struct emuxfs_args emuxfs_cmdline;

/*
 * Return 1 if 'child' is 'parent' itself or lies beneath it.  Both paths must
 * be canonical absolute paths without a trailing slash (except for "/").  The
 * comparison is component-wise so that "/a/bc" is not treated as being under
 * "/a/b".
 */
static bool
emuxfs_path_within(const char *parent, const char *child)
{
	size_t plen;

	plen = strlen(parent);
	if (plen == 0)
		return false;
	if (strncmp(parent, child, plen) != 0)
		return false;
	if (child[plen] == '\0')
		return true; /* Equal. */
	if (parent[plen - 1] == '/')
		return true; /* Parent is the root directory. */
	return child[plen] == '/';
}

/*
 * Replace any mount point and each array directory with its canonical
 * absolute path, then refuse a topology in which the mount point and a mirror
 * directory contain one another.  The native libfuse daemonizes and changes
 * the working directory to "/", after which a relative path would resolve
 * incorrectly, so the paths must be absolute before the sandbox is
 * configured.  A self-referential topology (the mounted filesystem inside its
 * own backing storage or vice versa) would make the serving process traverse
 * the mount it is serving and deadlock, so it is rejected here.
 *
 * Returns 0 on success, 2 for an unsafe topology, 1 otherwise.
 */
EMUXFS int
emuxfs_paths_absolutize(struct emuxfs_args *args, bool mounting)
{
	EMUXFS_TRACE("enter");
	size_t i;
	char  *rp;

	if (mounting) {
		rp = realpath(args->mp_path, nullptr);
		if (rp == nullptr)
			return 1;
		if (strlcpy(args->mp_path, rp, PATH_MAX) >= PATH_MAX) {
			free(rp);
			return 1;
		}
		free(rp);
	}

	for (i = 0; i < args->dev_count; ++i) {
		rp = realpath(args->dev_paths[i], nullptr);
		if (rp == nullptr)
			return 1;
		if (strlcpy(args->dev_paths[i], rp, PATH_MAX) >= PATH_MAX) {
			free(rp);
			return 1;
		}
		free(rp);
	}

	for (i = 0; mounting && i < args->dev_count; ++i) {
		if (emuxfs_path_within(args->mp_path, args->dev_paths[i]) ||
		    emuxfs_path_within(args->dev_paths[i], args->mp_path))
			return 2;
	}

	/*
	 * Mirror directories must be disjoint: one device inside another
	 * would make the outer copy include the inner .muxfs directory and
	 * would let a restore write through the inner array.
	 */
	for (i = 0; i < args->dev_count; ++i) {
		size_t j;

		for (j = i + 1; j < args->dev_count; ++j) {
			if (emuxfs_path_within(
				args->dev_paths[i], args->dev_paths[j]) ||
			    emuxfs_path_within(
				args->dev_paths[j], args->dev_paths[i]))
				return 2;
		}
	}

	return 0;
}

/*
 * emuxfs_pushdir() stores a struct dirent * array in an allocation obtained
 * from the dynamic stack, whose alignment is EMUXFS_MEM_ALIGN.
 */
static_assert(EMUXFS_MEM_ALIGN >= alignof(struct dirent *),
    "the dynamic stack must align the dirent pointer arrays it stores");

static int emuxfs_restore_reg(
    dind, dind, const char *, int, struct stat *, struct emuxfs_meta *);
static int emuxfs_restore_symlink(
    dind, dind, const char *, struct stat *, struct emuxfs_meta *);

/*
 * This enum classifies the difference of a directory's content with respect to
 * the influence of a single specified file.
 */
enum emuxfs_dir_patch_type {
	EMUXFS_SUBSTITUTE, /* The content of the file is different. */
	EMUXFS_PLUS,  /* The filename is not listed in the base directory. */
	EMUXFS_MINUS, /* The filename is not listed in the patched directory. */
};
struct emuxfs_dir_patch {
	enum emuxfs_dir_patch_type type;
	const char		  *fname;
	const uint8_t		  *sum;
};
/*
 * Compute both the current directory checksum and the checksum it would have
 * after applying one pending patch.  The patch describes a single child name
 * as it differs between the pre-image and post-image: substitute its metadata
 * checksum, add a missing name, or remove an existing name.  Entries are
 * visited in sorted order, so the digest covers (name, child meta checksum)
 * pairs in a stable order.  The explicit match checks detect a caller whose
 * patch description does not agree with the actual directory contents.
 */
static int
emuxfs_dir_patch_sums(uint8_t *as_is_out, uint8_t *with_patch_out,
    enum emuxfs_chk_alg_type alg, dind dev_index, int dirfd,
    struct emuxfs_dir *dir, struct emuxfs_dir_patch *patch)
{
	EMUXFS_TRACE("enter");
	int		   rc;
	size_t		   chksz;
	struct stat	   subst;
	struct dirent	  *dirent;
	size_t		   i, dnamelen, fnamelen, entind1, entind2;
	const char	  *dname;
	bool		   match;
	ino_t		   subino;
	struct emuxfs_meta submeta;
	struct emuxfs_chk  as_is_content_chk, with_patch_content_chk;
	bool		   patched;
	const char	  *pstage;
	const char	  *pbadname;
	int		   pbadidx, pbaderrno;

	rc = 1;
	pstage = "start";
	pbadname = "?";
	pbadidx = -1;
	pbaderrno = 0;

	chksz = emuxfs_chk_size(alg);
	fnamelen = strlen(patch->fname);

	emuxfs_chk_init(&as_is_content_chk, alg);
	emuxfs_chk_init(&with_patch_content_chk, alg);

	entind1 = 0;
	for (i = 0; i < dir->ent_count; ++i) {
		dirent = dir->ent_array[i];
		dname = dirent->d_name;
		dnamelen = dirent->d_namlen;
		if ((dnamelen == 1) && (strncmp(".", dname, 1) == 0))
			continue;
		if ((dnamelen == 2) && (strncmp("..", dname, 2) == 0))
			continue;
		if ((dnamelen == 6) && (strncmp(".muxfs", dname, 6) == 0))
			continue;
		if (strcmp(dname, patch->fname) >= 0)
			break;
		++entind1;
	}

	patched = false;
	entind2 = 0;
	for (i = 0; i < dir->ent_count; ++i) {
		dirent = dir->ent_array[i];
		dname = dirent->d_name;
		dnamelen = dirent->d_namlen;
		if ((dnamelen == 1) && (strncmp(".", dname, 1) == 0))
			continue;
		if ((dnamelen == 2) && (strncmp("..", dname, 2) == 0))
			continue;
		if ((dnamelen == 6) && (strncmp(".muxfs", dname, 6) == 0))
			continue;
		if (fstatat(dirfd, dname, &subst, AT_SYMLINK_NOFOLLOW)) {
			pstage = "fstatat";
			pbadname = dname;
			pbadidx = (int)i;
			pbaderrno = errno;
			goto out;
		}
		subino = subst.st_ino;
		if (emuxfs_meta_read(&submeta, dev_index, subino)) {
			pstage = "meta_read";
			pbadname = dname;
			pbadidx = (int)i;
			pbaderrno = errno;
			goto out;
		}
		emuxfs_chk_update(
		    &as_is_content_chk, (uint8_t *)dname, dnamelen);
		emuxfs_chk_update(
		    &as_is_content_chk, &submeta.checksums[0], chksz);
		if (entind2 == entind1) {
			patched = true;
			match = ((dnamelen == fnamelen) &&
			    (strncmp(patch->fname, dname, fnamelen) == 0));
			if (patch->type == EMUXFS_MINUS) {
				if (!match) {
					pstage = "minus_nomatch";
					goto out;
				}
				++entind2;
				continue;
			}
			emuxfs_chk_update(&with_patch_content_chk,
			    (uint8_t *)patch->fname, fnamelen);
			emuxfs_chk_update(
			    &with_patch_content_chk, patch->sum, chksz);
			switch (patch->type) {
			case EMUXFS_SUBSTITUTE:
				if (!match) {
					pstage = "subst_nomatch";
					goto out;
				}
				++entind2;
				continue;
				break;
			case EMUXFS_PLUS:
				if (match) {
					pstage = "plus_match";
					goto out;
				}
				break;
			default:
				exit(-1); /* Programming error. */
			}
		}
		emuxfs_chk_update(
		    &with_patch_content_chk, (uint8_t *)dname, dnamelen);
		emuxfs_chk_update(
		    &with_patch_content_chk, &submeta.checksums[0], chksz);
		++entind2;
	}
	if (!patched) {
		if (patch->type != EMUXFS_PLUS) {
			pstage = "unpatched";
			goto out;
		}
		emuxfs_chk_update(
		    &with_patch_content_chk, (uint8_t *)patch->fname, fnamelen);
		emuxfs_chk_update(&with_patch_content_chk, patch->sum, chksz);
	}
	emuxfs_chk_final(as_is_out, &as_is_content_chk);
	emuxfs_chk_final(with_patch_out, &with_patch_content_chk);

	rc = 0;
out:
	if (rc != 0)
		EMUXFS_TRACE("dir_patch_sums: fail type=%d fname=%s stage=%s "
			     "badidx=%d badname=%s errno=%d\n",
		    (int)patch->type, patch->fname, pstage, pbadidx, pbadname,
		    pbaderrno);
	return rc;
}

/*
 * Recompute one directory's metadata after a child operation.  The operation
 * has already been applied, so the patch is derived backwards: a CREATE looks
 * like removing a name from the post-image, DELETE looks like adding the old
 * name, and UPDATE substitutes the old child checksum.  The pre-image in
 * meta.db must match the computed pre-image exactly; otherwise the directory
 * was changed outside emuxfs and the caller must not overwrite its metadata.
 */
EMUXFS int
emuxfs_dir_meta_recompute(struct emuxfs_cud *pcud_out, dind dev_index,
    const struct emuxfs_cud *ccud_in)
{
	EMUXFS_TRACE("enter");
	int			 rc;
	struct emuxfs_dev	*dev;
	int			 root_fd, dirfd;
	struct stat		 st;
	enum emuxfs_chk_alg_type alg;
	size_t			 chksz;
	ino_t			 ino;
	struct emuxfs_dir	 dir;
	struct emuxfs_desc	 pre_desc, post_desc;
	uint64_t		 eno;
	struct emuxfs_meta	 db_pre_meta, pre_meta, post_meta;
	struct emuxfs_dir_patch	 patch;
	const char		*dstage;

	rc = 1;
	dstage = "start";

	if (emuxfs_dev_get(&dev, dev_index, 0))
		goto out;
	root_fd = dev->root_fd;
	alg = dev->conf.chk_alg_type;
	chksz = emuxfs_chk_size(alg);

	dstage = "pushdir";
	if (emuxfs_pushdir(&dir, root_fd, ccud_in->path))
		goto out;

	dstage = "openat";
	if ((dirfd = openat(root_fd, ccud_in->path, O_RDONLY | O_NOFOLLOW)) ==
	    -1)
		goto out2;
	dstage = "fstat";
	if (fstat(dirfd, &st))
		goto out3;
	dstage = "notdir";
	if (!S_ISDIR(st.st_mode))
		goto out3;
	ino = st.st_ino;
	dstage = "db_meta_read";
	if (emuxfs_meta_read(&db_pre_meta, dev_index, ino))
		goto out3;
	eno = db_pre_meta.header.eno;
	dstage = "pre_desc";
	if (emuxfs_desc_init_from_stat(&pre_desc, &st, eno))
		goto out3;
	dstage = "post_desc";
	if (emuxfs_desc_init_from_stat(&post_desc, &st, eno))
		goto out3;

	/*
	 * If this seems backwards it is because we are differencing the
	 * directory after having applied the operation.
	 */
	switch (ccud_in->type) {
	case EMUXFS_CUD_CREATE:
		patch.type = EMUXFS_MINUS;
		break;
	case EMUXFS_CUD_UPDATE:
		patch.type = EMUXFS_SUBSTITUTE;
		break;
	case EMUXFS_CUD_DELETE:
		patch.type = EMUXFS_PLUS;
		break;
	default:
		exit(-1); /* Programming error. */
	}
	patch.fname = ccud_in->fname;
	patch.sum = &ccud_in->pre_meta.checksums[0];

	dstage = "patch_sums";
	if (emuxfs_dir_patch_sums(post_desc.content_checksum,
		pre_desc.content_checksum, alg, dev_index, dirfd, &dir, &patch))
		goto out3;

	pre_meta.header = post_meta.header = (struct emuxfs_meta_header){
	    .flags = MF_ASSIGNED,
	    .eno = eno,
	};
	emuxfs_desc_chk_meta(&pre_meta.checksums[0], &pre_desc, alg);
	emuxfs_desc_chk_meta(&post_meta.checksums[0], &post_desc, alg);
	memcpy(&pre_meta.checksums[chksz], pre_desc.content_checksum, chksz);
	memcpy(&post_meta.checksums[chksz], post_desc.content_checksum, chksz);

	if (bcmp(&pre_meta.checksums[0], &db_pre_meta.checksums[0], chksz) !=
	    0) {
		EMUXFS_TRACE("dir_meta_recompute: pre meta checksum "
			     "dev=%lu path=%s\n",
		    (unsigned long)dev_index, ccud_in->path);
		goto out3;
	}
	if (bcmp(&pre_meta.checksums[chksz], &db_pre_meta.checksums[chksz],
		chksz) != 0) {
		EMUXFS_TRACE("dir_meta_recompute: pre content checksum "
			     "dev=%lu path=%s\n",
		    (unsigned long)dev_index, ccud_in->path);
		goto out3;
	}

	dstage = "meta_write";
	if (emuxfs_meta_write(&post_meta, dev_index, ino))
		goto out3;

	if (fsync(dev->meta_fd))
		exit(-1);

	dstage = "readback";
	if (emuxfs_readback(dev_index, ccud_in->path, 0, &post_meta))
		goto out3;

	pcud_out->type = EMUXFS_CUD_UPDATE;
	pcud_out->pre_meta = pre_meta;
	rc = 0;
out3:
	if (close(dirfd))
		exit(-1);
out2:
	if (emuxfs_popdir(&dir))
		exit(-1);
out:
	if (rc != 0)
		EMUXFS_TRACE("dir_meta_recompute: fail path=%s stage=%s\n",
		    ccud_in->path, dstage);
	return rc;
}

/*
 * Returns true if 'path' points to the root directory, otherwise false.
 * Assumes that 'path' has been through emuxfs_path_sanitize().
 */
static bool
emuxfs_path_is_root(const char *path)
{
	EMUXFS_TRACE("enter");
	return strcmp(".", path) == 0;
}

/*
 * Computes the meta checksum of 'path' in dev 'i'.  If the computed checksum
 * does not match that in the meta.db file then 1 is returned.  Otherwise 0 is
 * returned.  If 'shallow' is non-zero then the content checksum used to
 * compute the meta checksum will be taken from that in the meta.db file,
 * otherwise the content checksum will be computed from the file content.  If
 * 'expected' is not nullptr and the computed checksum does not match that in
 * 'expected' then 1 is returned.
 */
EMUXFS int
emuxfs_readback(
    dind i, const char *path, bool shallow, const struct emuxfs_meta *expected)
{
	EMUXFS_TRACE("enter");
	struct emuxfs_dev	*dev;
	int			 root_fd;
	enum emuxfs_chk_alg_type alg;
	size_t			 chksz;
	struct stat		 st;
	ino_t			 ino;
	struct emuxfs_meta	 meta;
	uint64_t		 eno;
	struct emuxfs_desc	 desc;
	uint8_t			 meta_chk_buf[EMUXFS_CHKSZ_MAX];

	if (emuxfs_dev_get(&dev, i, 0))
		goto fail;
	root_fd = dev->root_fd;
	alg = dev->conf.chk_alg_type;
	chksz = emuxfs_chk_size(alg);
	if (fstatat(root_fd, path, &st, AT_SYMLINK_NOFOLLOW)) {
		EMUXFS_TRACE("readback: fstatat dev=%lu path=%s\n",
		    (unsigned long)i, path);
		goto fail;
	}
	ino = st.st_ino;
	if (emuxfs_meta_read(&meta, i, ino)) {
		EMUXFS_TRACE("readback: meta_read dev=%lu ino=%llu path=%s\n",
		    (unsigned long)i, (unsigned long long)ino, path);
		goto fail;
	}
	/*
	 * MF_ASSIGNED is outside the metadata checksum.  Without this check a
	 * cleared or never-assigned meta record could pass readback, because
	 * its checksum may still match a fabricated description.
	 */
	if (meta.header.flags != MF_ASSIGNED) {
		EMUXFS_TRACE("readback: meta flags dev=%lu ino=%llu path=%s\n",
		    (unsigned long)i, (unsigned long long)ino, path);
		goto fail;
	}
	eno = meta.header.eno;
	if (emuxfs_desc_init_from_stat(&desc, &st, eno)) {
		EMUXFS_TRACE("readback: desc_init dev=%lu ino=%llu path=%s\n",
		    (unsigned long)i, (unsigned long long)ino, path);
		goto fail;
	}
	if (shallow)
		memcpy(desc.content_checksum, &meta.checksums[chksz], chksz);
	else {
		if (emuxfs_desc_chk_node_content(&desc, i, path)) {
			EMUXFS_TRACE("readback: content dev=%lu ino=%llu "
				     "path=%s\n",
			    (unsigned long)i, (unsigned long long)ino, path);
			goto fail;
		}
	}
	emuxfs_desc_chk_meta(meta_chk_buf, &desc, alg);
	if (bcmp(meta_chk_buf, &meta.checksums[0], chksz) != 0) {
		EMUXFS_TRACE("readback: meta checksum dev=%lu ino=%llu "
			     "path=%s\n",
		    (unsigned long)i, (unsigned long long)ino, path);
		goto fail;
	}
	/*
	 * Cross-check the eno -> ino mapping.  This detects a crash between
	 * the metadata and assign writes, and stale mappings left by inode
	 * reuse.
	 */
	if (!emuxfs_assign_is_valid(i, ino, eno)) {
		EMUXFS_TRACE("readback: assign dev=%lu ino=%llu eno=%llu "
			     "path=%s\n",
		    (unsigned long)i, (unsigned long long)ino,
		    (unsigned long long)eno, path);
		goto fail;
	}
	if ((expected != nullptr) &&
	    (bcmp(meta_chk_buf, &expected->checksums[0], chksz) != 0)) {
		EMUXFS_TRACE("readback: expected mismatch dev=%lu ino=%llu "
			     "path=%s\n",
		    (unsigned long)i, (unsigned long long)ino, path);
		goto fail;
	}
	return 0;
fail:
	return 1;
}

static void
emuxfs_path_trailing_seps_strip(char *path, size_t path_len)
{
	EMUXFS_TRACE("enter");
	char *sep;

	sep = strrchr(path, '/');
	if (sep == nullptr)
		return;
	while ((size_t)(sep - path) == path_len) {
		*sep = '\0';
		--path_len;
		if (path_len == 0)
			return;
		sep = strrchr(path, '/');
		if (sep == nullptr)
			return;
	}
}

/*
 * Replaces '/' in path with '\0' in order to split the path into directory and
 * filename components.  If fname_out is not nullptr then *fname_out is set to
 * point to the start of the filename component after the replaced '/'.
 * Returns 1 if there was not a preceeding path component, otherwise returns 0.
 */
EMUXFS int
emuxfs_path_pop(const char **fname_out, char *path, size_t *path_len_inout)
{
	EMUXFS_TRACE("enter");
	char  *sep, *fname;
	size_t path_len;

	if (path_len_inout != nullptr)
		path_len = *path_len_inout;
	else
		path_len = strlen(path);

	emuxfs_path_trailing_seps_strip(path, path_len);
	path_len = strlen(path);
	if (path_len == 0)
		return 1;

	sep = strrchr(path, '/');
	if (sep == nullptr)
		return 1;
	fname = sep + 1;
	*sep = '\0';
	path_len = strlen(path);
	if (path_len == 0)
		return 1;
	emuxfs_path_trailing_seps_strip(path, path_len);
	path_len = strlen(path);
	if (path_len == 0)
		return 1;

	if (path_len_inout != nullptr)
		*path_len_inout = path_len;
	if (fname_out != nullptr)
		*fname_out = fname;
	return 0;
}

/*
 * Sanitize a path supplied by the FUSE frontend.  Leading slashes are
 * stripped, an empty result denotes the root and is returned as ".".  Any
 * path containing a "." or ".." component, an empty ("//") component, or a
 * component named ".muxfs" is rejected: ".muxfs" is the private metadata
 * directory and must never be reachable through the filesystem namespace.
 *
 * The kernel normally hands over canonicalised paths, so a rejection here
 * indicates either a programming error or an attempt to traverse outside the
 * mirrored tree; both warrant failing the operation rather than resolving the
 * path.
 */
EMUXFS int
emuxfs_path_sanitize(const char **path_inout)
{
	EMUXFS_TRACE("enter");
	const char *path, *comp, *p;
	size_t	    len;

	path = *path_inout;
	while (path[0] == '/')
		++path;
	if (path[0] == '\0')
		path = ".";

	if (strcmp(path, ".") == 0) {
		*path_inout = path;
		return 0;
	}

	for (comp = p = path;; ++p) {
		if ((*p != '/') && (*p != '\0'))
			continue;

		len = (size_t)(p - comp);
		if (len == 0)
			return 1; /* Empty component ("//"). */
		if ((len == 1) && (comp[0] == '.'))
			return 1;
		if ((len == 2) && (comp[0] == '.') && (comp[1] == '.'))
			return 1;
		if ((len == 6) && (memcmp(comp, ".muxfs", 6) == 0))
			return 1;

		if (*p == '\0')
			break;
		comp = p + 1;
	}

	*path_inout = path;
	return 0;
}

/*
 * Propagate a child change upward to the array root.  Each parent directory
 * is recomputed from the child metadata just written, then becomes the input
 * for its own parent.  The root directory has no further ancestor and is
 * handled explicitly with path ".".  This must run after the changed node's
 * metadata is durable; otherwise an ancestor checksum could describe content
 * that never reached disk.
 */
EMUXFS int
emuxfs_ancestors_meta_recompute(dind dev_index, struct emuxfs_cud *cud)
{
	EMUXFS_TRACE("enter");
	char		  path[PATH_MAX];
	const char	 *fname;
	size_t		  path_len;
	struct emuxfs_cud pcud, ccud;

	/* There are no ancestors of the root path. */
	if (emuxfs_path_is_root(cud->path))
		return 0;

	ccud = *cud;

	if (strlen(cud->path) >= PATH_MAX)
		exit(-1);

	path_len = strlen(cud->path);
	memcpy(path, cud->path, path_len);
	path[path_len] = '\0';

	while (!emuxfs_path_pop(&fname, path, &path_len)) {
		ccud.path = path;
		ccud.fname = fname;

		if (emuxfs_dir_meta_recompute(&pcud, dev_index, &ccud))
			return 1;

		ccud = pcud;
	}
	if (path_len == 0)
		exit(-1); /* Programming error. */

	/* Account for the special case of the root directory. */
	ccud.path = ".";
	ccud.fname = path;
	if (emuxfs_dir_meta_recompute(&pcud, dev_index, &ccud))
		return 1;

	return 0;
}

EMUXFS int
emuxfs_existsat(bool *exists_out, int fd, const char *path)
{
	EMUXFS_TRACE("enter");
	struct stat st;

	if (fstatat(fd, path, &st, AT_SYMLINK_NOFOLLOW)) {
		if (errno != ENOENT)
			return 1;

		*exists_out = false;
		return 0;
	}

	*exists_out = true;
	return 0;
}

EMUXFS int
emuxfs_dir_is_empty(bool *empty_out, char const *path)
{
	EMUXFS_TRACE("enter");
	struct emuxfs_dir dir;
	size_t		  i, dnamelen;
	const char	 *dname;
	struct dirent	 *dirent;
	bool		  empty;

	if (emuxfs_pushdir(&dir, AT_FDCWD, path))
		return 1;

	empty = true;
	for (i = 0; i < dir.ent_count; ++i) {
		dirent = dir.ent_array[i];
		dname = dirent->d_name;
		dnamelen = dirent->d_namlen;
		if ((dnamelen == 1) && (strncmp(".", dname, 1) == 0))
			continue;
		if ((dnamelen == 2) && (strncmp("..", dname, 2) == 0))
			continue;
		empty = false;
		break;
	}

	if (emuxfs_popdir(&dir))
		exit(-1);

	*empty_out = empty;
	return 0;
}

static int
emuxfs_alphasort(const void *v1, const void *v2)
{
	EMUXFS_TRACE("enter");
	const struct dirent **d1, **d2;
	d1 = (const struct dirent **)v1;
	d2 = (const struct dirent **)v2;
	return alphasort(d1, d2);
}

/*
 * After use emuxfs_popdir() must be called on 'dir_out' and must be done
 * in-order with respect to all other emuxfs_dspop() and emuxfs_popdir() calls.
 * Read ds.h for more information.
 */
EMUXFS int
emuxfs_pushdir(struct emuxfs_dir *dir_out, int fd, const char *path)
{
	EMUXFS_TRACE("enter");
	struct stat	st;
	size_t		blksz;
	uint8_t	       *dirbuf;
	int		dirfd;
	struct dirent  *dirent;
	ssize_t		rdsz, i, rdend;
	struct dirent **ent_array;
	size_t		ent_count, j;

	if (fstatat(fd, path, &st, AT_SYMLINK_NOFOLLOW))
		return 1;
	if (!S_ISDIR(st.st_mode))
		return 1;

	blksz = (size_t)st.st_blksize;
	EMUXFS_TRACE("pushdir fd=%d path=%s blksz=%zu", fd, path, blksz);
	if (emuxfs_dspush((void **)&dirbuf, blksz)) {
		EMUXFS_TRACE("pushdir: dspush dirbuf failed\n");
		return 1;
	}

	if ((dirfd = openat(fd, path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW)) ==
	    -1)
		goto fail;

	rdend = 0;
	ent_count = 0;
	while ((rdsz = getdents(dirfd, &dirbuf[rdend], blksz)) > 0) {
		for (i = 0; i < rdsz; i += dirent->d_reclen) {
			dirent = (struct dirent *)&dirbuf[rdend + i];
			/*
			 * A directory entry with inode 0 is free space left
			 * behind by a deletion; ffs keeps the old name in the
			 * first entry of a directory block.  getdents(2)
			 * returns it, but its name cannot be opened or
			 * stat'ed, so it is not a directory member.  Counting
			 * it made consumers such as dir_patch_sums fail with
			 * ENOENT and marked the device degraded.
			 */
			if (dirent->d_fileno != 0)
				++ent_count;
		}
		rdend += i;
		EMUXFS_TRACE(
		    "pushdir: path=%s dirbuf=%p\n", path, (void *)dirbuf);
		if (emuxfs_dsgrow((void **)&dirbuf, blksz)) {
			EMUXFS_TRACE("pushdir: dsgrow failed\n");
			goto fail2;
		}
	}
	if (rdsz == -1)
		goto fail2;
	if (close(dirfd))
		exit(-1);

	if (ent_count > SIZE_MAX / sizeof(*ent_array) ||
	    emuxfs_dspush((void **)&ent_array, ent_count * sizeof(*ent_array))) {
		EMUXFS_TRACE("pushdir: dspush ent_array failed\n");
		goto fail;
	}

	for (i = 0, j = 0; i < rdend; i += dirent->d_reclen) {
		dirent = (struct dirent *)&dirbuf[i];
		if (dirent->d_fileno != 0)
			ent_array[j++] = dirent;
	}

	qsort(ent_array, ent_count, sizeof(struct dirent *), emuxfs_alphasort);

	*dir_out = (struct emuxfs_dir){
	    .base = dirbuf,
	    .ent_array = ent_array,
	    .ent_count = ent_count,
	};
	return 0;
fail2:
	if (close(dirfd))
		exit(-1);
fail:
	if (emuxfs_dspop(dirbuf))
		exit(-1);
	return 1;
}

EMUXFS int
emuxfs_popdir(struct emuxfs_dir *dir)
{
	EMUXFS_TRACE("enter");
	if (emuxfs_dspop(dir->ent_array)) {
		EMUXFS_TRACE("popdir: dspop ent_array failed\n");
		exit(-1);
	}
	if (emuxfs_dspop(dir->base)) {
		EMUXFS_TRACE("popdir: dspop base failed\n");
		exit(-1);
	}
	return 0;
}

/*
 * 'path' is required to be null-terminated and pointing to a buffer of
 * capacity PATH_MAX, 'len' is provided so that 'path' may be mutated, then
 * returned to its original state.
 */
static int
emuxfs_removeat_impl(int fd, char *path, size_t len)
{
	EMUXFS_TRACE("enter");
	int		  rc;
	struct stat	  st;
	struct emuxfs_dir dir;
	struct dirent	 *dirent;
	size_t		  i, sublen, dnamelen;
	const char	 *dname;

	if (fstatat(fd, path, &st, AT_SYMLINK_NOFOLLOW))
		return 1;
	if (S_ISDIR(st.st_mode)) {
		rc = 1;
		if (emuxfs_pushdir(&dir, fd, path))
			goto dirout;
		for (i = 0; i < dir.ent_count; ++i) {
			dirent = dir.ent_array[i];
			dname = dirent->d_name;
			dnamelen = dirent->d_namlen;
			if ((dnamelen == 1) && (strncmp(".", dname, 1) == 0))
				continue;
			if ((dnamelen == 2) && (strncmp("..", dname, 2) == 0))
				continue;
			if ((dnamelen == 6) &&
			    (strncmp(".muxfs", dname, 6) == 0))
				goto dirout2;
			sublen = len + 1 + dnamelen;
			if (sublen >= PATH_MAX)
				goto dirout2;
			strlcat(path, "/", PATH_MAX);
			strlcat(path, dname, PATH_MAX);
			if (emuxfs_removeat_impl(fd, path, sublen))
				goto dirout2;
			path[len] = '\0';
		}
		if (unlinkat(fd, path, AT_REMOVEDIR))
			goto dirout2;
		rc = 0;
	dirout2:
		if (emuxfs_popdir(&dir))
			exit(-1);
	dirout:
		return rc;
	}
	if (!(S_ISREG(st.st_mode) || S_ISLNK(st.st_mode)))
		return 1;
	if (unlinkat(fd, path, 0))
		return 1;
	return 0;
}

EMUXFS int
emuxfs_removeat(int fd, const char *_path)
{
	EMUXFS_TRACE("enter");
	char   path[PATH_MAX];
	size_t len;

	len = strlen(_path);
	if (len >= PATH_MAX)
		return 1;
	memset(path, 0, PATH_MAX);
	memcpy(path, _path, len);

	return emuxfs_removeat_impl(fd, path, len);
}

/*
 * Restore one directory subtree from a source device.  The source directory
 * checksum is verified before its children are copied.  Existing destination
 * nodes are replaced, extra names are removed, ownership/mode/timestamps are
 * reproduced, and the destination metadata and assignment are written last.
 * Recursive calls use pinned descriptors, so names never escape the intended
 * source or destination tree.
 */
static int
emuxfs_restore_dir(dind ddev_index, dind sdev_index, const char *path, int sfd,
    struct stat *sst, struct emuxfs_meta *expected)
{
	EMUXFS_TRACE("enter");
	int			 rc;
	struct emuxfs_dev	*sdev, *ddev;
	struct stat		 dst;
	char			 pathbuf[PATH_MAX];
	size_t			 pathlen, dnamelen;
	const char		*dname;
	struct emuxfs_dir	 dir;
	struct dirent		*dirent;
	size_t			 i;
	enum emuxfs_chk_alg_type alg;
	size_t			 chksz;
	struct emuxfs_chk	 chk;
	uint8_t			 sum[EMUXFS_CHKSZ_MAX];
	struct stat		 subst;
	ino_t			 subino;
	struct emuxfs_meta	 submeta;
	int			 subfd;
	int			 dfd;
	ino_t			 dino;
	struct emuxfs_assign	 assign;

	bool exists;

	rc = 1;
	subfd = -1;

	if (emuxfs_dev_get(&ddev, ddev_index, 0))
		goto out;
	if (emuxfs_dev_get(&sdev, sdev_index, 0))
		goto out;
	alg = sdev->conf.chk_alg_type;
	chksz = emuxfs_chk_size(alg);
	pathlen = strlen(path);

	if (fstatat(ddev->root_fd, path, &dst, AT_SYMLINK_NOFOLLOW)) {
		if (errno != ENOENT)
			goto out;
		exists = 0;
	} else {
		exists = 1;
		if (!S_ISDIR(dst.st_mode)) {
			if (!(S_ISREG(dst.st_mode) || S_ISLNK(dst.st_mode)))
				goto out;
			if (unlinkat(ddev->root_fd, path, 0))
				goto out;
			exists = 0;
		}
	}

	if (!exists) {
		if (mkdirat(ddev->root_fd, path, sst->st_mode))
			goto out;
	}

	/* Chmod first to prevent privilege escalation. */
	if (fchmodat(ddev->root_fd, path, sst->st_mode, AT_SYMLINK_NOFOLLOW))
		goto out;
	if (fchownat(ddev->root_fd, path, sst->st_uid, sst->st_gid,
		AT_SYMLINK_NOFOLLOW))
		goto out;
	/* Chmod again since chown can unset suid/sgid bits. */
	if (fchmodat(ddev->root_fd, path, sst->st_mode, AT_SYMLINK_NOFOLLOW))
		goto out;

	/*
	 * Timestamps are not checksummed in format version 1, but a repair
	 * should still reproduce the source times as far as possible.
	 */
	{
		struct timespec ts[2];

		ts[0] = sst->st_atim;
		ts[1] = sst->st_mtim;
		if (utimensat(ddev->root_fd, path, ts, AT_SYMLINK_NOFOLLOW))
			goto out;
	}

	if (emuxfs_pushdir(&dir, sdev->root_fd, path))
		goto out;

	emuxfs_chk_init(&chk, alg);
	for (i = 0; i < dir.ent_count; ++i) {
		dirent = dir.ent_array[i];
		dname = dirent->d_name;
		dnamelen = dirent->d_namlen;
		if ((dnamelen == 1) && (strncmp(".", dname, 1) == 0))
			continue;
		if ((dnamelen == 2) && (strncmp("..", dname, 2) == 0))
			continue;
		if ((dnamelen == 6) && (strncmp(".muxfs", dname, 6) == 0))
			continue;
		if (pathlen + 1 + dnamelen >= PATH_MAX)
			goto out2;
		if (fstatat(sfd, dname, &subst, AT_SYMLINK_NOFOLLOW))
			goto out2;
		subino = subst.st_ino;
		if (emuxfs_meta_read(&submeta, sdev_index, subino))
			goto out2;
		emuxfs_chk_update(&chk, (uint8_t *)dname, dnamelen);
		emuxfs_chk_update(&chk, &submeta.checksums[0], chksz);
	}
	emuxfs_chk_final(sum, &chk);
	if (bcmp(sum, &expected->checksums[chksz], chksz) != 0) {
		if (emuxfs_state_restore_push_back(sdev_index, path))
			exit(-1);
		goto out2;
	}

	for (i = 0; i < dir.ent_count; ++i) {
		dirent = dir.ent_array[i];
		dname = dirent->d_name;
		dnamelen = dirent->d_namlen;
		if ((dnamelen == 1) && (strncmp(".", dname, 1) == 0))
			continue;
		if ((dnamelen == 2) && (strncmp("..", dname, 2) == 0))
			continue;
		if ((dnamelen == 6) && (strncmp(".muxfs", dname, 6) == 0))
			continue;
		if (pathlen + 1 + dnamelen >= PATH_MAX)
			goto out2;
		memset(pathbuf, 0, PATH_MAX);
		strlcpy(pathbuf, path, PATH_MAX);
		strlcat(pathbuf, "/", PATH_MAX);
		strlcat(pathbuf, dname, PATH_MAX);
		if (fstatat(sfd, dname, &subst, AT_SYMLINK_NOFOLLOW))
			goto out2;
		subino = subst.st_ino;
		if (emuxfs_meta_read(&submeta, sdev_index, subino))
			goto out2;
		if (S_ISLNK(subst.st_mode)) {
			if (emuxfs_restore_symlink(ddev_index, sdev_index,
				pathbuf, &subst, &submeta))
				goto subout;
		} else {
			if ((subfd = openat(sdev->root_fd, pathbuf,
				 O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) == -1)
				goto out2;
			if (S_ISDIR(subst.st_mode)) {
				if (emuxfs_restore_dir(ddev_index, sdev_index,
					pathbuf, subfd, &subst, &submeta))
					goto subout;
			} else if (S_ISREG(subst.st_mode)) {
				if (emuxfs_restore_reg(ddev_index, sdev_index,
					pathbuf, subfd, &subst, &submeta))
					goto subout;
			} else {
				if (emuxfs_state_restore_push_back(
					sdev_index, pathbuf))
					exit(-1);
				goto subout;
			}
		}
		if (emuxfs_readback(ddev_index, pathbuf, 0, &submeta))
			goto subout;

		if (subfd != -1) {
			if (close(subfd))
				exit(-1);
			subfd = -1;
		}
		continue;
	subout:
		if (subfd != -1) {
			if (close(subfd))
				exit(-1);
			subfd = -1;
		}
		goto out2;
	}

	if (emuxfs_popdir(&dir))
		exit(-1);
	if (emuxfs_pushdir(&dir, ddev->root_fd, path))
		goto out;

	for (i = 0; i < dir.ent_count; ++i) {
		dirent = dir.ent_array[i];
		dname = dirent->d_name;
		dnamelen = dirent->d_namlen;
		if ((dnamelen == 1) && (strncmp(".", dname, 1) == 0))
			continue;
		if ((dnamelen == 2) && (strncmp("..", dname, 2) == 0))
			continue;
		if ((dnamelen == 6) && (strncmp(".muxfs", dname, 6) == 0))
			continue;
		if (emuxfs_existsat(&exists, sfd, dname))
			goto out2;
		if (!exists) {
			memset(pathbuf, 0, PATH_MAX);
			if (pathlen + 1 + dnamelen >= PATH_MAX)
				goto out2;
			strlcpy(pathbuf, path, PATH_MAX);
			strlcat(pathbuf, "/", PATH_MAX);
			strlcat(pathbuf, dname, PATH_MAX);
			if (emuxfs_removeat(ddev->root_fd, pathbuf))
				goto out2;
		}
	}

	if ((dfd = openat(ddev->root_fd, path,
		 O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) == -1)
		goto out2;
	if (fstat(dfd, &dst))
		goto out3;
	dino = dst.st_ino;
	assign = (struct emuxfs_assign){.flags = AF_ASSIGNED, .ino = dino};
	if (emuxfs_meta_write(expected, ddev_index, dino))
		goto out3;
	if (emuxfs_assign_write(&assign, ddev_index, expected->header.eno))
		goto out3;
	if (fsync(dfd))
		exit(-1);
	if (fsync(ddev->meta_fd))
		exit(-1);
	if (fsync(ddev->assign_fd))
		exit(-1);
	if (emuxfs_fsync_parent(ddev->root_fd, path))
		goto out3;

	rc = 0;
out3:
	if (close(dfd))
		exit(-1);
out2:
	if (emuxfs_popdir(&dir))
		exit(-1);
out:
	return rc;
}

/*
 * Copy exactly 'content_sz' bytes between descriptors using block-sized
 * exact-I/O helpers.  The final block may be short, but every requested byte
 * must be read and written or the copy fails.
 */
static int
emuxfs_copy_reg(int dfd, int sfd, size_t content_sz)
{
	EMUXFS_TRACE("enter");
	int		    rc;
	struct emuxfs_range r;
	size_t		    i_offset, txsz;
	uint64_t	    i;
	uint8_t		    content_buf[EMUXFS_BLOCK_SIZE];

	rc = 1;

	r.byte_begin = 0;
	r.byte_end = content_sz;
	emuxfs_range_compute(&r, 0);

	for (i = r.blk_index_begin; i < r.blk_index_end; ++i) {
		i_offset = i * EMUXFS_BLOCK_SIZE;
		txsz = EMUXFS_BLOCK_SIZE;
		if (i_offset + txsz > content_sz)
			txsz = content_sz - i_offset;
		if (emuxfs_pread_exact(sfd, content_buf, txsz, (off_t)i_offset))
			goto out;
		if (emuxfs_pwrite_exact(
			dfd, content_buf, txsz, (off_t)i_offset))
			goto out;
	}

	rc = 0;
out:
	return rc;
}

/*
 * Restore one regular file from a source device.  The source is revalidated
 * with the expected metadata, hard links are refused, and any non-regular
 * destination node is removed first so O_NOFOLLOW cannot be redirected by a
 * stale symlink.  The pinned destination is inaccessible by mode during
 * copy.  Install the source owner before the final mode, then the
 * large-file checksum tree is copied and fsynced.  Metadata and assignment
 * are written only after the content and tree are durable.
 */
static int
emuxfs_restore_reg(dind ddev_index, dind sdev_index, const char *path, int sfd,
    struct stat *sst, struct emuxfs_meta *expected)
{
	EMUXFS_TRACE("enter");
	int			 rc;
	struct emuxfs_dev	*sdev, *ddev;
	enum emuxfs_chk_alg_type alg;
	size_t			 chksz;
	uint64_t		 eno;
	size_t			 content_sz;
	int			 dfd;
	struct stat		 dst, pinned;
	ino_t			 dino;
	struct emuxfs_assign	 assign;
	struct stat		 slfile_st;
	int			 dlfd, slfd;
	bool			 exists, replace = false;

	rc = 1;
	dfd = -1;
	dlfd = -1;
	slfd = -1;

	if (emuxfs_dev_get(&ddev, ddev_index, 0))
		goto out;
	if (emuxfs_dev_get(&sdev, sdev_index, 0))
		goto out;
	alg = sdev->conf.chk_alg_type;
	chksz = emuxfs_chk_size(alg);
	eno = expected->header.eno;
	/* Refuse an unrepresentable source before touching the destination. */
	if (sst->st_size < 0 || !emuxfs_chmod_supported(sst->st_mode))
		goto out;
	content_sz = (size_t)sst->st_size;

	if (emuxfs_readback(sdev_index, path, 0, expected))
		goto out;

	/*
	 * Refuse hard-linked nodes.  A source name shares its inode (and
	 * metadata) with every other name, so restoring it as an independent
	 * file would silently break the relationship.  Refusing is safer than
	 * destroying a link.
	 */
	if (fstat(sfd, &pinned) || !S_ISREG(pinned.st_mode) ||
	    pinned.st_dev != sst->st_dev || pinned.st_ino != sst->st_ino ||
	    pinned.st_size != sst->st_size || pinned.st_mode != sst->st_mode ||
	    pinned.st_uid != sst->st_uid || pinned.st_gid != sst->st_gid)
		goto out;
	if (emuxfs_is_hardlink(sst) || emuxfs_is_hardlink(&pinned)) {
		emuxfs_alert("Refusing to restore hard link: %lu:/%s\n",
		    (dind)sdev_index, path);
		goto out;
	}

	/*
	 * If the destination node exists but is not a regular file, remove it
	 * first so that openat(2) with O_NOFOLLOW below cannot be redirected
	 * by a stale symlink.
	 */
	if (fstatat(ddev->root_fd, path, &dst, AT_SYMLINK_NOFOLLOW) == 0) {
		if (emuxfs_is_hardlink(&dst)) {
			emuxfs_alert("Refusing to overwrite hard link: "
				     "%lu:/%s\n",
			    (dind)ddev_index, path);
			goto out;
		}
		if (S_ISREG(dst.st_mode))
			replace = true;
		else if (emuxfs_removeat(ddev->root_fd, path))
			goto out;
	} else if (errno != ENOENT)
		goto out;

	dfd = openat(ddev->root_fd, path, O_WRONLY | O_NOFOLLOW | O_CLOEXEC |
		(replace ? 0 : O_CREAT | O_EXCL), 0);
	if (dfd == -1 || fstat(dfd, &pinned) || !S_ISREG(pinned.st_mode) ||
	    emuxfs_is_hardlink(&pinned) ||
	    (replace && (pinned.st_dev != dst.st_dev ||
			pinned.st_ino != dst.st_ino)) ||
	    (pinned.st_dev == sst->st_dev && pinned.st_ino == sst->st_ino))
		goto out;

	/* Never truncate or populate a file while it has its old mode. */
	if (fchmod(dfd, 0) || ftruncate(dfd, 0) ||
	    emuxfs_copy_reg(dfd, sfd, content_sz))
		goto out;
	if (fchown(dfd, sst->st_uid, sst->st_gid))
		goto out;
	if (fchmod(dfd, sst->st_mode & 07777))
		goto out;
	{
		struct timespec ts[2];

		ts[0] = sst->st_atim;
		ts[1] = sst->st_mtim;
		if (futimens(dfd, ts))
			goto out;
	}
	if (fstat(dfd, &dst) || dst.st_uid != sst->st_uid ||
	    dst.st_gid != sst->st_gid || dst.st_mode != sst->st_mode ||
	    dst.st_size != sst->st_size || emuxfs_is_hardlink(&dst))
		goto out;
	dino = dst.st_ino;

	if (emuxfs_lfile_exists(&exists, ddev->lfile_fd, dino))
		goto out;
	if (exists && emuxfs_lfile_delete(ddev->lfile_fd, dino))
		goto out;
	if (content_sz > EMUXFS_BLOCK_SIZE) {
		if (emuxfs_lfile_create(
			ddev->lfile_fd, chksz, dino, content_sz))
			goto out;
		if (emuxfs_lfile_open(&dlfd, ddev->lfile_fd, dino, O_WRONLY))
			goto out;
		if (emuxfs_lfile_open(
			&slfd, sdev->lfile_fd, sst->st_ino, O_RDONLY))
			goto out;
		if (fstat(slfd, &slfile_st))
			goto out;
		if (emuxfs_copy_reg(dlfd, slfd, (size_t)slfile_st.st_size))
			goto out;
		/*
		 * The checksum tree is part of the durable content.  Flush it,
		 * and the lfile directory, before committing meta.db and
		 * assign.db; otherwise a crash can leave metadata that names a
		 * tree whose entries were never written.
		 */
		if (fsync(dlfd))
			exit(-1);
		if (fsync(ddev->lfile_fd))
			exit(-1);
	}
	if (emuxfs_meta_write(expected, ddev_index, dino))
		goto out;
	emuxfs_fault_point("restore/after_meta");
	assign = (struct emuxfs_assign){.flags = AF_ASSIGNED, .ino = dino};
	if (emuxfs_assign_write(&assign, ddev_index, eno))
		goto out;

	if (fsync(dfd))
		exit(-1);
	if (fsync(ddev->meta_fd))
		exit(-1);
	if (fsync(ddev->assign_fd))
		exit(-1);
	if (emuxfs_fsync_parent(ddev->root_fd, path))
		goto out;

	rc = 0;
out:
	if (slfd != -1) {
		if (close(slfd))
			exit(-1);
	}
	if (dlfd != -1) {
		if (close(dlfd))
			exit(-1);
	}
	if (dfd != -1) {
		if (close(dfd))
			exit(-1);
	}
	return rc;
}

/*
 * Restore one symbolic link.  The target text is read from the source and
 * verified against the expected content checksum before any destination name
 * is changed.  The target is stored verbatim with symlinkat(2); links are not
 * followed, and the usual ownership/mode/timestamp sequence is applied.
 */
static int
emuxfs_restore_symlink(dind ddev_index, dind sdev_index, const char *path,
    struct stat *sst, struct emuxfs_meta *expected)
{
	EMUXFS_TRACE("enter");
	int			 rc;
	struct emuxfs_dev	*sdev, *ddev;
	enum emuxfs_chk_alg_type alg;
	size_t			 chksz;
	uint64_t		 eno;
	char			 content_buf[PATH_MAX];
	ssize_t			 content_sz;
	struct emuxfs_chk	 chk;
	uint8_t			 sum[EMUXFS_CHKSZ_MAX];
	struct stat		 dst;
	ino_t			 dino;
	struct emuxfs_assign	 assign;
	bool			 exists;

	rc = 1;

	if (emuxfs_dev_get(&ddev, ddev_index, 0))
		goto out;
	if (emuxfs_dev_get(&sdev, sdev_index, 0))
		goto out;
	alg = sdev->conf.chk_alg_type;
	chksz = emuxfs_chk_size(alg);
	eno = expected->header.eno;

	memset(content_buf, 0, PATH_MAX);
	if ((content_sz = readlinkat(
		 sdev->root_fd, path, content_buf, PATH_MAX - 1)) == -1)
		goto out;
	if (content_sz >= PATH_MAX)
		goto out;
	emuxfs_chk_init(&chk, alg);
	emuxfs_chk_update(&chk, (uint8_t *)content_buf, (size_t)content_sz);
	emuxfs_chk_final(sum, &chk);
	if (bcmp(sum, &expected->checksums[chksz], chksz) != 0) {
		if (emuxfs_state_restore_push_back(sdev_index, path))
			exit(-1);
		goto out;
	}

	if (emuxfs_existsat(&exists, ddev->root_fd, path))
		goto out;
	if (exists) {
		if (emuxfs_removeat(ddev->root_fd, path))
			goto out;
	}
	if (symlinkat(content_buf, ddev->root_fd, path))
		goto out;

	if (fchmodat(ddev->root_fd, path, sst->st_mode, AT_SYMLINK_NOFOLLOW))
		goto out;
	if (fchownat(ddev->root_fd, path, sst->st_uid, sst->st_gid,
		AT_SYMLINK_NOFOLLOW))
		goto out;
	{
		struct timespec ts[2];

		ts[0] = sst->st_atim;
		ts[1] = sst->st_mtim;
		if (utimensat(ddev->root_fd, path, ts, AT_SYMLINK_NOFOLLOW))
			goto out;
	}
	if (fstatat(ddev->root_fd, path, &dst, AT_SYMLINK_NOFOLLOW))
		goto out;
	dino = dst.st_ino;

	assign = (struct emuxfs_assign){.flags = AF_ASSIGNED, .ino = dino};
	if (emuxfs_meta_write(expected, ddev_index, dino))
		goto out;
	if (emuxfs_assign_write(&assign, ddev_index, eno))
		goto out;

	if (fsync(ddev->meta_fd))
		exit(-1);
	if (fsync(ddev->assign_fd))
		exit(-1);
	if (emuxfs_fsync_parent(ddev->root_fd, path))
		goto out;

	rc = 0;
out:
	return rc;
}

/*
 * Check whether one level of a repair can proceed.  It compares the parent
 * directory patch on the destination with the source parent's checksum,
 * queues damaged parents, and reports whether the node is deleted in the
 * source.  Return codes are internal to the restore planner: 0 means proceed,
 * 1 means hard failure, 2 means the destination parent was queued, 3 means the
 * source copy is damaged, and 4 means no repair is needed.
 */
static int
emuxfs_restore_possible_inner(bool *is_delete_out, dind ddev_index,
    dind sdev_index, const char *path, struct emuxfs_dev *ddev,
    struct emuxfs_dev *sdev, enum emuxfs_chk_alg_type alg, size_t chksz,
    const char *ppath, struct emuxfs_dir_patch *patch, bool expect_substitute)
{
	EMUXFS_TRACE("enter");
	int		   rc, err;
	bool		   is_delete, exists;
	struct emuxfs_meta smeta, spmeta;
	struct emuxfs_dir  ddir;
	int		   dpfd;
	struct stat	   sst, spst, dst;
	ino_t		   sino, spino;
	uint8_t		   as_is_sum[EMUXFS_CHKSZ_MAX];
	uint8_t		   with_patch_sum[EMUXFS_CHKSZ_MAX];

	rc = 1;

	if (emuxfs_existsat(&exists, ddev->root_fd, ppath))
		goto out;
	if (!exists) {
		if (emuxfs_state_restore_push_back(ddev_index, ppath))
			exit(-1);
		rc = 2;
		goto out;
	}
	if (emuxfs_existsat(&exists, sdev->root_fd, ppath))
		goto out;
	if (!exists) {
		if (emuxfs_state_restore_push_back(sdev_index, ppath))
			exit(-1);
		rc = 3;
		goto out;
	}
	if (emuxfs_readback(sdev_index, ppath, 0, nullptr)) {
		if (emuxfs_state_restore_push_back(sdev_index, ppath))
			exit(-1);
		rc = 3;
		goto out;
	}
	exists = 1;
	if (fstatat(sdev->root_fd, path, &sst, AT_SYMLINK_NOFOLLOW)) {
		err = errno;
		if (err == ENOENT)
			exists = 0;
		else
			goto out;
	}
	if (exists) {
		if (!expect_substitute) {
			if (emuxfs_readback(sdev_index, path, 0, nullptr)) {
				if (emuxfs_state_restore_push_back(
					sdev_index, path))
					exit(-1);
				rc = 3;
				goto out;
			}
		}
		sino = sst.st_ino;
		if (emuxfs_meta_read(&smeta, sdev_index, sino))
			goto out;
		patch->sum = &smeta.checksums[0];
		patch->type = EMUXFS_SUBSTITUTE;
	} else {
		if (expect_substitute)
			goto out;
		patch->type = EMUXFS_MINUS;
	}
	is_delete = !exists;

	exists = 1;
	if (fstatat(ddev->root_fd, path, &dst, AT_SYMLINK_NOFOLLOW)) {
		err = errno;
		if (err == ENOENT)
			exists = 0;
		else
			goto out;
	}
	if (exists) {
		/* Do nothing. */
	} else if (patch->type == EMUXFS_MINUS) {
		/*
		 * It is likely that the restore has already been done,
		 * and that the metadata checksum will be tested below to
		 * confirm this, so there is nothing to do here.
		 */
	} else {
		if (patch->type != EMUXFS_SUBSTITUTE)
			exit(-1); /* Programming error. */
		if (expect_substitute)
			goto out;
		patch->type = EMUXFS_PLUS;
	}

	exists = 1;
	if (fstatat(sdev->root_fd, ppath, &spst, AT_SYMLINK_NOFOLLOW))
		goto out;
	spino = spst.st_ino;
	if (emuxfs_meta_read(&spmeta, sdev_index, spino))
		goto out;

	if (emuxfs_pushdir(&ddir, ddev->root_fd, ppath))
		goto out;
	if ((dpfd = openat(ddev->root_fd, ppath, O_RDONLY | O_NOFOLLOW)) == -1)
		goto out2;

	if (emuxfs_dir_patch_sums(
		as_is_sum, with_patch_sum, alg, ddev_index, dpfd, &ddir, patch))
		goto out3;
	if (bcmp(with_patch_sum, &spmeta.checksums[chksz], chksz) != 0) {
		if (emuxfs_state_restore_push_back(ddev_index, ppath))
			exit(-1);
		rc = 2;
		goto out3;
	}

	if (is_delete_out != nullptr)
		*is_delete_out = is_delete;
	rc = 0;
out3:
	if (close(dpfd))
		exit(-1);
out2:
	if (emuxfs_popdir(&ddir))
		exit(-1);
out:
	return rc;
}

/*
 * This function performs preliminary checks on both sdev and ddev, ensuring
 * that either that the restore can be performed, or if not that the
 * restoration needed has been queued.  It also informs whether or not the
 * restore would be a delete operation.
 * Returns: 0 on success, 1 on hard failure, 2 on ddev restore delegated, 3 on
 * sdev corrupted and ddev restore queued, 4 on restore unnecessary (already
 * done).
 */
static int
emuxfs_restore_possible(
    bool *is_delete_out, dind ddev_index, dind sdev_index, const char *_path)
{
	EMUXFS_TRACE("enter");
	int			 subrc;
	bool			 is_first, is_last, is_unnecessary, is_delete;
	char			 path[PATH_MAX], ppathbuf[PATH_MAX];
	const char		*ppath, *fname;
	size_t			 ppathlen;
	struct emuxfs_dev	*ddev, *sdev;
	enum emuxfs_chk_alg_type alg;
	size_t			 chksz;
	struct emuxfs_dir_patch	 patch;

	memset(path, 0, PATH_MAX);
	strlcpy(path, _path, PATH_MAX);

	if (emuxfs_dev_get(&ddev, ddev_index, 0))
		return 1;
	if (emuxfs_dev_get(&sdev, sdev_index, 0))
		return 1;
	alg = ddev->conf.chk_alg_type;
	chksz = emuxfs_chk_size(alg);

	if (emuxfs_path_is_root(path)) {
		if (emuxfs_readback(sdev_index, path, 0, nullptr)) {
			if (emuxfs_state_restore_push_back(sdev_index, path))
				exit(-1);
			return 3;
		}
		*is_delete_out = 0;
		return 0;
	}

	memset(ppathbuf, 0, PATH_MAX);
	strlcpy(ppathbuf, path, PATH_MAX);
	ppath = ppathbuf;
	ppathlen = strlen(ppath);
	is_first = true;
	is_last = false;
	is_unnecessary = true;
	for (;;) {
		if (emuxfs_path_pop(&fname, ppathbuf, &ppathlen)) {
			patch.fname = ppathbuf;
			ppath = ".";
			ppathlen = strlen(ppath);
			is_last = true;
		} else
			patch.fname = fname;

		subrc = emuxfs_restore_possible_inner(
		    (is_first ? &is_delete : nullptr), ddev_index, sdev_index,
		    path, ddev, sdev, alg, chksz, ppath, &patch, !is_first);

		switch (subrc) {
		case 0:
			is_unnecessary = false;
			break;
		case 1:
		case 2:
		case 3:
			return subrc;
		case 4:
			break;
		default:
			exit(-1); /* Programming error. */
		}
		if (is_last)
			break;
		memset(path, 0, PATH_MAX);
		strlcpy(path, ppath, PATH_MAX);
		is_first = false;
	}
	*is_delete_out = is_delete;
	return is_unnecessary ? 4 : 0;
}

/*
 * Remove a node from the destination because the source no longer has it.
 * The destination parent's metadata is then synchronized from the source
 * parent, and the parent is read back to prove the removal is fully
 * consistent.  Root deletion is refused: sync cannot delete the array root.
 */
static int
emuxfs_restore_delete(dind ddev_index, dind sdev_index, const char *path)
{
	EMUXFS_TRACE("enter");
	int			 rc;
	struct emuxfs_dev	*ddev;
	enum emuxfs_chk_alg_type alg;
	size_t			 chksz;
	int			 dpfd;
	char			 ppath[PATH_MAX];
	struct emuxfs_dev	*sdev;
	struct stat		 spst;
	ino_t			 spino;
	struct emuxfs_meta	 spmeta, dpmeta;
	struct stat		 dpst;
	ino_t			 dpino;
	bool			 exists;

	rc = 1;

	if (emuxfs_path_is_root(path))
		goto out;

	if (emuxfs_dev_get(&ddev, ddev_index, 0))
		goto out;
	alg = ddev->conf.chk_alg_type;
	chksz = emuxfs_chk_size(alg);

	if (emuxfs_removeat(ddev->root_fd, path))
		goto out;
	if (emuxfs_fsync_parent(ddev->root_fd, path))
		goto out;

	memset(ppath, 0, PATH_MAX);
	strlcpy(ppath, path, PATH_MAX);
	if (emuxfs_path_pop(nullptr, ppath, nullptr)) {
		memset(ppath, 0, PATH_MAX);
		strlcpy(ppath, ".", PATH_MAX);
	}

	if (emuxfs_dev_get(&sdev, sdev_index, 0))
		goto out;
	if (fstatat(sdev->root_fd, ppath, &spst, AT_SYMLINK_NOFOLLOW))
		goto out;
	spino = spst.st_ino;
	if (emuxfs_meta_read(&spmeta, sdev_index, spino))
		goto out;

	if ((dpfd = openat(ddev->root_fd, ppath,
		 O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) == -1)
		goto out;
	if (fstat(dpfd, &dpst))
		goto out2;
	dpino = dpst.st_ino;
	if (emuxfs_meta_read(&dpmeta, ddev_index, dpino))
		goto out2;

	if (dpmeta.header.eno != spmeta.header.eno)
		goto out2;
	memcpy(&dpmeta.checksums[0], &spmeta.checksums[0], 2 * chksz);
	if (emuxfs_meta_write(&dpmeta, ddev_index, dpino))
		goto out2;

	if (fsync(dpfd))
		exit(-1);
	if (fsync(ddev->meta_fd))
		exit(-1);

	if (emuxfs_existsat(&exists, ddev->root_fd, path))
		goto out2;
	if (exists)
		goto out2;

	if (emuxfs_readback(ddev_index, ppath, 0, &spmeta))
		goto out2;

	rc = 0;
out2:
	if (close(dpfd))
		exit(-1);
out:
	return rc;
}

/*
 * Copy a directory's metadata record from the source device to the
 * destination, then verify the destination.  The eno is preserved because it
 * is the logical identity of the directory; only the physical inode and its
 * record location differ.
 */
static int
emuxfs_dir_meta_restore(dind ddev_index, dind sdev_index, const char *path)
{
	EMUXFS_TRACE("enter");
	struct emuxfs_dev *ddev, *sdev;
	struct stat	   dst, sst;
	ino_t		   dino, sino;
	struct emuxfs_meta meta;

	if (emuxfs_dev_get(&ddev, ddev_index, 0))
		return 1;
	if (emuxfs_dev_get(&sdev, sdev_index, 0))
		return 1;
	if (fstatat(ddev->root_fd, path, &dst, AT_SYMLINK_NOFOLLOW))
		return 1;
	if (fstatat(sdev->root_fd, path, &sst, AT_SYMLINK_NOFOLLOW))
		return 1;
	dino = dst.st_ino;
	sino = sst.st_ino;
	if (emuxfs_meta_read(&meta, sdev_index, sino))
		return 1;
	if (emuxfs_meta_write(&meta, ddev_index, dino))
		return 1;
	if (fsync(ddev->meta_fd))
		exit(-1);
	if (emuxfs_readback(ddev_index, path, 0, nullptr))
		return 1;
	return 0;
}

/*
 * Walk from a restored path to the root and copy each ancestor directory's
 * metadata from the source.  The root is handled explicitly.  This is the
 * repair-side counterpart of emuxfs_ancestors_meta_recompute().
 */
static int
emuxfs_ancestors_meta_restore(
    dind ddev_index, dind sdev_index, const char *_path)
{
	EMUXFS_TRACE("enter");
	char	    path[PATH_MAX];
	const char *fname;
	size_t	    path_len;

	/* There are no ancestors of the root path. */
	if (emuxfs_path_is_root(_path))
		return 0;

	if (strlen(_path) >= PATH_MAX)
		exit(-1);

	path_len = strlen(_path);
	memcpy(path, _path, path_len);
	path[path_len] = '\0';

	while (!emuxfs_path_pop(&fname, path, &path_len)) {
		if (emuxfs_dir_meta_restore(ddev_index, sdev_index, path))
			return 1;
	}
	if (path_len == 0)
		exit(-1); /* Programming error. */

	/* Account for the special case of the root directory. */
	if (emuxfs_dir_meta_restore(ddev_index, sdev_index, "."))
		return 1;

	return 0;
}

/*
 * Detect *coherent divergence*: two or more mounted devices holding an
 * internally valid but different copy of 'path'.  A valid copy here means
 * that the node passes its own metadata and content checksums; it does not
 * prove that the copy is the newest or the correct one.  When copies
 * disagree, no automatic repair is safe, so the caller must refuse.
 *
 * Returns 0 on success (with *ambiguous_out set), 1 on internal error.
 */
static int
emuxfs_restore_source_ambiguous(
    bool *ambiguous_out, [[maybe_unused]] dind ddev_index, const char *path)
{
	EMUXFS_TRACE("enter");
	struct emuxfs_dev *sdev;
	struct emuxfs_meta meta;
	struct stat	   st;
	uint8_t		   first[EMUXFS_CHKSZ_MAX];
	size_t		   chksz;
	dind		   si, dev_count;
	bool		   have_first, ambiguous;

	*ambiguous_out = false;
	have_first = false;
	ambiguous = false;

	if ((dev_count = emuxfs_dev_count()) == 0)
		return 1;

	/*
	 * Include the destination in the comparison.  A valid destination
	 * that disagrees with a valid source is coherent divergence too, and
	 * a two-device array must detect it.  A destination that is the
	 * reason for the repair simply fails readback and is skipped.
	 */
	for (si = 0; si < dev_count; ++si) {
		if (emuxfs_dev_get(&sdev, si, 0))
			continue;
		if (emuxfs_readback(si, path, 0, nullptr))
			continue; /* Not a valid copy; not eligible. */
		if (fstatat(sdev->root_fd, path, &st, AT_SYMLINK_NOFOLLOW))
			continue;
		if (emuxfs_meta_read(&meta, si, st.st_ino))
			continue;
		chksz = emuxfs_chk_size(sdev->conf.chk_alg_type);
		if (!have_first) {
			memcpy(first, &meta.checksums[0], chksz);
			have_first = true;
			continue;
		}
		if (bcmp(first, &meta.checksums[0], chksz) != 0)
			ambiguous = true;
	}

	*ambiguous_out = ambiguous;
	return 0;
}

/*
 * Choose a source and repair one path on one destination device.  Unless the
 * process is in the administrator-directed restore-only mode, first refuse to
 * choose between internally valid but different copies.  The first usable
 * source becomes authoritative; if it is damaged or unusable, the next source
 * is tried.  Returns 0 on repair, 1 on failure, 2 when another level queued the
 * work, 4 when no repair was needed, and 5 on ambiguity.
 */
static int
emuxfs_restore_impl(dind ddev_index, const char *path)
{
	EMUXFS_TRACE("enter");
	struct emuxfs_dev *ddev, *sdev;
	bool		   is_delete;
	bool		   ambiguous;
	dind		   si, dev_count;
	int		   sfd;
	struct stat	   sst;
	ino_t		   sino;
	struct emuxfs_meta smeta;

	if ((dev_count = emuxfs_dev_count()) == 0)
		return 1;
	if (emuxfs_dev_get(&ddev, ddev_index, 0))
		return 1;

	/*
	 * Refuse to choose between copies that are all internally valid but
	 * different.  This is the decisive check that prevents a repair from
	 * confidently destroying the only correct copy.  `sync` (the
	 * explicit, administrator-directed recovery path) is exempt: there the
	 * operator designates the source.
	 */
	if (!emuxfs_state_is_restore_only()) {
		if (emuxfs_restore_source_ambiguous(
			&ambiguous, ddev_index, path))
			return 1;
		if (ambiguous)
			return 5; /* Ambiguous: no repair performed. */
	}

	for (si = 0; si < dev_count; ++si) {
		if (si == ddev_index)
			continue;
		if (emuxfs_dev_get(&sdev, si, 0))
			continue;

		sfd = -1;

		switch (
		    emuxfs_restore_possible(&is_delete, ddev_index, si, path)) {
		case 0:
			break; /* Restore is possible. */
		case 1:
			return 1; /* Hard failure. */
		case 2:
			return 2; /* Delegated. */
		case 3:
			goto fail; /* sdev is corrupted. */
		case 4:
			return 4; /* Unnecessary. */
		default:
			exit(-1); /* Programming error. */
		}

		emuxfs_fault_point("restore/before");
		if (is_delete) {
			if (emuxfs_restore_delete(ddev_index, si, path))
				goto fail;
			if (emuxfs_ancestors_meta_restore(ddev_index, si, path))
				goto fail;
			emuxfs_fault_point("restore/after");
			return 0;
		}

		if (fstatat(sdev->root_fd, path, &sst, AT_SYMLINK_NOFOLLOW))
			goto fail2;
		sino = sst.st_ino;
		if (emuxfs_meta_read(&smeta, si, sino))
			goto fail2;

		if (S_ISLNK(sst.st_mode)) {
			if (emuxfs_restore_symlink(
				ddev_index, si, path, &sst, &smeta))
				goto fail2;
		} else {
			if ((sfd = openat(sdev->root_fd, path,
				 O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) == -1)
				goto fail;
			if (S_ISDIR(sst.st_mode)) {
				if (emuxfs_restore_dir(ddev_index, si, path,
					sfd, &sst, &smeta))
					goto fail2;
			} else if (S_ISREG(sst.st_mode)) {
				if (emuxfs_restore_reg(ddev_index, si, path,
					sfd, &sst, &smeta))
					goto fail2;
			} else {
				if (emuxfs_state_restore_push_back(si, path))
					exit(-1);
				goto fail2;
			}
		}
		if (sfd != -1) {
			if (close(sfd))
				exit(-1);
			sfd = -1;
		}
		if (emuxfs_ancestors_meta_restore(ddev_index, si, path))
			goto fail2;
		if (emuxfs_readback(ddev_index, path, 0, &smeta))
			goto fail2;

		emuxfs_fault_point("restore/after");
		return 0;
	fail2:
		if (sfd != -1) {
			if (close(sfd))
				exit(-1);
			sfd = -1;
		}
	fail:
		continue;
	}
	return 1;
}

EMUXFS int
emuxfs_restore_now(void)
{
	EMUXFS_TRACE("enter");
	dind ddev_index;
	char path[PATH_MAX];
	int  failed;

	failed = 0;
	memset(path, 0, PATH_MAX);
	while (!emuxfs_state_restore_pop_front(&ddev_index, path)) {
		emuxfs_info("Restoring: %lu:/%s\n", ddev_index, path);
		if (emuxfs_restoring_push(ddev_index)) {
			/*
			 * The queue entry was already popped.  Report the
			 * failure and degrade the device instead of silently
			 * dropping the repair; the device was not available, so
			 * 'sync' is required.
			 */
			emuxfs_alert("Cannot restore: %lu:/%s (device "
				     "unavailable)\n",
			    ddev_index, path);
			emuxfs_degraded_set(ddev_index);
			failed = 1;
			memset(path, 0, PATH_MAX);
			continue;
		}
		switch (emuxfs_restore_impl(ddev_index, path)) {
		case 0:
			emuxfs_info("Restored: %lu:/%s\n", ddev_index, path);
			break;
		case 1:
			emuxfs_alert(
			    "Restoration Failure: %lu:/%s\n", ddev_index, path);
			goto fail;
		case 2:
			goto next;
		case 4:
			goto next;
		case 5:
			/*
			 * Several internally valid copies disagree.  Do not
			 * overwrite anything; record the ambiguity so that an
			 * operator is required to resolve it (for example with
			 * 'emuxfs sync destination source').
			 */
			emuxfs_alert("Ambiguous copies, refusing to restore: "
				     "%lu:/%s\n",
			    ddev_index, path);
			emuxfs_state_ambiguity_note();
			goto fail;
		default:
			exit(-1); /* Programming error. */
		}
		goto next;
	fail:
		emuxfs_degraded_set(ddev_index);
		failed = 1;
	next:
		emuxfs_restoring_pop(ddev_index);
		memset(path, 0, PATH_MAX);
	}
	return failed ? 1 : 0;
}

/*
 * Compute a directory's content checksum from its sorted entry list.  Each
 * child contributes its name and the metadata checksum stored in meta.db;
 * "." and ".." and the private .muxfs directory are excluded.  The result is
 * independent of inode numbers so mirrors with different physical inodes
 * agree on directory content.
 */
EMUXFS int
emuxfs_dir_content_chk(uint8_t *sum_out, dind dev_index, struct emuxfs_dir *dir)
{
	EMUXFS_TRACE("enter");
	int			 rc;
	struct dirent		*dirent;
	size_t			 i;
	struct emuxfs_dev	*dev;
	struct emuxfs_chk	 chk;
	size_t			 chksz;
	enum emuxfs_chk_alg_type alg;
	const char		*dname;
	size_t			 dnamelen;
	struct emuxfs_meta	 meta;
	ino_t			 ino;

	rc = 1;

	if (emuxfs_dev_get(&dev, dev_index, 0))
		goto out;
	alg = dev->conf.chk_alg_type;
	chksz = emuxfs_chk_size(alg);

	emuxfs_chk_init(&chk, alg);
	for (i = 0; i < dir->ent_count; ++i) {
		dirent = dir->ent_array[i];
		dname = dirent->d_name;
		dnamelen = dirent->d_namlen;
		if ((dnamelen == 1) && (strncmp(".", dname, 1) == 0))
			continue;
		if ((dnamelen == 2) && (strncmp("..", dname, 2) == 0))
			continue;
		if ((dnamelen == 6) && (strncmp(".muxfs", dname, 6) == 0))
			continue;
		ino = dirent->d_fileno;
		if (emuxfs_meta_read(&meta, dev_index, ino)) {
			EMUXFS_TRACE("dir_content_chk: meta_read dev=%lu "
				     "dname=%s ino=%llu\n",
			    (unsigned long)dev_index, dname,
			    (unsigned long long)ino);
			goto out;
		}
		emuxfs_chk_update(&chk, (uint8_t *)dname, dnamelen);
		emuxfs_chk_update(&chk, &meta.checksums[0], chksz);
	}
	emuxfs_chk_final(sum_out, &chk);

	rc = 0;
out:
	return rc;
}

/*
 * A truncate supplies a target offset and zero bytes. For a write only
 * the gap before the supplied bytes is sparse work. Files may grow beyond
 * this per-operation budget through successive ordinary updates.
 */
EMUXFS int
emuxfs_update_limits(off_t old_size, off_t offset, size_t length)
{
	off_t end;

	if (old_size < 0 || offset < 0)
		return EINVAL;
	if (ckd_add(&end, offset, length) ||
	    (uint64_t)end > SIZE_MAX - (EMUXFS_BLOCK_SIZE - 1) ||
	    (uint64_t)old_size > SIZE_MAX - (EMUXFS_BLOCK_SIZE - 1) ||
	    (offset > old_size && (uint64_t)(offset - old_size) > EMUXFS_MAX_HOLE))
		return EFBIG;
	return 0;
}

/*
 * Round 's' up to the next multiple of 'a'.  Used for block and alignment
 * calculations; 'a' must be nonzero.
 */
EMUXFS size_t
emuxfs_align_up(size_t s, size_t a)
{
	EMUXFS_TRACE("enter");
	return a * ((s / a) + ((s % a) ? 1 : 0));
}

EMUXFS size_t
emuxfs_align_down(size_t s, size_t a)
{
	EMUXFS_TRACE("enter");
	return a * (s / a);
}

/*
 * Detect a regular file with more than one hard link.  emuxfs represents one
 * inode with one metadata slot and one eno, so two names cannot be maintained
 * independently; callers refuse such nodes rather than corrupting the other
 * name.
 */
EMUXFS bool
emuxfs_is_hardlink(const struct stat *st)
{
	EMUXFS_TRACE("enter");
	return S_ISREG(st->st_mode) && (st->st_nlink > 1);
}

/* OpenBSD masks these permissions on chmod even with fattr and chown. */
EMUXFS bool
emuxfs_chmod_supported(mode_t mode)
{
	return (mode & (S_ISUID | S_ISGID | S_ISTXT)) == 0;
}

EMUXFS mode_t
emuxfs_data_permissions(mode_t mode, uid_t caller)
{
	return mode & (caller == 0 ? 07777 : 01777);
}

/* A sticky parent protects each existing name on either side of a rename. */
EMUXFS bool
emuxfs_sticky_allows(const struct stat *parent, const struct stat *node, uid_t uid)
{
	return !(parent->st_mode & S_ISTXT) || uid == 0 ||
	    uid == parent->st_uid || uid == node->st_uid;
}

/*
 * Read exactly 'sz' bytes, retrying on EINTR and short transfers.  A zero
 * return before the requested size is an unexpected end of file and fails.
 * This is deliberately stricter than a loop around pread(2), which can leave
 * callers with partially initialized buffers.
 */
EMUXFS int
emuxfs_pread_exact(int fd, void *buf, size_t sz, off_t off)
{
	EMUXFS_TRACE("enter");
	size_t	done;
	ssize_t r;

	done = 0;
	while (done < sz) {
		r = pread(
		    fd, (uint8_t *)buf + done, sz - done, off + (off_t)done);
		if (r == -1) {
			if (errno == EINTR)
				continue;
			return 1;
		}
		if (r == 0)
			return 1; /* Unexpected end of file. */
		done += (size_t)r;
	}
	return 0;
}

/*
 * Write exactly 'sz' bytes, retrying on EINTR and short transfers.  A zero
 * return is treated as failure rather than an endless retry.
 */
EMUXFS int
emuxfs_pwrite_exact(int fd, const void *buf, size_t sz, off_t off)
{
	EMUXFS_TRACE("enter");
	size_t	done;
	ssize_t r;

	done = 0;
	while (done < sz) {
		r = pwrite(fd, (const uint8_t *)buf + done, sz - done,
		    off + (off_t)done);
		if (r == -1) {
			if (errno == EINTR)
				continue;
			return 1;
		}
		if (r == 0)
			return 1; /* No progress. */
		done += (size_t)r;
	}
	return 0;
}

/*
 * fsync(2) the directory that contains 'path' relative to 'root_fd'.  The
 * parent name is extracted in a local buffer because path_pop() mutates its
 * input.  Root-level paths use ".".  This makes a preceding create, rename,
 * unlink or metadata write durable in the namespace.
 */
EMUXFS int
emuxfs_fsync_parent(int root_fd, const char *path)
{
	EMUXFS_TRACE("enter");
	char	    pbuf[PATH_MAX];
	const char *ppath;
	size_t	    len;
	int	    fd, rc;

	len = strlen(path);
	if (len >= PATH_MAX)
		return 1;
	memcpy(pbuf, path, len + 1);

	if (emuxfs_path_pop(nullptr, pbuf, nullptr))
		ppath = ".";
	else
		ppath = pbuf;

	if ((fd = openat(root_fd, ppath,
		 O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) == -1)
		return 1;

	rc = fsync(fd);
	if (close(fd))
		exit(-1);

	return rc ? 1 : 0;
}

/*
 * Parse the common command-line shape.  The sub-command name is discarded;
 * -f is accepted for mount and ignored elsewhere for compatibility.  When
 * 'no_mp' is zero the first positional argument is the mount point and the
 * rest are devices; otherwise every positional argument is a device.  Paths
 * are copied into fixed PATH_MAX buffers and an empty or overlong path is
 * rejected.
 */
EMUXFS int
emuxfs_parse_args(int argc, char **argv, int no_mp)
{
	EMUXFS_TRACE("enter");
	int		    i, c;
	size_t		    len;
	struct emuxfs_args *args = &emuxfs_cmdline;
	char		   *dest;

	memset(args, 0, sizeof(*args));

	/* Shift one argument to account for the sub-command. */
	++argv;
	--argc;

	c = 0;
	while ((c = getopt(argc, argv, "f")) != -1) {
		switch (c) {
		case 'f':
			args->f = true;
			break;
		default:
			return 1;
		}
	}
	argc -= optind;
	argv += optind;

	args->dev_count = 0;
	for (i = 0; i < argc; ++i) {
		len = strlen(argv[i]);
		if (len == 0 || len >= PATH_MAX)
			return 1;
		if (no_mp || (i > 0)) {
			if (args->dev_count == EMUXFS_DEV_COUNT_MAX)
				return 1;
			dest = args->dev_paths[args->dev_count++];
		} else
			dest = args->mp_path;
		memcpy(dest, argv[i], len + 1);
	}
	return 0;
}
