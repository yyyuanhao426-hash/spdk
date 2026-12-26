#ifndef _UDMA_GPU_P2P_OPS_H_
#define _UDMA_GPU_P2P_OPS_H_
/*
 * Standalone copy of struct udma_gpu_p2p_ops (from urma/hw/udma/
 * udma_nv_p2p_bridge.h in this repo). Kept self-contained so this bridge
 * module builds without the urma driver tree (the running kernel's udma.ko
 * is built from a vendor source version that is not publicly available).
 */
#include <linux/types.h>
#include <linux/module.h>
#include "nv-p2p.h"

struct udma_gpu_p2p_ops {
	int (*get_pages)(uint64_t gpu_va, uint64_t length,
			 struct nvidia_p2p_page_table **page_table,
			 void (*free_callback)(void *data), void *data);
	int (*put_pages)(uint64_t gpu_va, struct nvidia_p2p_page_table *page_table);
	int (*free_page_table)(struct nvidia_p2p_page_table *page_table);
	struct module *owner;
};

int udma_register_gpu_p2p_ops(const struct udma_gpu_p2p_ops *ops);
void udma_unregister_gpu_p2p_ops(const struct udma_gpu_p2p_ops *ops);

#endif /* _UDMA_GPU_P2P_OPS_H_ */
