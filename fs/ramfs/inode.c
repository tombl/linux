/*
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
#include <linux/pagemap.h>
#include <linux/highmem.h>
#include <linux/time.h>
#include <linux/init.h>
#include <linux/string.h>
#include <linux/backing-dev.h>
#include <linux/ramfs.h>
#include <linux/sched.h>
#include <linux/parser.h>
#include <linux/magic.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/fs_context.h>
#include <linux/fs_parser.h>
#include <linux/mm.h>
#include <linux/statfs.h>
#include <linux/seq_file.h>
#include "internal.h"

struct ramfs_mount_opts {
	umode_t mode;
	unsigned long max_pages;	/* 0 for no limit */
};

struct ramfs_fs_info {
	struct ramfs_mount_opts mount_opts;
	atomic_long_t used_pages;
};

#define RAMFS_DEFAULT_MODE	0755

/*
 * Without CONFIG_SHMEM tmpfs is ramfs, so provide tmpfs's size limit. Each folio
 * is charged once, under its lock, and ->private then points to the filesystem
 * for ramfs_free_folio(). Reading a hole may exceed the limit: a read has no way
 * to report ENOSPC.
 */
int ramfs_charge_folio(struct inode *inode, struct folio *folio, bool force)
{
	struct ramfs_fs_info *fsi = inode->i_sb->s_fs_info;
	unsigned long max = fsi->mount_opts.max_pages;
	long nr = folio_nr_pages(folio);

	if (folio->private)
		return 0;
	if (atomic_long_add_return(nr, &fsi->used_pages) > max && max && !force) {
		atomic_long_sub(nr, &fsi->used_pages);
		return -ENOSPC;
	}
	folio->private = fsi;
	return 0;
}

static void ramfs_free_folio(struct folio *folio)
{
	struct ramfs_fs_info *fsi = folio->private;

	if (fsi)
		atomic_long_sub(folio_nr_pages(folio), &fsi->used_pages);
	folio->private = NULL;
}

static int ramfs_read_folio(struct file *file, struct folio *folio)
{
	ramfs_charge_folio(folio->mapping->host, folio, true);
	return ram_aops.read_folio(file, folio);
}

static int ramfs_write_begin(const struct kiocb *iocb,
			     struct address_space *mapping, loff_t pos,
			     unsigned int len, struct folio **foliop,
			     void **fsdata)
{
	struct ramfs_fs_info *fsi = mapping->host->i_sb->s_fs_info;
	unsigned long max = fsi->mount_opts.max_pages;
	int ret;

	/* A large folio is charged whole, so use the last pages one by one. */
	if (max && atomic_long_read(&fsi->used_pages) + (len >> PAGE_SHIFT) > max)
		len = min_t(size_t, len, PAGE_SIZE - offset_in_page(pos));
	ret = simple_write_begin(iocb, mapping, pos, len, foliop, fsdata);
	if (ret)
		return ret;
	ret = ramfs_charge_folio(mapping->host, *foliop, false);
	if (ret) {
		generic_error_remove_folio(mapping, *foliop);
		folio_unlock(*foliop);
		folio_put(*foliop);
	}
	return ret;
}

static int ramfs_write_end(const struct kiocb *iocb,
			   struct address_space *mapping, loff_t pos,
			   unsigned int len, unsigned int copied,
			   struct folio *folio, void *fsdata)
{
	return ram_aops.write_end(iocb, mapping, pos, len, copied, folio, fsdata);
}

static const struct address_space_operations ramfs_aops = {
	.read_folio	= ramfs_read_folio,
	.write_begin	= ramfs_write_begin,
	.write_end	= ramfs_write_end,
	.dirty_folio	= noop_dirty_folio,
	.free_folio	= ramfs_free_folio,
};

static const struct super_operations ramfs_ops;
static const struct inode_operations ramfs_dir_inode_operations;

struct inode *ramfs_get_inode(struct super_block *sb,
				const struct inode *dir, umode_t mode, dev_t dev)
{
	struct inode * inode = new_inode(sb);

	if (inode) {
		inode->i_ino = get_next_ino();
		inode_init_owner(&nop_mnt_idmap, inode, dir, mode);
		inode->i_mapping->a_ops = &ramfs_aops;
		mapping_set_gfp_mask(inode->i_mapping, GFP_HIGHUSER);
		mapping_set_unevictable(inode->i_mapping);
		mapping_set_large_folios(inode->i_mapping);
		simple_inode_init_ts(inode);
		switch (mode & S_IFMT) {
		default:
			init_special_inode(inode, mode, dev);
			break;
		case S_IFREG:
			inode->i_op = &ramfs_file_inode_operations;
			inode->i_fop = &ramfs_file_operations;
			break;
		case S_IFDIR:
			inode->i_op = &ramfs_dir_inode_operations;
			inode->i_fop = &simple_dir_operations;

			/* directory inodes start off with i_nlink == 2 (for "." entry) */
			inc_nlink(inode);
			break;
		case S_IFLNK:
			inode->i_op = &page_symlink_inode_operations;
			inode_nohighmem(inode);
			break;
		}
	}
	return inode;
}

/*
 * File creation. Allocate an inode, and we're done..
 */
/* SMP-safe */
static int
ramfs_mknod(struct mnt_idmap *idmap, struct inode *dir,
	    struct dentry *dentry, umode_t mode, dev_t dev)
{
	struct inode * inode = ramfs_get_inode(dir->i_sb, dir, mode, dev);
	int error = -ENOSPC;

	if (inode) {
		error = security_inode_init_security(inode, dir,
						     &dentry->d_name, NULL,
						     NULL);
		if (error) {
			iput(inode);
			goto out;
		}

		d_make_persistent(dentry, inode);
		error = 0;
		inode_set_mtime_to_ts(dir, inode_set_ctime_current(dir));
	}
out:
	return error;
}

static struct dentry *ramfs_mkdir(struct mnt_idmap *idmap, struct inode *dir,
				 struct dentry *dentry, umode_t mode)
{
	int retval = ramfs_mknod(&nop_mnt_idmap, dir, dentry, mode, 0);
	if (!retval)
		inc_nlink(dir);
	return ERR_PTR(retval);
}

static int ramfs_create(struct mnt_idmap *idmap, struct inode *dir,
			struct dentry *dentry, umode_t mode)
{
	return ramfs_mknod(&nop_mnt_idmap, dir, dentry, mode | S_IFREG, 0);
}

static int ramfs_symlink(struct mnt_idmap *idmap, struct inode *dir,
			 struct dentry *dentry, const char *symname)
{
	struct inode *inode;
	int error = -ENOSPC;

	inode = ramfs_get_inode(dir->i_sb, dir, S_IFLNK|S_IRWXUGO, 0);
	if (inode) {
		int l = strlen(symname)+1;

		error = security_inode_init_security(inode, dir,
						     &dentry->d_name, NULL,
						     NULL);
		if (error) {
			iput(inode);
			goto out;
		}

		error = page_symlink(inode, symname, l);
		if (!error) {
			d_make_persistent(dentry, inode);
			inode_set_mtime_to_ts(dir,
					      inode_set_ctime_current(dir));
		} else
			iput(inode);
	}
out:
	return error;
}

static int ramfs_tmpfile(struct mnt_idmap *idmap,
			 struct inode *dir, struct file *file, umode_t mode)
{
	struct inode *inode;
	int error;

	inode = ramfs_get_inode(dir->i_sb, dir, mode, 0);
	if (!inode)
		return -ENOSPC;

	error = security_inode_init_security(inode, dir,
					     &file_dentry(file)->d_name, NULL,
					     NULL);
	if (error) {
		iput(inode);
		goto out;
	}

	d_tmpfile(file, inode);
out:
	return finish_open_simple(file, error);
}

static const struct inode_operations ramfs_dir_inode_operations = {
	.create		= ramfs_create,
	.lookup		= simple_lookup,
	.link		= simple_link,
	.unlink		= simple_unlink,
	.symlink	= ramfs_symlink,
	.mkdir		= ramfs_mkdir,
	.rmdir		= simple_rmdir,
	.mknod		= ramfs_mknod,
	.rename		= simple_rename,
	.tmpfile	= ramfs_tmpfile,
};

/*
 * Display the mount options in /proc/mounts.
 */
static int ramfs_show_options(struct seq_file *m, struct dentry *root)
{
	struct ramfs_fs_info *fsi = root->d_sb->s_fs_info;

	if (fsi->mount_opts.mode != RAMFS_DEFAULT_MODE)
		seq_printf(m, ",mode=%o", fsi->mount_opts.mode);
	if (fsi->mount_opts.max_pages)
		seq_printf(m, ",size=%luk",
			   fsi->mount_opts.max_pages << (PAGE_SHIFT - 10));
	return 0;
}

static int ramfs_statfs(struct dentry *dentry, struct kstatfs *buf)
{
	struct ramfs_fs_info *fsi = dentry->d_sb->s_fs_info;
	unsigned long max = fsi->mount_opts.max_pages;
	int ret = simple_statfs(dentry, buf);

	if (!ret && max) {
		unsigned long used = atomic_long_read(&fsi->used_pages);

		buf->f_blocks = max;
		buf->f_bavail = buf->f_bfree = max - min(used, max);
	}
	return ret;
}

static const struct super_operations ramfs_ops = {
	.statfs		= ramfs_statfs,
	.drop_inode	= inode_just_drop,
	.show_options	= ramfs_show_options,
};

enum ramfs_param {
	Opt_mode,
	Opt_size,
};

const struct fs_parameter_spec ramfs_fs_parameters[] = {
	fsparam_u32oct("mode",	Opt_mode),
	fsparam_string("size",	Opt_size),
	{}
};

static int ramfs_parse_param(struct fs_context *fc, struct fs_parameter *param)
{
	struct fs_parse_result result;
	struct ramfs_fs_info *fsi = fc->s_fs_info;
	unsigned long long size;
	char *rest;
	int opt;

	opt = fs_parse(fc, ramfs_fs_parameters, param, &result);
	if (opt == -ENOPARAM) {
		opt = vfs_parse_fs_param_source(fc, param);
		if (opt != -ENOPARAM)
			return opt;
		/*
		 * We might like to report bad mount options here;
		 * but traditionally ramfs has ignored all mount options,
		 * and as it is used as a !CONFIG_SHMEM simple substitute
		 * for tmpfs, better continue to ignore other mount options.
		 */
		return 0;
	}
	if (opt < 0)
		return opt;

	switch (opt) {
	case Opt_mode:
		fsi->mount_opts.mode = result.uint_32 & S_IALLUGO;
		break;
	case Opt_size:
		/* as in tmpfs, where 0 means no limit too */
		size = memparse(param->string, &rest);
		if (*rest == '%') {
			size <<= PAGE_SHIFT;
			size *= totalram_pages();
			do_div(size, 100);
			rest++;
		}
		if (*rest)
			return invalfc(fc, "Bad value for 'size'");
		fsi->mount_opts.max_pages = DIV_ROUND_UP_ULL(size, PAGE_SIZE);
		break;
	}

	return 0;
}

static int ramfs_fill_super(struct super_block *sb, struct fs_context *fc)
{
	struct ramfs_fs_info *fsi = sb->s_fs_info;
	struct inode *inode;

	sb->s_maxbytes		= MAX_LFS_FILESIZE;
	sb->s_blocksize		= PAGE_SIZE;
	sb->s_blocksize_bits	= PAGE_SHIFT;
	sb->s_magic		= RAMFS_MAGIC;
	sb->s_op		= &ramfs_ops;
	sb->s_d_flags		= DCACHE_DONTCACHE;
	sb->s_time_gran		= 1;

	inode = ramfs_get_inode(sb, NULL, S_IFDIR | fsi->mount_opts.mode, 0);
	sb->s_root = d_make_root(inode);
	if (!sb->s_root)
		return -ENOMEM;

	return 0;
}

static int ramfs_get_tree(struct fs_context *fc)
{
	return get_tree_nodev(fc, ramfs_fill_super);
}

static void ramfs_free_fc(struct fs_context *fc)
{
	kfree(fc->s_fs_info);
}

static const struct fs_context_operations ramfs_context_ops = {
	.free		= ramfs_free_fc,
	.parse_param	= ramfs_parse_param,
	.get_tree	= ramfs_get_tree,
};

int ramfs_init_fs_context(struct fs_context *fc)
{
	struct ramfs_fs_info *fsi;

	fsi = kzalloc_obj(*fsi);
	if (!fsi)
		return -ENOMEM;

	fsi->mount_opts.mode = RAMFS_DEFAULT_MODE;
	/* tmpfs's default, but not for the kernel's own mounts */
	if (!strcmp(fc->fs_type->name, "tmpfs") && !(fc->sb_flags & SB_KERNMOUNT))
		fsi->mount_opts.max_pages = totalram_pages() / 2;
	fc->s_fs_info = fsi;
	fc->ops = &ramfs_context_ops;
	return 0;
}

void ramfs_kill_sb(struct super_block *sb)
{
	kfree(sb->s_fs_info);
	kill_anon_super(sb);
}

static struct file_system_type ramfs_fs_type = {
	.name		= "ramfs",
	.init_fs_context = ramfs_init_fs_context,
	.parameters	= ramfs_fs_parameters,
	.kill_sb	= ramfs_kill_sb,
	.fs_flags	= FS_USERNS_MOUNT,
};

static int __init init_ramfs_fs(void)
{
	return register_filesystem(&ramfs_fs_type);
}
fs_initcall(init_ramfs_fs);
