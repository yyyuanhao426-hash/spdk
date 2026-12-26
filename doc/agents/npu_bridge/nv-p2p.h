#ifndef _NV_P2P_H_
#define _NV_P2P_H_
/*
 * Minimal nv-p2p.h (canonical public layout). udma.ko compiled with this
 * header and udma_npu_bridge.ko share the same definitions, so the struct
 * offsets stay consistent across both modules.
 */
#include <linux/types.h>

#define NVIDIA_P2P_PAGE_SIZE_4KB	0
#define NVIDIA_P2P_PAGE_SIZE_64KB	1
#define NVIDIA_P2P_PAGE_SIZE_128KB	2
#define NVIDIA_P2P_PAGE_SIZE_MAX	3
#define NVIDIA_P2P_GPU_UUID_LEN		16

struct nvidia_p2p_page {
	u64 physical_address;
	u32 valid;
	u32 padding[5];
};

struct nvidia_p2p_page_table {
	u32 version;
	u32 page_size;
	u8 gpu_uuid[NVIDIA_P2P_GPU_UUID_LEN];
	u32 entries;
	struct nvidia_p2p_page **pages;
	void (*callback)(void *data);
	void *data;
	u32 status;
};

int nvidia_p2p_get_pages(u64 p2p_token, u32 va_space, u64 virtual_address,
	u64 length, struct nvidia_p2p_page_table **page_table,
	void (*free_callback)(void *data), void *data);
int nvidia_p2p_put_pages(u64 p2p_token, u32 va_space, u64 virtual_address,
	struct nvidia_p2p_page_table *page_table);
int nvidia_p2p_free_page_table(struct nvidia_p2p_page_table *page_table);

#endif /* _NV_P2P_H_ */
