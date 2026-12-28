// SPDX-License-Identifier: GPL-2.0
/*
 * udma_npu_bridge.c - NPU HBM peer-memory bridge for udma.ko
 *
 * Mirrors udma_nv_p2p_bridge.c (the NVIDIA reference bridge in this repo):
 * implements struct udma_gpu_p2p_ops and registers it via the GPL-exported
 * udma_register_gpu_p2p_ops(). Where the NVIDIA bridge pins GPU pages via
 * nvidia.ko, this bridge pins Ascend NPU HBM pages via the GPL-exported
 * hal_kernel_p2p_get_pages()/hal_kernel_p2p_put_pages() (asdrv_svm.ko).
 *
 * Contract notes (from ascend_kernel_hal.h on the target machine):
 *   int hal_kernel_p2p_get_pages(u64 va, u64 len,
 *           void (*free_callback)(void *data), void *data,
 *           struct hal_p2p_page_table **page_table);
 *   - va/len must be device-4KB aligned; only real device physical memory
 *   - hal returns 4KB-granular pages for normal allocs, but for large
 *     allocations (>=2MB with ACL_MEM_MALLOC_HUGE_FIRST) page_size may be
 *     2MB (P3-36: page_size=2097152 rejected as -22)
 *   - must be paired with hal_kernel_p2p_put_pages()
 *
 * This bridge pins exactly the aligned range of the HBM allocation (no 64KB
 * rounding: aclrtMalloc bases can be 4KB-only aligned; over-ranging breaks
 * asdrv_svm p2p refcounting, P3-29). It converts arbitrary hal page_size into
 * udma-supported SG page granularity: 64KB chunks when hal page_size >= 64KB
 * and va/len are 64KB-aligned, otherwise 4KB chunks.
 */
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/errno.h>
#include <linux/string.h>
#include "nv-p2p.h"
#include "udma_gpu_p2p_ops.h"

/* asdrv_svm.ko (GPL-exported) — signatures from ascend_kernel_hal.h */
struct hal_p2p_page_info {
	u64 pa;
	u64 reserved[4];
};

struct hal_p2p_page_table {
	u32 version;
	u64 page_size;
	struct hal_p2p_page_info *pages_info;
	u64 page_num;
	u64 reserved[4];
};

extern int hal_kernel_p2p_get_pages(u64 va, u64 len,
		void (*free_callback)(void *data), void *data,
		struct hal_p2p_page_table **page_table);
extern int hal_kernel_p2p_put_pages(struct hal_p2p_page_table *page_table);

#define NPU_PAGE_SHIFT		12	/* hal granularity: device 4KB */
#define NPU_PAGE_SIZE		(1u << NPU_PAGE_SHIFT)

/* per-registration state, hung off page_table->data */
struct npu_bridge_state {
	struct hal_p2p_page_table *hal_pt;
	u64 va;
	u64 len;
	bool force_freed;
};

/*
 * asdrv_svm p2p release callback. We pass our own state (not udma's seg,
 * which is freed before the provider callback may fire). If the memory is
 * freed while still pinned, mark force_freed so put_pages skips hal_put.
 */
static void npu_hal_free_cb(void *data)
{
	struct npu_bridge_state *st = data;

	if (st)
		WRITE_ONCE(st->force_freed, true);
}

static int npu_get_pages(uint64_t va, uint64_t len,
			 struct nvidia_p2p_page_table **page_table,
			 void (*free_callback)(void *data), void *data)
{
	struct hal_p2p_page_table *hal_pt = NULL;
	struct nvidia_p2p_page_table *pt = NULL;
	struct nvidia_p2p_page **pages = NULL;
	struct npu_bridge_state *st = NULL;
	u64 hal_ps, out_ps, n, i, chunks_per_hal;
	int ret;

	(void)free_callback;
	(void)data;

	if (!page_table || !len || (va & (NPU_PAGE_SIZE - 1)) ||
	    (len & (NPU_PAGE_SIZE - 1)))
		return -EINVAL;

	st = kzalloc(sizeof(*st), GFP_KERNEL);
	if (!st)
		return -ENOMEM;

	ret = hal_kernel_p2p_get_pages(va, len, npu_hal_free_cb, st, &hal_pt);
	if (ret) {
		kfree(st);
		return ret;
	}

	hal_ps = hal_pt->page_size ? hal_pt->page_size : NPU_PAGE_SIZE;
	if (hal_ps < NPU_PAGE_SIZE || (hal_ps & (hal_ps - 1))) {
		pr_err("npu_bridge: unsupported hal page_size %llu\n", hal_ps);
		ret = -EINVAL;
		goto err_hal;
	}
	if (hal_ps > NPU_PAGE_SIZE &&
	    ((va & (hal_ps - 1)) || (len & (hal_ps - 1)))) {
		pr_err("npu_bridge: unaligned va/len for hal page_size %llu va=0x%llx len=0x%llx\n",
		       hal_ps, va, len);
		ret = -EINVAL;
		goto err_hal;
	}

	/* Convert hal pages to udma SG granularity. */
	if (hal_ps >= 65536 && !(va & 0xFFFF) && !(len & 0xFFFF))
		out_ps = 65536;
	else
		out_ps = NPU_PAGE_SIZE;

	chunks_per_hal = hal_ps / out_ps;
	n = len / out_ps;
	if (!hal_pt->pages_info || hal_pt->page_num < len / hal_ps) {
		pr_err("npu_bridge: short page list page_num=%llu need=%llu\n",
		       hal_pt->page_num, len / hal_ps);
		ret = -EINVAL;
		goto err_hal;
	}

	pt = kzalloc(sizeof(*pt), GFP_KERNEL);
	pages = kcalloc(n, sizeof(*pages), GFP_KERNEL);
	if (!pt || !pages) {
		ret = -ENOMEM;
		goto err_alloc;
	}

	for (i = 0; i < n; i++) {
		struct nvidia_p2p_page *pg = kzalloc(sizeof(*pg), GFP_KERNEL);
		u64 hal_idx = i / chunks_per_hal;
		u64 in_off = (i % chunks_per_hal) * out_ps;

		if (!pg) {
			ret = -ENOMEM;
			goto err_alloc;
		}
		pg->physical_address = hal_pt->pages_info[hal_idx].pa + in_off;
		pg->valid = 1;
		pages[i] = pg;
	}

	st->hal_pt = hal_pt;
	st->va = va;
	st->len = len;
	WRITE_ONCE(st->force_freed, false);

	pt->version = 0;
	pt->page_size = (out_ps == 65536) ? NVIDIA_P2P_PAGE_SIZE_64KB :
			NVIDIA_P2P_PAGE_SIZE_4KB;
	pt->entries = n;
	pt->pages = pages;
	pt->callback = free_callback;
	pt->data = st;

	*page_table = pt;
	return 0;

err_alloc:
	if (pages) {
		for (i = 0; i < n; i++)
			kfree(pages[i]);
		kfree(pages);
	}
	kfree(pt);
err_hal:
	hal_kernel_p2p_put_pages(hal_pt);
	/* keep st alive for a possible late asdrv_svm callback (same as release) */
	return ret;
}

static void npu_release(struct nvidia_p2p_page_table *page_table)
{
	struct npu_bridge_state *st;
	u64 i;

	st = page_table->data;
	if (st && st->hal_pt && !READ_ONCE(st->force_freed))
		hal_kernel_p2p_put_pages(st->hal_pt);

	if (page_table->pages) {
		for (i = 0; i < page_table->entries; i++)
			kfree(page_table->pages[i]);
		kfree(page_table->pages);
	}
	/*
	 * st is intentionally not freed here: asdrv_svm may still invoke the
	 * release callback with st as data after put_pages (seen in P3-29 on
	 * abrupt process exit). Keep this small state alive to avoid UAF.
	 */
	kfree(page_table);
}

static int npu_put_pages(uint64_t va, struct nvidia_p2p_page_table *page_table)
{
	if (!page_table)
		return -EINVAL;

	npu_release(page_table);
	return 0;
}

static int npu_free_page_table(struct nvidia_p2p_page_table *page_table)
{
	if (!page_table)
		return -EINVAL;

	npu_release(page_table);
	return 0;
}

static const struct udma_gpu_p2p_ops npu_ops = {
	.get_pages	= npu_get_pages,
	.put_pages	= npu_put_pages,
	.free_page_table = npu_free_page_table,
	.owner		= THIS_MODULE,
};

static int __init npu_bridge_init(void)
{
	int ret = udma_register_gpu_p2p_ops(&npu_ops);

	if (ret == -EBUSY)
		pr_err("npu_bridge: gpu_p2p provider already registered\n");
	else if (ret)
		pr_err("npu_bridge: register failed, ret=%d (udma.ko gpu_p2p "
		       "framework present?)\n", ret);
	else
		pr_info("npu_bridge: registered NPU HBM peer-memory provider\n");
	return ret;
}

static void __exit npu_bridge_exit(void)
{
	udma_unregister_gpu_p2p_ops(&npu_ops);
	pr_info("npu_bridge: unregistered\n");
}

module_init(npu_bridge_init);
module_exit(npu_bridge_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("NDS project");
MODULE_DESCRIPTION("Ascend NPU HBM peer-memory bridge for udma gpu_p2p framework");
