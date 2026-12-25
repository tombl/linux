/* file-mmu.c: ramfs MMU-based file operations
 *
 * Resizable simple ram filesystem for Linux.
 *
 * Copyright (C) 2000 Linus Torvalds.
 *               2000 Transmeta Corp.
 *
 * Usage limits added by David Gibson, Linuxcare Australia.
 * This file is released under the GPL.
 */

/*
 * NOTE! This filesystem is probably most useful
 * not as a real filesystem, but as an example of
 * how virtual filesystems can be written.
 *
 * It doesn't get much simpler than this. Consider
 * that this file implements the full semantics of
 * a POSIX-compliant read-write filesystem.
 *
 * Note in particular how the filesystem does not
 * need to implement any data structures of its own
 * to keep track of the virtual data: using the VFS
 * caches is sufficient.
 */

#include <linux/fs.h>
#include <linux/iversion.h>
#include <linux/mm.h>
#include <linux/ramfs.h>
#include <linux/sched.h>
#include <linux/filelock.h>

#include "internal.h"

static unsigned long ramfs_mmu_get_unmapped_area(struct file *file,
		unsigned long addr, unsigned long len, unsigned long pgoff,
		unsigned long flags)
{
	return mm_get_unmapped_area(file, addr, len, pgoff, flags);
}

static int ramfs_mmu_setattr(struct mnt_idmap *idmap, struct dentry *dentry,
			     struct iattr *ia)
{
	struct inode *inode = d_inode(dentry);
	loff_t size = i_size_read(inode);
	int ret;

	ret = simple_setattr(idmap, dentry, ia);
	if (!ret && (ia->ia_valid & ATTR_SIZE) && ia->ia_size != size)
		inode_inc_iversion(inode);
	return ret;
}

const struct file_operations ramfs_file_operations = {
	.read_iter	= generic_file_read_iter,
	.write_iter	= generic_file_write_iter,
	.mmap_prepare	= generic_file_mmap_prepare,
	.fsync		= noop_fsync,
	.splice_read	= filemap_splice_read,
	.splice_write	= iter_file_splice_write,
	.llseek		= generic_file_llseek,
	.setlease	= generic_setlease,
	.get_unmapped_area	= ramfs_mmu_get_unmapped_area,
};

const struct inode_operations ramfs_file_inode_operations = {
	.setattr	= ramfs_mmu_setattr,
	.getattr	= ramfs_getattr,
	.listxattr	= ramfs_listxattr,
	.fileattr_get	= ramfs_fileattr_get,
	.fileattr_set	= ramfs_fileattr_set,
};
