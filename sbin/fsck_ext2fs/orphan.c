/*
* Copyright (c) 2026 The FreeBSD Foundation
*
* SPDX-License-Identifier: BSD-2-Clause
*
* This software was developed by Benjamin Stürz <benni@stuerz.xyz>
* under sponsorship from the FreeBSD Foundation.
*/

/*
 * Clean up the ext2/3/4 orphan inode list.  The superblock's
 * e3fs_last_orphan field is the head of a singly linked list; each
 * inode's e2di_dtime field holds the next inode number (or 0).
 *
 * Inodes with no links are deleted.  Inodes with links were being
 * truncated, so blocks beyond the current file size are released.
 * The list is cleared after it has been processed.
 */

#include <sys/stat.h>

#include <err.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "fsck_ext2fs.h"

static uint32_t nrecount;

/* Recount the 512-sectors still claimed by a truncated inode. */
static int
countblock(struct inodesc *idesc)
{

	if (idesc->id_blkno < (uint64_t)maxfsblock)
		nrecount += (1024u <<
		    le32toh(disk.d_fs.e2fs_log_bsize)) / 512;
	return (KEEPON);
}

static int
truncate_ext_leaf(struct ext4_extent_header *eh, uint64_t keep)
{
	struct ext4_extent *ex;
	uint32_t ecount, i;
	int changed;

	ecount = le16toh(eh->eh_ecount);
	ex = (struct ext4_extent *)(eh + 1);
	changed = 0;
	for (i = 0; i < ecount; ) {
		uint64_t lblk = le32toh(ex[i].e_blk);
		uint16_t rawlen = le16toh(ex[i].e_len);
		uint32_t len = rawlen & (EXT_INIT_MAX_LEN - 1);

		if (lblk >= keep) {
			memmove(&ex[i], &ex[i + 1],
			    (ecount - i - 1) * sizeof(*ex));
			ecount--;
			changed = 1;
			continue;
		}
		if (lblk + len > keep) {
			ex[i].e_len = htole16((rawlen & EXT_INIT_MAX_LEN) |
			    (uint16_t)(keep - lblk));
			changed = 1;
		}
		i++;
	}
	if (changed)
		eh->eh_ecount = htole16(ecount);
	return (changed);
}

static int
truncate_ext_node(struct ext4_extent_header *eh, uint64_t keep)
{
	struct ext4_extent_index *ix;
	uint32_t bsize, ecount, i;
	char *buf;
	int changed, child_changed;

	if (le16toh(eh->eh_depth) == 0)
		return (truncate_ext_leaf(eh, keep));

	bsize = 1024u << le32toh(disk.d_fs.e2fs_log_bsize);
	ecount = le16toh(eh->eh_ecount);
	ix = (struct ext4_extent_index *)(eh + 1);
	changed = 0;
	for (i = 0; i < ecount; ) {
		uint64_t lblk = le32toh(ix[i].ei_blk);
		uint64_t leaf = ((uint64_t)le16toh(ix[i].ei_leaf_hi)
		    << 32) | le32toh(ix[i].ei_leaf_lo);

		if (lblk >= keep) {
			memmove(&ix[i], &ix[i + 1],
			    (ecount - i - 1) * sizeof(*ix));
			ecount--;
			changed = 1;
			continue;
		}
		if ((buf = malloc(bsize)) == NULL)
			err(8, "cannot allocate extent buffer");
		if (ext2fs_bread(&disk, leaf, buf, bsize) != (ssize_t)bsize) {
			free(buf);
			i++;
			continue;
		}
		child_changed = truncate_ext_node(
		    (struct ext4_extent_header *)buf, keep);
		if (child_changed &&
		    ext2fs_bwrite(&disk, leaf, buf, bsize) != (ssize_t)bsize)
			pwarn("EXTENT BLOCK %ju WRITE FAILED\n",
			    (uintmax_t)leaf);
		if (le16toh(((struct ext4_extent_header *)buf)->eh_ecount)
		    == 0) {
			free(buf);
			memmove(&ix[i], &ix[i + 1],
			    (ecount - i - 1) * sizeof(*ix));
			ecount--;
			changed = 1;
			continue;
		}
		free(buf);
		i++;
	}
	if (changed)
		eh->eh_ecount = htole16(ecount);
	return (changed);
}

static int
truncate_indirect(uint64_t blk, int level, uint64_t base, uint64_t keep)
{
	uint32_t bsize, n, i;
	uint64_t span;
	uint32_t *ptrs;
	char *buf;
	int changed;

	bsize = 1024u << le32toh(disk.d_fs.e2fs_log_bsize);
	n = bsize / 4;
	span = 1;
	for (i = 1; i < (uint32_t)level; i++)
		span *= n;
	if ((buf = malloc(bsize)) == NULL)
		err(8, "cannot allocate indirect buffer");
	if (ext2fs_bread(&disk, blk, buf, bsize) != (ssize_t)bsize) {
		free(buf);
		pwarn("INDIRECT BLOCK %ju READ FAILED\n", (uintmax_t)blk);
		return (0);
	}
	ptrs = (uint32_t *)buf;
	changed = 0;
	for (i = 0; i < n; i++) {
		uint64_t b = le32toh(ptrs[i]);
		uint64_t lblk = base + (uint64_t)i * span;

		if (b == 0)
			continue;
		if (lblk >= keep) {
			ptrs[i] = 0;
			changed = 1;
			continue;
		}
		if (level > 1 && lblk + span > keep &&
		    truncate_indirect(b, level - 1, lblk, keep))
			changed = 1;
	}
	if (changed && ext2fs_bwrite(&disk, blk, buf, bsize) !=
	    (ssize_t)bsize)
		pwarn("INDIRECT BLOCK %ju WRITE FAILED\n", (uintmax_t)blk);
	free(buf);
	return (changed);
}

static int
truncate_direct(struct ext2fs_dinode *di, uint64_t keep)
{
	uint32_t bsize, n, i, j;
	uint64_t base, span;
	int changed;

	bsize = 1024u << le32toh(disk.d_fs.e2fs_log_bsize);
	n = bsize / 4;
	changed = 0;
	for (i = 0; i < EXT2_NDIR_BLOCKS; i++) {
		if (i >= keep && le32toh(di->e2di_blocks[i]) != 0) {
			di->e2di_blocks[i] = 0;
			changed = 1;
		}
	}
	if (keep <= EXT2_NDIR_BLOCKS) {
		for (i = EXT2_IND_BLOCK; i < EXT2_N_BLOCKS; i++) {
			if (le32toh(di->e2di_blocks[i]) != 0) {
				di->e2di_blocks[i] = 0;
				changed = 1;
			}
		}
		return (changed);
	}
	base = EXT2_NDIR_BLOCKS;
	for (i = EXT2_IND_BLOCK; i < EXT2_N_BLOCKS; i++) {
		int level = i - EXT2_IND_BLOCK + 1;

		span = 1;
		for (j = 0; j < (uint32_t)level; j++)
			span *= n;
		if (le32toh(di->e2di_blocks[i]) != 0) {
			if (base >= keep) {
				di->e2di_blocks[i] = 0;
				changed = 1;
			} else if (base + span > keep &&
			    truncate_indirect(le32toh(di->e2di_blocks[i]),
			    level, base, keep))
				changed = 1;
		}
		base += span;
	}
	return (changed);
}

/*
 * Release the blocks of di beyond its current size.  Returns nonzero
 * when the inode was changed.
 */
static int
truncate_inode(struct ext2fs_dinode *di)
{
	struct inodesc idesc;
	struct ext4_extent_header *eh;
	uint32_t bsize;
	uint64_t size, keep;
	int changed, extents;

	bsize = 1024u << le32toh(disk.d_fs.e2fs_log_bsize);
	size = le32toh(di->e2di_size);
	if ((le16toh(di->e2di_mode) & S_IFMT) == S_IFREG)
		size |= (uint64_t)le32toh(di->e2di_size_high) << 32;
	keep = howmany(size, bsize);
	extents = (le32toh(di->e2di_flags) & EXT4_EXTENTS) != 0;

	if (keep == 0) {
		if (extents) {
			eh = (struct ext4_extent_header *)di->e2di_blocks;
			eh->eh_ecount = htole16(0);
			eh->eh_depth = htole16(0);
		} else
			memset(di->e2di_blocks, 0, sizeof(di->e2di_blocks));
		di->e2di_nblock = htole32(0);
		return (1);
	}

	if (extents)
		changed = truncate_ext_node(
		    (struct ext4_extent_header *)di->e2di_blocks, keep);
	else
		changed = truncate_direct(di, keep);
	if (changed) {
		nrecount = 0;
		memset(&idesc, 0, sizeof(idesc));
		idesc.id_type = ADDR;
		idesc.id_func = countblock;
		idesc.id_fix = IGNORE;
		ckinode(di, &idesc);
		di->e2di_nblock = htole32(nrecount);
		di->e2di_nblock_high = 0;
	}
	return (changed);
}

/*
 * Process the superblock orphan list.  This runs after journal replay
 * and before pass 1, so freed inodes and blocks are simply omitted
 * from the blockmap and rebuilt by pass 5.
 */
void
orphan_check(void)
{
	struct ext2fs *fs;
	struct ext2fs_dinode di;
	struct inodesc idesc;
	char msg[64];
	char *seen;
	uint32_t firstino, head, ino, next;
	int declined;

	fs = &disk.d_fs;
	head = le32toh(fs->e3fs_last_orphan);
	if (head == 0)
		return;

	if (nflag) {
		pwarn("ORPHANED INODES PRESENT; RUN WITHOUT -n\n");
		uncorrected = 1;
		return;
	}

	firstino = le32toh(fs->e2fs_rev) == E2FS_REV0 ? EXT2_FIRSTINO :
	    le32toh(fs->e2fs_first_ino);
	seen = calloc((size_t)maxino + 1, 1);
	if (seen == NULL)
		err(8, "cannot allocate orphan seen bitmap");
	memset(&idesc, 0, sizeof(idesc));
	idesc.id_fix = DONTKNOW;
	declined = 0;

	if ((le16toh(fs->e2fs_state) & E2FS_ERRORS) != 0) {
		pwarn("ORPHAN LIST IGNORED DUE TO FILE SYSTEM ERRORS\n");
		uncorrected = 1;
		goto done;
	}

	for (ino = head; ino != 0; ino = next) {
		if (ino < firstino || ino > (uint32_t)maxino) {
			pwarn("ILLEGAL ORPHAN INODE I=%u\n", ino);
			uncorrected = 1;
			break;
		}
		if (seen[ino] != 0) {
			pwarn("ORPHAN LOOP I=%u\n", ino);
			uncorrected = 1;
			break;
		}
		seen[ino] = 1;
		if (ginode(ino, &di) != 0) {
			pwarn("ORPHAN INODE %u READ FAILED\n", ino);
			uncorrected = 1;
			break;
		}
		next = le32toh(di.e2di_dtime);
		if (next != 0 && (next < firstino || next > (uint32_t)maxino)) {
			pwarn("ILLEGAL ORPHAN NEXT I=%u\n", next);
			uncorrected = 1;
			next = 0;
		}
		if (le16toh(di.e2di_mode) == 0)
			continue;

		if (le16toh(di.e2di_nlink) == 0) {
			(void)snprintf(msg, sizeof(msg),
			    "CLEAR ORPHANED INODE I=%u", ino);
			if (dofix(&idesc, msg) == 0) {
				declined = 1;
				continue;
			}
			memset(&di, 0, sizeof(di));
			if (ext2fs_iput(&disk, ino, &di) != 0) {
				pwarn("INODE %u WRITE FAILED\n", ino);
				uncorrected = 1;
			} else
				fsmodified = 1;
		} else {
			(void)snprintf(msg, sizeof(msg),
			    "TRUNCATE ORPHANED INODE I=%u", ino);
			if (dofix(&idesc, msg) == 0) {
				declined = 1;
				continue;
			}
			(void)truncate_inode(&di);
			di.e2di_dtime = htole32(0);
			if (ext2fs_iput(&disk, ino, &di) != 0) {
				pwarn("INODE %u WRITE FAILED\n", ino);
				uncorrected = 1;
			} else
				fsmodified = 1;
		}
	}

done:
	if (declined)
		uncorrected = 1;
	fs->e3fs_last_orphan = htole32(0);
	if (ext2fs_sbwrite(&disk, disk.d_sblockloc) != 0) {
		pwarn("SUPERBLOCK WRITE FAILED\n");
		uncorrected = 1;
	} else
		fsmodified = 1;
	free(seen);
}
