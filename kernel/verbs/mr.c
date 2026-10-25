// SPDX-License-Identifier: GPL-2.0-only
#include <linux/pci.h>
#include <linux/scatterlist.h>
#include <linux/vmalloc.h>
#include "strix_nhi.h"
#include "native_platform.h"

struct sn_mr *sn_mr_get(struct sn_qp *q, u32 key, u64 address, u32 length, u32 access)
{
	struct sn_device *d = sn_dev(q->ib.device);
	struct sn_mr *m;

	lockdep_assert_held(&d->lock);
	list_for_each_entry(m, &d->mrs, entry) {
		if (m->ib.lkey != key || m->ib.pd != q->ib.pd)
			continue;
		if ((m->access & access) != access ||
		    !sn_range(m->base, m->size, address, length))
			return NULL;
		m->users++;
		return m;
	}
	return NULL;
}
void sn_mr_put(struct sn_mr *m)
{
	if (m) {
		lockdep_assert_held(&sn_dev(m->ib.device)->lock);
		WARN_ON(!m->users);
		m->users--;
	}
}
int sn_mr_copy(struct sn_mr *m, u64 address, void *buffer, u32 length, bool to_mr)
{
	size_t skip;

	/* A receive posted with no scatter entry has no MR and takes no bytes. */
	if (!m)
		return length ? -EFAULT : 0;
	lockdep_assert_held(&sn_dev(m->ib.device)->lock);
	if (!m->users || !sn_range(m->base, m->size, address, length) ||
	    (to_mr && !(m->access & IB_ACCESS_LOCAL_WRITE)))
		return -EACCES;
	if (!length)
		return 0;
	if (m->dmabuf) {
		/* GPU memory: through the CPU mapping made at registration. An
		 * importer must not touch the exporter's scatterlist pages. */
		size_t off = address - m->base;

		if (to_mr)
			iosys_map_memcpy_to(&m->vmap, off, buffer, length);
		else
			iosys_map_memcpy_from(buffer, &m->vmap, off, length);
		return 0;
	}
	/* CPU memory: through the kernel mapping of its pinned pages made at
	 * registration. x86 caches are coherent with the user's own mapping and
	 * with the NHI, so this alias needs no flushing. */
	skip = address - m->base + ib_umem_offset(m->umem);
	if (to_mr)
		memcpy(m->vaddr + skip, buffer, length);
	else
		memcpy(buffer, m->vaddr + skip, length);
	return 0;
}
const void *sn_mr_cpu(struct sn_mr *m, u64 address)
{
	u64 off = address - m->base;

	if (m->dmabuf)
		return m->vmap.is_iomem ? NULL : m->vmap.vaddr + off;
	return m->vaddr + off + ib_umem_offset(m->umem);
}
/* Map a CPU MR's pinned pages contiguously for the kernel (sn_mr.vaddr). */
static void *sn_umem_vmap(struct ib_umem *umem)
{
	unsigned long n = ib_umem_num_pages(umem), i = 0;
	struct sg_page_iter it;
	struct page **pages;
	void *vaddr = NULL;

	pages = kvmalloc_array(n, sizeof(*pages), GFP_KERNEL);
	if (!pages)
		return NULL;
	for_each_sgtable_page(&umem->sgt_append.sgt, &it, 0) {
		if (i == n)
			break;
		pages[i++] = sg_page_iter_page(&it);
	}
	if (i == n)
		vaddr = vmap(pages, n, VM_MAP, PAGE_KERNEL);
	kvfree(pages);
	return vaddr;
}
/* DMA-map a CPU MR's pinned pages for one NHI (first zero-copy use there);
 * unmapped again at deregistration. Slot 0 maps the umem's own table, as
 * before rail groups. Another NHI needs a copy of it, because dma_map_sg()
 * stores the device's addresses in the entries themselves. */
static int sn_mr_map_cpu(struct sn_mr *m, struct sn_mr_map *map, struct device *dev)
{
	struct sg_table *src = &m->umem->sgt_append.sgt;
	struct scatterlist *s, *t;
	int i, n;

	if (map == &m->map[0]) {
		map->sgt = src;
	} else {
		if (sg_alloc_table(&map->clone, src->orig_nents, GFP_KERNEL))
			return -ENOMEM;
		t = map->clone.sgl;
		for_each_sg(src->sgl, s, src->orig_nents, i) {
			sg_set_page(t, sg_page(s), s->length, s->offset);
			t = sg_next(t);
		}
		map->cloned = true;
		map->sgt = &map->clone;
	}
	n = dma_map_sg(dev, map->sgt->sgl, map->sgt->orig_nents, DMA_BIDIRECTIONAL);
	if (!n) {
		if (map->cloned)
			sg_free_table(&map->clone);
		map->cloned = false;
		map->sgt = NULL;
		return -ENOMEM;
	}
	map->dev = get_device(dev);
	map->nents = n;
	map->cur_sg = NULL; map->cur_idx = 0; map->cur_off = 0;
	return 0;
}
struct sn_mr_map *sn_mr_find_map(struct sn_mr *m, struct device *dev)
{
	unsigned int i;

	for (i = 0; dev && i < SN_MR_MAPS; i++)
		if (m->map[i].dev == dev)
			return &m->map[i];
	return NULL;
}
struct sn_mr_map *sn_mr_mapping(struct sn_link *l, struct sn_mr *m)
{
	struct device *dev = sn_link_nhi(l);
	struct sn_mr_map *map;
	unsigned int i;
	int ret;

	lockdep_assert_held(&l->device->lock);
	map = sn_mr_find_map(m, dev);
	if (map)
		return map;
	/* A GPU MR is mapped for every NHI it can use at registration. */
	if (m->dmabuf)
		return ERR_PTR(-ENODEV);
	for (i = 0; i < SN_MR_MAPS; i++) {
		if (m->map[i].dev)
			continue;
		ret = sn_mr_map_cpu(m, &m->map[i], dev);
		if (ret)
			return ERR_PTR(ret);
		map = &m->map[i];
		break;
	}
	if (!map)
		return ERR_PTR(-ENOSPC);
	/* Grouped: map for the other links' NHIs now, at first use, rather than
	 * under d->lock at the moment a failover needs them. Best effort; a
	 * failure here retries on use there. */
	if (l->device->grouped) {
		struct sn_device *d = l->device;

		for (i = 0; i < SN_MAX_LINKS; i++) {
			struct sn_link *x = d->links[i];
			unsigned int j;

			if (!x || x == l || sn_mr_find_map(m, sn_link_nhi(x)))
				continue;
			for (j = 0; j < SN_MR_MAPS; j++)
				if (!m->map[j].dev) {
					sn_mr_map_cpu(m, &m->map[j], sn_link_nhi(x));
					break;
				}
		}
	}
	return map;
}
/* NHI DMA address for an iova inside the MR, and the contiguous bytes
 * available there (bounded by the DMA segment). Never spans segments. */
dma_addr_t sn_mr_dma(struct sn_mr *m, struct sn_mr_map *map, u64 address, u32 *max_len)
{
	struct scatterlist *sg;
	u64 skip = address - m->base + ib_umem_offset(m->umem), off;
	unsigned int i;

	*max_len = 0;
	/* Resume from the cursor when the walk moves forward, which is the normal
	 * case within a burst; otherwise restart from the head. */
	if (map->cur_sg && skip >= map->cur_off) {
		sg = map->cur_sg; off = map->cur_off; i = map->cur_idx;
	} else {
		sg = map->sgt->sgl; off = 0; i = 0;
	}
	for (; i < (unsigned int)map->nents && sg; i++, sg = sg_next(sg)) {
		if (skip < off + sg_dma_len(sg)) {
			u64 inner = skip - off;

			*max_len = sg_dma_len(sg) - inner;
			map->cur_sg = sg; map->cur_idx = i; map->cur_off = off;
			return sg_dma_address(sg) + inner;
		}
		off += sg_dma_len(sg);
	}
	return 0;
}
/* Every supported NHI in the system, with a reference each. A grouped GPU MR
 * is mapped for all of them at registration: only registration has the
 * DMA-BUF fd, and a failover attempt may burst through either cable. Strix
 * Halo has exactly two (SN_MR_MAPS); on a machine with more, a link on an
 * NHI beyond the first two could not take a GPU MR zero-copy. */
static unsigned int sn_nhis(struct device **devs, unsigned int max)
{
	struct pci_dev *p = NULL;
	unsigned int n = 0;

	while (n < max && (p = pci_get_device(PCI_VENDOR_ID_AMD, PCI_ANY_ID, p)))
		if (sn_supported_nhi(p->vendor, p->device))
			devs[n++] = get_device(&p->dev);
	pci_dev_put(p);
	return n;
}
struct ib_mr *sn_reg_user_mr(struct ib_pd *pd, u64 start, u64 length,
			   u64 iova, int access, struct ib_dmah *dmah,
			   struct ib_udata *udata)
{
	struct sn_device *d = sn_dev(pd->device);
	struct sn_mr *m;
	int ret = 0;
	u64 pinned = PAGE_ALIGN((start & ~PAGE_MASK) + length);

	/* Optional access bits (relaxed ordering, ...) are hints a driver may
	 * ignore, and none of them applies to this one. perftest's bandwidth
	 * tests ask for relaxed ordering. */
	access &= ~IB_ACCESS_OPTIONAL;
	if (!udata || udata->inlen || udata->outlen || dmah || access & ~SN_ACCESS_FLAGS)
		return ERR_PTR(-EOPNOTSUPP);
	if (!length || length > SN_MR_BYTES || start > ULONG_MAX ||
	    !sn_range(start, length, start, length) ||
	    !sn_range(iova, length, iova, length) ||
	    ((access & IB_ACCESS_REMOTE_WRITE) && !(access & IB_ACCESS_LOCAL_WRITE)))
		return ERR_PTR(-EINVAL);
	m = kzalloc(sizeof(*m), GFP_KERNEL);
	if (!m)
		return ERR_PTR(-ENOMEM);
	mutex_lock(&d->lock);
	if (d->dead) ret = -ENODEV;
	else if (d->mr_count == SN_MAX_MRS || pinned > SN_PIN_BYTES - d->pinned)
		ret = -ENOMEM;
	else if (d->key_serial == U32_MAX) ret = -EOVERFLOW;
	if (ret)
		goto fail;
	m->umem = ib_umem_get_va(&d->ib, start, length, access);
	if (IS_ERR(m->umem)) {
		ret = PTR_ERR(m->umem);
		goto fail;
	}
	m->vaddr = sn_umem_vmap(m->umem);
	if (!m->vaddr) {
		ib_umem_release(m->umem);
		ret = -ENOMEM;
		goto fail;
	}
	m->ib.device = &d->ib;
	m->ib.pd = pd;
	m->ib.lkey = ++d->key_serial;
	m->ib.rkey = m->ib.lkey;
	m->base = iova; m->size = length; m->pinned = pinned; m->access = access;
	m->ib.iova = iova; m->ib.length = length;
	list_add_tail(&m->entry, &d->mrs);
	d->mr_count++; d->pinned += pinned;
	mutex_unlock(&d->lock);
	return &m->ib;
fail:
	mutex_unlock(&d->lock);
	kfree(m);
	return ERR_PTR(ret);
}
/* Register GPU memory exported as a DMA-BUF (docs/GPU_DIRECT_VERBS.md). The
 * attachment is made for the NHI's DMA device -- this IB device has none of
 * its own -- pinned, mapped and trimmed to [offset, offset + length) by the
 * core helper; the data path then uses that mapping as is. A CPU mapping is
 * made too, because the staged paths (small or unaligned operations, and the
 * zero-copy READ fallback's snapshot) copy through sn_mr_copy(). Alone, the
 * attachment is for the link's NHI; grouped, there is one per NHI (sn_nhis). */
struct ib_mr *sn_reg_user_mr_dmabuf(struct ib_pd *pd, u64 offset, u64 length,
				   u64 iova, int fd, int access,
				   struct ib_dmah *dmah,
				   struct uverbs_attr_bundle *attrs)
{
	struct sn_device *d = sn_dev(pd->device);
	struct ib_umem_dmabuf *umems[SN_MR_MAPS] = { NULL };
	struct device *devs[SN_MR_MAPS];
	unsigned int n = 0, i;
	struct sn_mr *m;
	u64 pinned = PAGE_ALIGN(length);
	int ret = 0;

	access &= ~IB_ACCESS_OPTIONAL;	/* hints; see sn_reg_user_mr() */
	if (dmah || access & ~SN_ACCESS_FLAGS)
		return ERR_PTR(-EOPNOTSUPP);
	/* Page-aligned offset and iova keep a frame-aligned iova frame-aligned in
	 * DMA space; the core helper trims the table to whole pages. */
	if (!length || length > SN_MR_BYTES ||
	    (offset | iova) & ~PAGE_MASK || offset > ULONG_MAX - length ||
	    !sn_range(iova, length, iova, length) ||
	    ((access & IB_ACCESS_REMOTE_WRITE) && !(access & IB_ACCESS_LOCAL_WRITE)))
		return ERR_PTR(-EINVAL);
	m = kzalloc(sizeof(*m), GFP_KERNEL);
	if (!m)
		return ERR_PTR(-ENOMEM);
	mutex_lock(&d->lock);
	if (d->dead) ret = -ENODEV;
	else if (d->mr_count == SN_MAX_MRS || pinned > SN_PIN_BYTES - d->pinned)
		ret = -ENOMEM;
	else if (d->key_serial == U32_MAX) ret = -EOVERFLOW;
	if (!ret && !d->grouped && !d->links[0])
		ret = -ENODEV;
	if (ret)
		goto fail;
	if (!d->grouped)
		devs[n++] = get_device(sn_link_nhi(d->links[0]));
	/* Reserve the slot and quota before dropping the lock for the import,
	 * which may wait on the exporter's fences. */
	d->mr_count++; d->pinned += pinned;
	mutex_unlock(&d->lock);

	if (d->grouped)
		n = sn_nhis(devs, SN_MR_MAPS);
	ret = -ENODEV;
	for (i = 0; i < n; i++) {
		umems[i] = ib_umem_dmabuf_get_pinned_with_dma_device(&d->ib,
			devs[i], offset, length, fd, access);
		if (IS_ERR(umems[i])) {
			ret = PTR_ERR(umems[i]);
			umems[i] = NULL;
			goto release;
		}
	}
	if (n)
		ret = dma_buf_vmap_unlocked(umems[0]->attach->dmabuf, &m->vmap);
	if (ret)
		goto release;
	mutex_lock(&d->lock);
	if (d->dead || d->key_serial == U32_MAX) {
		ret = d->dead ? -ENODEV : -EOVERFLOW;
		mutex_unlock(&d->lock);
		dma_buf_vunmap_unlocked(umems[0]->attach->dmabuf, &m->vmap);
		goto release;
	}
	m->dmabuf = umems[0];
	m->umem = &umems[0]->umem;
	m->ib.device = &d->ib;
	m->ib.pd = pd;
	m->ib.lkey = ++d->key_serial;
	m->ib.rkey = m->ib.lkey;
	m->base = iova; m->size = length; m->pinned = pinned; m->access = access;
	m->ib.iova = iova; m->ib.length = length;
	/* Each exporter mapping, trimmed to the MR, is that NHI's mapping; the
	 * slots take over the device references. */
	for (i = 0; i < n; i++) {
		m->map[i].dev = devs[i];
		m->map[i].dmabuf = i ? umems[i] : NULL;
		m->map[i].sgt = &umems[i]->umem.sgt_append.sgt;
		m->map[i].nents = umems[i]->umem.sgt_append.sgt.nents;
	}
	list_add_tail(&m->entry, &d->mrs);
	mutex_unlock(&d->lock);
	return &m->ib;
release:
	for (i = 0; i < n; i++) {
		if (umems[i])
			ib_umem_release(&umems[i]->umem);
		put_device(devs[i]);
	}
	mutex_lock(&d->lock);
	d->mr_count--; d->pinned -= pinned;
fail:
	mutex_unlock(&d->lock);
	kfree(m);
	return ERR_PTR(ret);
}
/* Undo a registration's mappings and drop its memory: each NHI mapping of a
 * CPU MR, or the CPU mapping and extra attachments of a GPU MR (whose first
 * NHI mapping, pin, attachment and DMA-BUF reference ib_umem_release()
 * drops). */
static void sn_mr_release(struct sn_mr *m)
{
	unsigned int i;

	if (m->dmabuf)
		dma_buf_vunmap_unlocked(m->dmabuf->attach->dmabuf, &m->vmap);
	for (i = 0; i < SN_MR_MAPS; i++) {
		struct sn_mr_map *map = &m->map[i];

		if (!map->dev)
			continue;
		if (map->dmabuf)
			ib_umem_release(&map->dmabuf->umem);
		else if (!m->dmabuf)
			dma_unmap_sg(map->dev, map->sgt->sgl, map->sgt->orig_nents,
				     DMA_BIDIRECTIONAL);
		if (map->cloned)
			sg_free_table(&map->clone);
		put_device(map->dev);
	}
	if (m->vaddr)
		vunmap(m->vaddr);
	ib_umem_release(m->umem);
}
int sn_dereg_mr(struct ib_mr *ib, struct ib_udata *udata)
{
	struct sn_mr *m = container_of(ib, struct sn_mr, ib);
	struct sn_device *d = sn_dev(ib->device);

	mutex_lock(&d->lock);
	if (m->users) {
		mutex_unlock(&d->lock);
		return -EBUSY;
	}
	list_del(&m->entry);
	d->mr_count--; d->pinned -= m->pinned;
	sn_mr_release(m);
	mutex_unlock(&d->lock);
	kfree(m);
	return 0;
}
