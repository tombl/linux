// SPDX-License-Identifier: GPL-2.0-or-later
/* file-nommu.c: no-MMU version of ramfs
 *
 * Copyright (C) 2005 Red Hat, Inc. All Rights Reserved.
 * Written by David Howells (dhowells@redhat.com)
 */

#include <linux/module.h>
#include <linux/fs.h>
#include <linux/iversion.h>
#include <linux/mm.h>
#include <linux/pagemap.h>
#include <linux/highmem.h>
#include <linux/init.h>
#include <linux/string.h>
#include <linux/backing-dev.h>
#include <linux/ramfs.h>
#include <linux/folio_batch.h>
#include <linux/mman.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/falloc.h>
#include <linux/filelock.h>
#include <linux/overflow.h>
#include <linux/sched/signal.h>
#include <linux/uio.h>

#include <linux/uaccess.h>
#include "internal.h"

static int ramfs_nommu_setattr(struct mnt_idmap *, struct dentry *, struct iattr *);
static unsigned long ramfs_nommu_get_unmapped_area(struct file *file,
						   unsigned long addr,
						   unsigned long len,
						   unsigned long pgoff,
						   unsigned long flags);
static int ramfs_nommu_mmap_prepare(struct vm_area_desc *desc);
static long ramfs_nommu_fallocate(struct file *file, int mode, loff_t offset,
				  loff_t len);

/*
 * As in tmpfs, reading a hole returns zeros and allocates nothing. A ramfs page
 * cannot be reclaimed, so the page that generic_file_read_iter() would add
 * stays until the file is truncated or deleted.
 */
static ssize_t ramfs_nommu_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	struct file *file = iocb->ki_filp;
	struct address_space *mapping = file->f_mapping;
	ssize_t retval = 0;

	while (iov_iter_count(to)) {
		loff_t pos = iocb->ki_pos;
		loff_t size = i_size_read(mapping->host);
		struct folio *folio;
		size_t offset, nr, ret;

		if (pos >= size)
			break;

		folio = filemap_get_folio(mapping, pos >> PAGE_SHIFT);
		/* a page that its first write has not filled yet is a hole too */
		if (!IS_ERR(folio) && !folio_test_uptodate(folio)) {
			folio_put(folio);
			folio = ERR_PTR(-ENOENT);
		}

		/*
		 * A truncate may have zeroed the end of the page. A write may
		 * have filled the hole and then grown the file: the next pass
		 * reads what it added.
		 */
		size = min(size, i_size_read(mapping->host));
		if (pos >= size) {
			if (!IS_ERR(folio))
				folio_put(folio);
			break;
		}

		if (IS_ERR(folio)) {
			offset = offset_in_page(pos);
			nr = min_t(loff_t, size - pos, PAGE_SIZE - offset);
			nr = min(nr, iov_iter_count(to));
			ret = iov_iter_zero(nr, to);
		} else {
			offset = offset_in_folio(folio, pos);
			nr = min_t(loff_t, size - pos,
				   folio_size(folio) - offset);
			nr = min(nr, iov_iter_count(to));
			ret = copy_folio_to_iter(folio, offset, nr, to);
			folio_put(folio);
		}

		retval += ret;
		iocb->ki_pos += ret;
		if (ret < nr) {
			if (!retval)
				retval = -EFAULT;
			break;
		}
		cond_resched();
	}

	file_accessed(file);
	return retval;
}

/* Data is spliced from the file's own pages, a hole from temporary ones. */
static ssize_t ramfs_nommu_splice_read(struct file *in, loff_t *ppos,
				       struct pipe_inode_info *pipe,
				       size_t len, unsigned int flags)
{
	loff_t size = i_size_read(in->f_mapping->host);
	loff_t hole;

	if (*ppos >= size)
		return 0;
	len = min_t(loff_t, len, size - *ppos);
	hole = mapping_seek_hole_data(in->f_mapping, *ppos, *ppos + len,
				      SEEK_HOLE);
	if (hole > *ppos)
		return filemap_splice_read(in, ppos, pipe, hole - *ppos, flags);
	return copy_splice_read(in, ppos, pipe, len, flags);
}

static ssize_t ramfs_nommu_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	unsigned int seals;
	ssize_t ret;

	iocb->ki_flags &= ~IOCB_DIRECT;

	inode_lock(inode);
	ret = generic_write_checks(iocb, from);
	if (ret > 0) {
		seals = *ramfs_seals(inode);
		if ((seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE)) ||
		    ((seals & F_SEAL_GROW) &&
		     iocb->ki_pos + iov_iter_count(from) > i_size_read(inode)))
			ret = -EPERM;
		else
			ret = __generic_file_write_iter(iocb, from);
	}
	inode_unlock(inode);

	return ret;
}

static unsigned ramfs_mmap_capabilities(struct file *file)
{
	return NOMMU_MAP_DIRECT | NOMMU_MAP_COPY | NOMMU_MAP_READ |
		NOMMU_MAP_WRITE | NOMMU_MAP_EXEC;
}

/* As in tmpfs, O_DIRECT is allowed and does nothing: there is no device. */
static int ramfs_nommu_open(struct inode *inode, struct file *file)
{
	file->f_mode |= FMODE_CAN_ODIRECT;
	return generic_file_open(inode, file);
}

/* As in tmpfs, a hole is where no page is allocated. */
static loff_t ramfs_nommu_llseek(struct file *file, loff_t offset, int whence)
{
	struct address_space *mapping = file->f_mapping;
	struct inode *inode = mapping->host;

	if (whence != SEEK_DATA && whence != SEEK_HOLE)
		return generic_file_llseek(file, offset, whence);
	if (offset < 0)
		return -ENXIO;

	inode_lock(inode);
	offset = mapping_seek_hole_data(mapping, offset, i_size_read(inode),
					whence);
	if (offset >= 0)
		offset = vfs_setpos(file, offset, inode->i_sb->s_maxbytes);
	inode_unlock(inode);
	return offset;
}

const struct file_operations ramfs_file_operations = {
	.open			= ramfs_nommu_open,
	.mmap_capabilities	= ramfs_mmap_capabilities,
	.mmap_prepare		= ramfs_nommu_mmap_prepare,
	.get_unmapped_area	= ramfs_nommu_get_unmapped_area,
	.read_iter		= ramfs_nommu_read_iter,
	.write_iter		= ramfs_nommu_write_iter,
	.fsync			= noop_fsync,
	.splice_read		= ramfs_nommu_splice_read,
	.splice_write		= iter_file_splice_write,
	.llseek			= ramfs_nommu_llseek,
	.fallocate		= ramfs_nommu_fallocate,
	.setlease		= generic_setlease,
};

const struct inode_operations ramfs_file_inode_operations = {
	.setattr		= ramfs_nommu_setattr,
	.getattr		= ramfs_getattr,
	.listxattr		= ramfs_listxattr,
	.fileattr_get		= ramfs_fileattr_get,
	.fileattr_set		= ramfs_fileattr_set,
};

/*****************************************************************************/
/*
 * add a contiguous set of pages into a ramfs inode when it's truncated from
 * size 0 on the assumption that it's going to be used for an mmap of shared
 * memory
 */
int ramfs_nommu_expand_for_mapping(struct inode *inode, size_t newsize)
{
	unsigned long npages, xpages, loop;
	struct page *pages;
	unsigned order;
	void *data;
	int ret;
	gfp_t gfp = mapping_gfp_mask(inode->i_mapping);

	/* memfd_create() makes an empty file, which has no pages or order */
	if (!newsize)
		return 0;

	/* make various checks */
	order = get_order(newsize);
	if (unlikely(order > MAX_PAGE_ORDER))
		return -EFBIG;

	ret = inode_newsize_ok(inode, newsize);
	if (ret)
		return ret;

	i_size_write(inode, newsize);

	/* allocate enough contiguous pages to be able to satisfy the
	 * request */
	pages = alloc_pages(gfp, order);
	if (!pages)
		return -ENOMEM;

	/* split the high-order page into an array of single pages */
	xpages = 1UL << order;
	npages = (newsize + PAGE_SIZE - 1) >> PAGE_SHIFT;

	split_page(pages, order);

	/* trim off any pages we don't actually require */
	for (loop = npages; loop < xpages; loop++)
		__free_page(pages + loop);

	/* clear the memory we allocated */
	newsize = PAGE_SIZE * npages;
	data = page_address(pages);
	memset(data, 0, newsize);

	/* attach all the pages to the inode's address space */
	for (loop = 0; loop < npages; loop++) {
		struct page *page = pages + loop;

		ret = add_to_page_cache_lru(page, inode->i_mapping, loop,
					gfp);
		if (ret < 0)
			goto add_error;

		/* prevent the page from being discarded on memory pressure */
		SetPageDirty(page);
		SetPageUptodate(page);

		/* too late to fail: the whole range is allocated */
		ramfs_charge_folio(inode, page_folio(page), true);
		unlock_page(page);
		put_page(page);
	}

	return 0;

add_error:
	while (loop < npages)
		__free_page(pages + loop++);
	return ret;
}

/*****************************************************************************/
/*
 *
 */
static int ramfs_nommu_resize(struct inode *inode, loff_t newsize, loff_t size)
{
	int ret;

	/* assume a truncate from zero size is going to be for the purposes of
	 * shared mmap, except on wasm, which has no mmap system call and no
	 * kernel path that maps a ramfs file (exec reads executables with
	 * kernel_read()), so it grows sparsely, as ramfs files do with an MMU */
	if (size == 0 && !IS_ENABLED(CONFIG_WASM)) {
		if (unlikely(newsize >> 32))
			return -EFBIG;

		return ramfs_nommu_expand_for_mapping(inode, newsize);
	}

	/* check that a decrease in size doesn't cut off any shared mappings */
	if (newsize < size) {
		ret = nommu_shrink_inode_mappings(inode, size, newsize);
		if (ret < 0)
			return ret;
	}

	truncate_setsize(inode, newsize);
	return 0;
}

/*
 * Without an MMU, tmpfs is ramfs, so provide the part of tmpfs's fallocate
 * that callers reserving space before they write a file rely on
 * (systemd-journald's seqnum file and InnoDB's data files, for example).
 * Every page in the range is allocated, and mode 0 then grows the file to the
 * end of the range.
 *
 * The pages are allocated one at a time, not contiguously as when an empty
 * file is expanded for a shared mapping, so a file grown this way is not
 * guaranteed to be mappable shared. FALLOC_FL_KEEP_SIZE is supported only within the file's
 * size: pages beyond it would be in the way of that expansion. The other modes,
 * except punching holes, are not supported.
 */
static long ramfs_nommu_fallocate(struct file *file, int mode, loff_t offset,
				  loff_t len)
{
	struct inode *inode = file_inode(file);
	struct address_space *mapping = inode->i_mapping;
	pgoff_t index, last;
	loff_t end, size;
	int ret;

	if (mode & ~(FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE))
		return -EOPNOTSUPP;
	if (check_add_overflow(offset, len, &end))
		return -EFBIG;

	inode_lock(inode);
	if (mode & FALLOC_FL_PUNCH_HOLE) {
		ret = -EPERM;
		if (*ramfs_seals(inode) & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE))
			goto out;
		/* a shared mapping uses the file's pages themselves */
		ret = mapping_mapped(mapping) ? -ETXTBSY : file_modified(file);
		if (!ret)
			truncate_pagecache_range(inode, offset, end - 1);
		goto out;
	}

	size = i_size_read(inode);
	if (end > size && (*ramfs_seals(inode) & F_SEAL_GROW)) {
		ret = -EPERM;
		goto out;
	}
	if (end > size) {
		ret = -EOPNOTSUPP;
		if (mode & FALLOC_FL_KEEP_SIZE)
			goto out;
		ret = inode_newsize_ok(inode, end);
		if (ret)
			goto out;
	}

	ret = file_modified(file);
	if (ret)
		goto out;

	last = (end - 1) >> PAGE_SHIFT;
	for (index = offset >> PAGE_SHIFT; index <= last; index++) {
		struct folio *folio;

		if (fatal_signal_pending(current)) {
			ret = -EINTR;
			break;
		}

		folio = __filemap_get_folio(mapping, index, FGP_LOCK | FGP_CREAT,
					    mapping_gfp_mask(mapping));
		if (IS_ERR(folio)) {
			ret = PTR_ERR(folio);
			break;
		}
		ret = ramfs_charge_folio(inode, folio, false);
		if (ret) {
			generic_error_remove_folio(mapping, folio);
			folio_unlock(folio);
			folio_put(folio);
			break;
		}
		if (!folio_test_uptodate(folio)) {
			folio_zero_range(folio, 0, folio_size(folio));
			folio_mark_uptodate(folio);
		}
		/* prevent the page from being discarded on memory pressure */
		folio_mark_dirty(folio);
		folio_unlock(folio);
		folio_put(folio);
		cond_resched();
	}

	if (ret) {
		/* drop the pages allocated beyond the file's size */
		if (end > size)
			truncate_pagecache(inode, size);
		goto out;
	}

	if (end > size)
		i_size_write(inode, end);
out:
	inode_unlock(inode);
	return ret;
}

/*****************************************************************************/
/*
 * handle a change of attributes
 * - we're specifically interested in a change of size
 */
static int ramfs_nommu_setattr(struct mnt_idmap *idmap,
			       struct dentry *dentry, struct iattr *ia)
{
	struct inode *inode = d_inode(dentry);
	unsigned int old_ia_valid = ia->ia_valid;
	unsigned int seals = *ramfs_seals(inode);
	int ret = 0;

	/* POSIX UID/GID verification for setting inode attributes */
	ret = setattr_prepare(&nop_mnt_idmap, dentry, ia);
	if (ret)
		return ret;

	if ((seals & F_SEAL_EXEC) && (ia->ia_valid & ATTR_MODE) &&
	    ((inode->i_mode ^ ia->ia_mode) & 0111))
		return -EPERM;

	/* pick out size-changing events */
	if (ia->ia_valid & ATTR_SIZE) {
		loff_t size = inode->i_size;

		if ((ia->ia_size < size && (seals & F_SEAL_SHRINK)) ||
		    (ia->ia_size > size && (seals & F_SEAL_GROW)))
			return -EPERM;

		if (ia->ia_size != size) {
			ret = ramfs_nommu_resize(inode, ia->ia_size, size);
			if (!ret)
				inode_inc_iversion(inode);
			if (ret < 0 || ia->ia_valid == ATTR_SIZE)
				goto out;
		} else {
			/* we skipped the truncate but must still update
			 * timestamps
			 */
			ia->ia_valid |= ATTR_MTIME|ATTR_CTIME;
		}
	}

	setattr_copy(&nop_mnt_idmap, inode, ia);
 out:
	ia->ia_valid = old_ia_valid;
	return ret;
}

/*****************************************************************************/
/*
 * try to determine where a shared mapping can be made
 * - we require that:
 *   - the pages to be mapped must exist
 *   - the pages be physically contiguous in sequence
 */
static unsigned long ramfs_nommu_get_unmapped_area(struct file *file,
					    unsigned long addr, unsigned long len,
					    unsigned long pgoff, unsigned long flags)
{
	unsigned long maxpages, lpages, nr_folios, loop, ret, nr_pages, pfn;
	struct inode *inode = file_inode(file);
	struct folio_batch fbatch;
	loff_t isize;

	/* the mapping mustn't extend beyond the EOF */
	lpages = (len + PAGE_SIZE - 1) >> PAGE_SHIFT;
	isize = i_size_read(inode);

	ret = -ENOSYS;
	maxpages = (isize + PAGE_SIZE - 1) >> PAGE_SHIFT;
	if (pgoff >= maxpages)
		goto out;

	if (maxpages - pgoff < lpages)
		goto out;

	/* gang-find the pages */
	folio_batch_init(&fbatch);
	nr_pages = 0;
repeat:
	nr_folios = filemap_get_folios_contig(inode->i_mapping, &pgoff,
			ULONG_MAX, &fbatch);
	if (!nr_folios) {
		ret = -ENOSYS;
		return ret;
	}

	if (ret == -ENOSYS) {
		ret = (unsigned long) folio_address(fbatch.folios[0]);
		pfn = folio_pfn(fbatch.folios[0]);
	}
	/* check the pages for physical adjacency */
	for (loop = 0; loop < nr_folios; loop++) {
		if (pfn + nr_pages != folio_pfn(fbatch.folios[loop])) {
			ret = -ENOSYS;
			goto out_free; /* leave if not physical adjacent */
		}
		nr_pages += folio_nr_pages(fbatch.folios[loop]);
		if (nr_pages >= lpages)
			goto out_free; /* successfully found desired pages*/
	}

	if (nr_pages < lpages) {
		folio_batch_release(&fbatch);
		goto repeat; /* loop if pages are missing */
	}
	/* okay - all conditions fulfilled */

out_free:
	folio_batch_release(&fbatch);
out:
	return ret;
}

/*****************************************************************************/
/*
 * set up a mapping for shared memory segments
 */
static int ramfs_nommu_mmap_prepare(struct vm_area_desc *desc)
{
	if (!is_nommu_shared_vma_flags(&desc->vma_flags))
		return -ENOSYS;

	file_accessed(desc->file);
	desc->vm_ops = &generic_file_vm_ops;
	return 0;
}
