/*   SPDX-License-Identifier: BSD-3-Clause */
/*
 * Narrow C interface to the standalone ub_reliability::Device (URMA RM).
 * SPDK transport code is C; the implementation lives in lib/urma_rel.
 */

#ifndef SPDK_INTERNAL_URMA_REL_H
#define SPDK_INTERNAL_URMA_REL_H

#include "spdk/stdinc.h"
#include <urma_api.h>

#ifdef __cplusplus
extern "C" {
#endif

struct urma_rel_device;

#define URMA_REL_MAX_RAILS 4
#define URMA_REL_DEFAULT_SEND_JETTYS 6

struct urma_rel_rail_cfg {
	uint32_t path_id;
	urma_context_t *context;
	urma_jfc_cfg_t jfc;
	urma_jfr_cfg_t jfr;
	urma_jetty_cfg_t jetty;
	size_t topology_rank;
	bool probe_enabled;
};

struct urma_rel_opts {
	uint32_t logical_id;
	uint16_t send_jettys_per_rail;
	uint32_t send_timeout_ms;
	bool pool_enabled;
	bool native_probe;
	bool unordered_pool_completions;
	uint32_t jfc_reserve;
};

struct urma_rel_peer {
	const void *jetty_ctx;
	uint32_t jetty_ctx_len;
	const void *probe_ctx;
	uint32_t probe_ctx_len;
	urma_seg_t probe_segment;
	uint64_t incarnation;
	uint64_t topology_epoch;
	uint64_t target_epoch;
	uint32_t local_index;
};

struct urma_rel_blob {
	void *data;
	uint32_t length;
};

/* Callback proving that no DMA or CQE can follow on a drained queue. */
typedef bool (*urma_rel_drained_cb)(void *ctx, uint32_t path_id,
				    urma_jetty_t *jetty, urma_jfr_t *jfr,
				    urma_jfc_t *jfc);

int urma_rel_device_create(const struct urma_rel_rail_cfg *rails, uint32_t rail_count,
			   const struct urma_rel_opts *opts, void *cb_ctx,
			   urma_rel_drained_cb drained, struct urma_rel_device **out);
int urma_rel_device_begin_stop(struct urma_rel_device *dev);
int urma_rel_device_close(struct urma_rel_device *dev);
void urma_rel_device_destroy(struct urma_rel_device *dev);

uint64_t urma_rel_incarnation(const struct urma_rel_device *dev);
uint32_t urma_rel_rail_count(const struct urma_rel_device *dev);

int urma_rel_jetty_id(const struct urma_rel_device *dev, uint32_t index,
		      urma_jetty_id_t *id);
/* Exported advertised (slot 0) rjetty context; caller frees with free(). */
int urma_rel_export_jetty(const struct urma_rel_device *dev, uint32_t index,
			  struct urma_rel_blob *out, uint64_t *epoch);
/* Exported probe-area descriptor; caller frees out->data with free(). */
int urma_rel_export_probe(const struct urma_rel_device *dev, uint32_t index,
			  struct urma_rel_blob *out, urma_seg_t *seg);

urma_target_jetty_t *urma_rel_import_jetty(struct urma_rel_device *dev,
					   const struct urma_rel_peer *peers,
					   uint32_t count);
int urma_rel_unimport_jetty(struct urma_rel_device *dev, urma_target_jetty_t *target);

urma_target_seg_t *urma_rel_register_local(struct urma_rel_device *dev, void *addr,
					   size_t length, uint32_t access);
int urma_rel_export_segment(const struct urma_rel_device *dev,
			    urma_target_seg_t *local, uint32_t index, urma_seg_t *seg);
urma_target_seg_t *urma_rel_import_remote(struct urma_rel_device *dev,
					  const urma_seg_t *seg, uint32_t local_count,
					  const uint32_t *local_indices, uint32_t access);
int urma_rel_release_segment(struct urma_rel_device *dev, urma_target_seg_t *seg);

int urma_rel_post_rw(struct urma_rel_device *dev, bool read,
		     urma_target_jetty_t *target, urma_target_seg_t *local_seg,
		     void *local_addr, urma_target_seg_t *remote_seg,
		     void *remote_addr, uint32_t length, uint64_t cookie,
		     uint64_t deadline_ns);
int urma_rel_poll(struct urma_rel_device *dev, urma_cr_t *records, bool *unknown,
		  int count);

uint32_t urma_rel_active_path(const struct urma_rel_device *dev);
int urma_rel_path_state(const struct urma_rel_device *dev, uint32_t path_id);
int urma_rel_report_fault(struct urma_rel_device *dev, uint32_t path_id);
int urma_rel_report_recovery(struct urma_rel_device *dev, uint32_t path_id);

#ifdef __cplusplus
}
#endif

#endif /* SPDK_INTERNAL_URMA_REL_H */
