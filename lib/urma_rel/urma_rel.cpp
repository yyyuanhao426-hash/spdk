// SPDX-License-Identifier: BSD-3-Clause
/* C bridge to mooncake::ub_reliability::Device. */

#include "spdk_internal/urma_rel.h"

#include <ub_reliability/device.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <vector>

namespace ubr = mooncake::ub_reliability;

struct urma_rel_device {
	std::unique_ptr<ubr::Device> device;
	uint64_t incarnation;
	uint32_t rail_count;
	bool closed;
};

static int
map_errno(int rc)
{
	if (rc > 0) {
		return -rc;
	}
	return rc;
}

static std::shared_ptr<urma_context_t>
share_context(urma_context_t *ctx)
{
	return std::shared_ptr<urma_context_t>(ctx, [](urma_context_t *) {});
}

int
urma_rel_device_create(const struct urma_rel_rail_cfg *rails, uint32_t rail_count,
		       const struct urma_rel_opts *opts, void *cb_ctx,
		       urma_rel_drained_cb drained, struct urma_rel_device **out)
{
	static uint64_t incarnation_seed = 0;

	if (rails == NULL || rail_count == 0 || rail_count > URMA_REL_MAX_RAILS ||
	    opts == NULL || out == NULL) {
		return -EINVAL;
	}
	*out = NULL;
	try {
		std::vector<ubr::Rail> device_rails;
		device_rails.reserve(rail_count);
		for (uint32_t i = 0; i < rail_count; i++) {
			if (rails[i].path_id == 0 || rails[i].context == NULL) {
				return -EINVAL;
			}
			ubr::Rail rail;
			rail.id = rails[i].path_id;
			rail.context = share_context(rails[i].context);
			rail.jfc = rails[i].jfc;
			rail.jfr = rails[i].jfr;
			rail.jetty = rails[i].jetty;
			rail.topology_rank = rails[i].topology_rank;
			rail.probe_enabled = rails[i].probe_enabled;
			device_rails.push_back(std::move(rail));
		}
		ubr::Options options;
		options.logical_id = opts->logical_id ? opts->logical_id : 1;
		options.send_jettys_per_rail = opts->send_jettys_per_rail ?
					       opts->send_jettys_per_rail :
					       URMA_REL_DEFAULT_SEND_JETTYS;
		options.pool_enabled = opts->pool_enabled;
		options.native_probe = opts->native_probe;
		options.unordered_pool_completions = opts->unordered_pool_completions;
		options.jfc_reserve = opts->jfc_reserve;
		options.send_timeout = std::chrono::milliseconds(opts->send_timeout_ms);
		options.background_maintenance = false;
		if (drained != NULL) {
			options.drained = [cb_ctx, drained](ubr::PathId id, urma_jetty_t *jetty,
							   urma_jfr_t *jfr,
							   urma_jfc_t *jfc) {
				return drained(cb_ctx, id, jetty, jfr, jfc);
			};
		}
		std::unique_ptr<ubr::Device> rollback;
		std::unique_ptr<ubr::Device> device =
			ubr::Device::create(std::move(device_rails), options, &rollback);
		if (!device) {
			if (rollback) {
				rollback->beginStop();
				(void)rollback->close();
			}
			return -EIO;
		}
		auto *handle = new (std::nothrow) urma_rel_device();
		if (handle == NULL) {
			device->beginStop();
			(void)device->close();
			return -ENOMEM;
		}
		handle->device = std::move(device);
		handle->incarnation = ++incarnation_seed;
		handle->rail_count = rail_count;
		handle->closed = false;
		*out = handle;
		return 0;
	} catch (...) {
		return -EIO;
	}
}

int
urma_rel_device_begin_stop(struct urma_rel_device *dev)
{
	if (dev == NULL || !dev->device) {
		return -EINVAL;
	}
	try {
		dev->device->beginStop();
		return 0;
	} catch (...) {
		return -EIO;
	}
}

int
urma_rel_device_close(struct urma_rel_device *dev)
{
	if (dev == NULL || !dev->device) {
		return -EINVAL;
	}
	try {
		int rc = dev->device->close();
		if (rc == 0) {
			dev->closed = true;
			return 0;
		}
		return map_errno(rc);
	} catch (...) {
		return -EIO;
	}
}

void
urma_rel_device_destroy(struct urma_rel_device *dev)
{
	if (dev == NULL) {
		return;
	}
	if (dev->device) {
		/* The Device destructor terminates if close() has not succeeded.
		 * Never destroy a device that still owns provider resources. */
		if (!dev->closed) {
			dev->device->beginStop();
			if (dev->device->close() == 0) {
				dev->closed = true;
			}
		}
		if (!dev->closed) {
			fprintf(stderr, "urma_rel: device still busy at destroy; leaking\n");
			return;
		}
		dev->device.reset();
	}
	delete dev;
}

uint64_t
urma_rel_incarnation(const struct urma_rel_device *dev)
{
	return dev != NULL ? dev->incarnation : 0;
}

uint32_t
urma_rel_rail_count(const struct urma_rel_device *dev)
{
	return dev != NULL ? dev->rail_count : 0;
}

int
urma_rel_jetty_id(const struct urma_rel_device *dev, uint32_t index,
		  urma_jetty_id_t *id)
{
	if (dev == NULL || !dev->device || id == NULL) {
		return -EINVAL;
	}
	try {
		auto ids = dev->device->jettyIds();
		if (index >= ids.size()) {
			return -ERANGE;
		}
		*id = ids[index];
		return 0;
	} catch (...) {
		return -EIO;
	}
}

int
urma_rel_export_jetty(const struct urma_rel_device *dev, uint32_t index,
		      struct urma_rel_blob *out, uint64_t *epoch)
{
	if (dev == NULL || !dev->device || out == NULL) {
		return -EINVAL;
	}
	memset(out, 0, sizeof(*out));
	try {
		std::vector<uint64_t> epochs;
		auto descs = dev->device->exportJettys(epochs);
		if (index >= descs.size() || index >= epochs.size() || descs[index].empty()) {
			return -ENOENT;
		}
		void *copy = malloc(descs[index].size());
		if (copy == NULL) {
			return -ENOMEM;
		}
		memcpy(copy, descs[index].data(), descs[index].size());
		out->data = copy;
		out->length = (uint32_t)descs[index].size();
		if (epoch != NULL) {
			*epoch = epochs[index];
		}
		return 0;
	} catch (...) {
		return -EIO;
	}
}

int
urma_rel_export_probe(const struct urma_rel_device *dev, uint32_t index,
		      struct urma_rel_blob *out, urma_seg_t *seg)
{
	if (dev == NULL || !dev->device || out == NULL) {
		return -EINVAL;
	}
	memset(out, 0, sizeof(*out));
	try {
		auto descs = dev->device->exportSegments(nullptr);
		if (index >= descs.size()) {
			return -ENOENT;
		}
		if (seg != NULL) {
			auto segs = dev->device->probeSegments();
			if (index >= segs.size()) {
				return -ENOENT;
			}
			*seg = segs[index];
		}
		if (descs[index].empty()) {
			return 0;
		}
		void *copy = malloc(descs[index].size());
		if (copy == NULL) {
			return -ENOMEM;
		}
		memcpy(copy, descs[index].data(), descs[index].size());
		out->data = copy;
		out->length = (uint32_t)descs[index].size();
		return 0;
	} catch (...) {
		return -EIO;
	}
}

urma_target_jetty_t *
urma_rel_import_jetty(struct urma_rel_device *dev, const struct urma_rel_peer *peers,
		      uint32_t count)
{
	if (dev == NULL || !dev->device || peers == NULL || count == 0) {
		return NULL;
	}
	try {
		std::vector<ubr::Peer> remote;
		std::vector<size_t> local_indices;
		remote.reserve(count);
		local_indices.reserve(count);
		for (uint32_t i = 0; i < count; i++) {
			const auto &p = peers[i];
			if (p.jetty_ctx == NULL || p.jetty_ctx_len < sizeof(urma_rjetty_t) ||
			    p.incarnation == 0 || p.topology_epoch == 0 ||
			    p.target_epoch == 0 || p.local_index >= dev->rail_count) {
				return NULL;
			}
			ubr::Peer peer;
			peer.jetty_context.assign((const uint8_t *)p.jetty_ctx,
						  (const uint8_t *)p.jetty_ctx + p.jetty_ctx_len);
			memcpy(&peer.jetty, peer.jetty_context.data(), sizeof(peer.jetty));
			peer.token.token = 0xACFE; /* SPDK_URMA_DEFAULT_TOKEN */
			if (p.probe_ctx != NULL && p.probe_ctx_len != 0) {
				peer.probe_context.assign((const uint8_t *)p.probe_ctx,
							  (const uint8_t *)p.probe_ctx +
							  p.probe_ctx_len);
			}
			peer.probe_segment = p.probe_segment;
			peer.incarnation = p.incarnation;
			peer.version.topology_epoch = p.topology_epoch;
			peer.version.target_epoch = p.target_epoch;
			remote.push_back(std::move(peer));
			local_indices.push_back(p.local_index);
		}
		return dev->device->importJetty(std::move(remote), std::move(local_indices));
	} catch (...) {
		return NULL;
	}
}

int
urma_rel_unimport_jetty(struct urma_rel_device *dev, urma_target_jetty_t *target)
{
	if (dev == NULL || !dev->device || target == NULL) {
		return -EINVAL;
	}
	try {
		return map_errno(dev->device->unimportJetty(target));
	} catch (...) {
		return -EIO;
	}
}

urma_target_seg_t *
urma_rel_register_local(struct urma_rel_device *dev, void *addr, size_t length,
			uint32_t access)
{
	if (dev == NULL || !dev->device || addr == NULL || length == 0) {
		return NULL;
	}
	try {
		std::vector<urma_seg_cfg_t> cfgs(dev->rail_count);
		for (auto &cfg : cfgs) {
			cfg.va = (uint64_t)(uintptr_t)addr;
			cfg.len = length;
			cfg.token_value.token = 0xACFE;
			cfg.flag.bs.access = access;
			cfg.flag.bs.token_policy = URMA_TOKEN_NONE;
		}
		return dev->device->registerSegment(std::move(cfgs));
	} catch (...) {
		return NULL;
	}
}

int
urma_rel_export_segment(const struct urma_rel_device *dev, urma_target_seg_t *local,
			uint32_t index, urma_seg_t *seg)
{
	if (dev == NULL || !dev->device || local == NULL || seg == NULL) {
		return -EINVAL;
	}
	try {
		auto descs = dev->device->descriptors(local);
		if (index >= descs.size()) {
			return -ENOENT;
		}
		*seg = descs[index];
		return 0;
	} catch (...) {
		return -EIO;
	}
}

urma_target_seg_t *
urma_rel_import_remote(struct urma_rel_device *dev, const urma_seg_t *seg,
		       uint32_t local_count, const uint32_t *local_indices,
		       uint32_t access)
{
	if (dev == NULL || !dev->device || seg == NULL || local_count == 0) {
		return NULL;
	}
	try {
		std::vector<ubr::RemoteSegment> remote;
		std::vector<size_t> lanes;
		remote.reserve(local_count);
		lanes.reserve(local_count);
		std::vector<uint8_t> ctx(sizeof(urma_seg_t));
		memcpy(ctx.data(), seg, sizeof(*seg));
		for (uint32_t i = 0; i < local_count; i++) {
			uint32_t lane = local_indices != NULL ? local_indices[i] : i;
			if (lane >= dev->rail_count) {
				return NULL;
			}
			ubr::RemoteSegment r;
			r.segment = *seg;
			r.context = ctx;
			r.address = 0;
			r.token.token = 0xACFE;
			r.flag.bs.access = access;
			r.flag.bs.cacheable = URMA_NON_CACHEABLE;
			r.flag.bs.mapping = URMA_SEG_NOMAP;
			r.incarnation = 1;
			remote.push_back(std::move(r));
			lanes.push_back(lane);
		}
		/* preparePooledSegment defers provider import until a path is selected. */
		if (dev->device->pathState(dev->device->activePath()) != ubr::PathState::kReady) {
			return NULL;
		}
		return dev->device->preparePooledSegment(std::move(remote),
							 std::move(lanes));
	} catch (...) {
		return NULL;
	}
}

int
urma_rel_release_segment(struct urma_rel_device *dev, urma_target_seg_t *seg)
{
	if (dev == NULL || !dev->device || seg == NULL) {
		return -EINVAL;
	}
	try {
		return map_errno(dev->device->releaseSegment(seg));
	} catch (...) {
		return -EIO;
	}
}

int
urma_rel_post_rw(struct urma_rel_device *dev, bool read, urma_target_jetty_t *target,
		 urma_target_seg_t *local_seg, void *local_addr,
		 urma_target_seg_t *remote_seg, void *remote_addr, uint32_t length,
		 uint64_t cookie, uint64_t deadline_ns)
{
	if (dev == NULL || !dev->device || target == NULL || local_seg == NULL ||
	    remote_seg == NULL) {
		return -EINVAL;
	}
	try {
		urma_sge_t local = {}, remote = {};
		urma_jfs_wr_t wr = {}, *bad = NULL;
		local.addr = (uint64_t)(uintptr_t)local_addr;
		local.len = length;
		local.tseg = local_seg;
		remote.addr = (uint64_t)(uintptr_t)remote_addr;
		remote.len = length;
		remote.tseg = remote_seg;
		wr.opcode = read ? URMA_OPC_READ : URMA_OPC_WRITE;
		wr.rw.src.sge = read ? &remote : &local;
		wr.rw.src.num_sge = 1;
		wr.rw.dst.sge = read ? &local : &remote;
		wr.rw.dst.num_sge = 1;
		wr.tjetty = target;
		wr.user_ctx = cookie;
		wr.flag.bs.complete_enable = 1;
		int rc = dev->device->postJettySendWr(&wr, &bad, std::vector<uint8_t>{},
						   deadline_ns);
		return map_errno(rc);
	} catch (...) {
		return -EIO;
	}
}

int
urma_rel_poll(struct urma_rel_device *dev, urma_cr_t *records, bool *unknown, int count)
{
	if (dev == NULL || !dev->device || records == NULL || count <= 0) {
		return -EINVAL;
	}
	try {
		return dev->device->pollJfc(count, records, unknown);
	} catch (...) {
		return -EIO;
	}
}

uint32_t
urma_rel_active_path(const struct urma_rel_device *dev)
{
	if (dev == NULL || !dev->device) {
		return 0;
	}
	try {
		return dev->device->activePath();
	} catch (...) {
		return 0;
	}
}

int
urma_rel_path_state(const struct urma_rel_device *dev, uint32_t path_id)
{
	if (dev == NULL || !dev->device) {
		return -1;
	}
	try {
		return (int)dev->device->pathState(path_id);
	} catch (...) {
		return -1;
	}
}

int
urma_rel_report_fault(struct urma_rel_device *dev, uint32_t path_id)
{
	if (dev == NULL || !dev->device) {
		return -EINVAL;
	}
	try {
		return map_errno(dev->device->reportFault(path_id));
	} catch (...) {
		return -EIO;
	}
}

int
urma_rel_report_recovery(struct urma_rel_device *dev, uint32_t path_id)
{
	if (dev == NULL || !dev->device) {
		return -EINVAL;
	}
	try {
		return map_errno(dev->device->reportRecovery(path_id));
	} catch (...) {
		return -EIO;
	}
}
