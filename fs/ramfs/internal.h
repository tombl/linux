/* SPDX-License-Identifier: GPL-2.0-or-later */
/* internal.h: ramfs internal definitions
 *
 * Copyright (C) 2005 Red Hat, Inc. All Rights Reserved.
 * Written by David Howells (dhowells@redhat.com)
 */


extern const struct inode_operations ramfs_file_inode_operations;

#ifdef CONFIG_RAMFS_XATTR
ssize_t ramfs_listxattr(struct dentry *dentry, char *buffer, size_t size);
#else
#define ramfs_listxattr NULL
#endif

int ramfs_charge_folio(struct inode *inode, struct folio *folio, bool force);
struct file_kattr;
int ramfs_fileattr_get(struct dentry *dentry, struct file_kattr *fa);
int ramfs_fileattr_set(const struct mnt_idmap *idmap, struct dentry *dentry,
		       struct file_kattr *fa);
int ramfs_getattr(const struct mnt_idmap *idmap, const struct path *path,
		  struct kstat *stat, u32 request_mask,
		  unsigned int query_flags);
