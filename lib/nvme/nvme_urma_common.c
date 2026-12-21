/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Huawei Technologies Co., Ltd.
 */

#include "spdk/config.h"
#include "nvme_urma_internal.h"

#define SPDK_URMA_PROVIDER_COUNT (SPDK_NVME_URMA_MEM_XDS + 1)

void *
spdk_urma_alloc_capsule_slots(size_t count, size_t slot_size)
{
	long host_page = sysconf(_SC_PAGESIZE);
	size_t alignment, bytes;
	void *slots;
	int rc;

	/* Registration expands to 4K grant pages. A calloc array can share its
	 * first/last page with another qpair's RX or TX array, causing overlapping
	 * live grants on bonding contexts (Doc 65). Own complete pages at both
	 * ends, including when the host uses pages larger than the grant granule. */
	if (host_page <= 0 || count == 0 || slot_size == 0) {
		errno = EINVAL;
		return NULL;
	}
	alignment = spdk_max((size_t)host_page, (size_t)4096);
	if ((alignment & (alignment - 1)) != 0 || count > SIZE_MAX / slot_size) {
		errno = EOVERFLOW;
		return NULL;
	}
	bytes = count * slot_size;
	if (bytes > SIZE_MAX - (alignment - 1)) {
		errno = EOVERFLOW;
		return NULL;
	}
	bytes = SPDK_ALIGN_CEIL(bytes, alignment);
	rc = posix_memalign(&slots, alignment, bytes);
	if (rc != 0) {
		errno = rc;
		return NULL;
	}
	memset(slots, 0, bytes);
	return slots;
}

struct spdk_nvme_urma_memory_region {
	void *addr;
	size_t length;
	enum spdk_nvme_urma_memory_type type;
	urma_target_seg_t *target_seg;
	const struct spdk_nvme_urma_memory_provider *provider;
	void *pin_handle;
	int dmabuf_fd;
	uint8_t *seg_ctx;
	size_t seg_ctx_length;
	int seg_ctx_error;
	/* Set before publishing a whole-pool region; immutable thereafter. */
	bool shared_pool;
	uint32_t owner_refs;
	/* Request-owned grants never outlive their final in-flight user. */
	bool shared_io;
	void *io_context;
	TAILQ_ENTRY(spdk_nvme_urma_memory_region) io_link;
};

struct spdk_urma_host_staging_slot {
	struct spdk_urma_host_staging_pool *pool;
	void *addr;
	uint32_t span; /* At each occupied slot: remaining slots in this allocation. */
};

struct spdk_urma_host_staging_pool {
	void *buffer;
	struct spdk_nvme_urma_memory_region *region;
	uint32_t count, slot_bytes, used, next;
	bool unusable;
	struct spdk_urma_host_staging_slot slots[];
};

static pthread_mutex_t g_host_staging_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct spdk_urma_host_memory_stats g_host_memory_stats;

#define URMA_HOST_STAT_ADD(field, value) \
	__atomic_fetch_add(&g_host_memory_stats.field, (value), __ATOMIC_RELAXED)

static uint64_t
spdk_urma_memory_now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

void
spdk_urma_get_host_memory_stats(struct spdk_urma_host_memory_stats *stats)
{
#define COPY_STAT(field) \
	stats->field = __atomic_load_n(&g_host_memory_stats.field, __ATOMIC_RELAXED)
	COPY_STAT(staging_acquires);
	COPY_STAT(staging_hits);
	COPY_STAT(staging_fallbacks);
	COPY_STAT(staging_releases);
	COPY_STAT(staging_registers);
	COPY_STAT(staging_unregisters);
	COPY_STAT(staging_lock_wait_ns);
	COPY_STAT(staging_lock_hold_ns);
	COPY_STAT(release_lock_wait_ns);
	COPY_STAT(release_lock_hold_ns);
	COPY_STAT(provider_unregisters);
	COPY_STAT(provider_unregister_ns);
	COPY_STAT(provider_registers);
	COPY_STAT(provider_register_ns);
	COPY_STAT(region_cleanup_ns);
#undef COPY_STAT
}

static pthread_mutex_t g_provider_mutex = PTHREAD_MUTEX_INITIALIZER;
static const struct spdk_nvme_urma_memory_provider *g_providers[SPDK_URMA_PROVIDER_COUNT];
static uint32_t g_provider_refs[SPDK_URMA_PROVIDER_COUNT];
static pthread_mutex_t g_runtime_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_runtime_refs;
static bool g_runtime_owned;
static struct spdk_nvme_urma_memory_stats g_memory_stats;
static pthread_mutex_t g_device_mutex = PTHREAD_MUTEX_INITIALIZER;
static TAILQ_HEAD(, spdk_urma_device) g_devices = TAILQ_HEAD_INITIALIZER(g_devices);
static pthread_once_t g_numa_chip_once = PTHREAD_ONCE_INIT;
static uint8_t *g_numa_chip_ids;
static size_t g_numa_chip_id_count;

#define SPDK_URMA_STAT_INC(member) \
	__atomic_fetch_add(&g_memory_stats.member, 1, __ATOMIC_RELAXED)

/* Keep provider-private bytes opaque. Reconstructing an rjetty from an EID
 * and ID discards the UB aggregation context and forces legacy kernel exchange. */
int
spdk_urma_hello_data_length(const struct spdk_urma_endpoint_desc *desc, uint32_t frame_length,
			    size_t *data_length)
{
	size_t total = 0;

	if (desc->jetty_count == 0 || desc->jetty_count > SPDK_URMA_MAX_JETTY_PER_EP) {
		return -EPROTO;
	}
	for (uint32_t i = 0; i < desc->jetty_count; i++) {
		if (desc->rjetty_lengths[i] < sizeof(urma_rjetty_t) ||
		    desc->rjetty_lengths[i] > SPDK_URMA_MAX_RJETTY_SIZE) {
			return -EPROTO;
		}
		total += desc->rjetty_lengths[i];
	}
	if (frame_length != sizeof(*desc) + total) {
		return -EPROTO;
	}
	*data_length = total;
	return 0;
}

int
spdk_urma_hello_reliable_length(const struct spdk_urma_endpoint_desc *desc,
				uint32_t frame_length, size_t *rjetty_length,
				size_t *rel_length)
{
	size_t total = 0;

	if (desc->jetty_count == 0 || desc->jetty_count > SPDK_URMA_MAX_JETTY_PER_EP ||
	    rjetty_length == NULL || rel_length == NULL) {
		return -EPROTO;
	}
	for (uint32_t i = 0; i < desc->jetty_count; i++) {
		if (desc->rjetty_lengths[i] < sizeof(urma_rjetty_t) ||
		    desc->rjetty_lengths[i] > SPDK_URMA_MAX_RJETTY_SIZE) {
			return -EPROTO;
		}
		total += desc->rjetty_lengths[i];
	}
	if (frame_length < sizeof(*desc) + total) {
		return -EPROTO;
	}
	*rjetty_length = total;
	*rel_length = frame_length - sizeof(*desc) - total;
	return 0;
}

int
spdk_urma_rel_parse_ep(const uint8_t *rel_data, size_t rel_length,
		       const struct spdk_urma_rel_ep_desc **ep,
		       const struct spdk_urma_rel_path_desc **paths,
		       const uint8_t **rjetty_data, const uint8_t **probe_data,
		       size_t *rjetty_length, size_t *probe_length)
{
	const struct spdk_urma_rel_ep_desc *hdr;
	const struct spdk_urma_rel_path_desc *p;
	const uint8_t *cursor;
	size_t fixed, rj = 0, pr = 0;

	if (rel_data == NULL || ep == NULL || paths == NULL || rjetty_data == NULL ||
	    probe_data == NULL || rjetty_length == NULL || probe_length == NULL ||
	    rel_length < sizeof(*hdr)) {
		return -EPROTO;
	}
	hdr = (const struct spdk_urma_rel_ep_desc *)rel_data;
	if (hdr->path_count == 0 || hdr->path_count > SPDK_URMA_MAX_REL_PATHS) {
		return -EPROTO;
	}
	fixed = sizeof(*hdr) + (size_t)hdr->path_count * sizeof(*p);
	if (rel_length < fixed) {
		return -EPROTO;
	}
	p = (const struct spdk_urma_rel_path_desc *)(rel_data + sizeof(*hdr));
	for (uint32_t i = 0; i < hdr->path_count; i++) {
		if (p[i].path_id == 0 || p[i].rjetty_length < sizeof(urma_rjetty_t) ||
		    p[i].rjetty_length > SPDK_URMA_MAX_RJETTY_SIZE ||
		    p[i].probe_length > SPDK_URMA_MAX_SEG_CTX_SIZE) {
			return -EPROTO;
		}
		rj += p[i].rjetty_length;
		pr += p[i].probe_length;
	}
	if (fixed + rj + pr != rel_length) {
		return -EPROTO;
	}
	cursor = rel_data + fixed;
	*ep = hdr;
	*paths = p;
	*rjetty_data = cursor;
	*probe_data = cursor + rj;
	*rjetty_length = rj;
	*probe_length = pr;
	return 0;
}

int
spdk_urma_rel_build_ep(uint64_t incarnation, uint32_t path_count,
		       const struct spdk_urma_rel_path_desc *paths,
		       const uint8_t *const *rjetty,
		       const uint8_t *const *probe,
		       uint8_t **out, size_t *out_length)
{
	size_t total, offset;
	uint8_t *buffer;
	struct spdk_urma_rel_ep_desc hdr = {};

	if (out == NULL || out_length == NULL || path_count == 0 ||
	    path_count > SPDK_URMA_MAX_REL_PATHS || paths == NULL || rjetty == NULL ||
	    probe == NULL || incarnation == 0) {
		return -EINVAL;
	}
	total = sizeof(hdr) + (size_t)path_count * sizeof(*paths);
	for (uint32_t i = 0; i < path_count; i++) {
		if (paths[i].path_id == 0 || paths[i].rjetty_length < sizeof(urma_rjetty_t) ||
		    paths[i].rjetty_length > SPDK_URMA_MAX_RJETTY_SIZE ||
		    paths[i].probe_length > SPDK_URMA_MAX_SEG_CTX_SIZE ||
		    (paths[i].rjetty_length && rjetty[i] == NULL) ||
		    (paths[i].probe_length && probe[i] == NULL)) {
			return -EINVAL;
		}
		total += paths[i].rjetty_length + paths[i].probe_length;
	}
	buffer = malloc(total);
	if (buffer == NULL) {
		return -ENOMEM;
	}
	hdr.incarnation = incarnation;
	hdr.path_count = path_count;
	memcpy(buffer, &hdr, sizeof(hdr));
	offset = sizeof(hdr);
	memcpy(buffer + offset, paths, (size_t)path_count * sizeof(*paths));
	offset += (size_t)path_count * sizeof(*paths);
	for (uint32_t i = 0; i < path_count; i++) {
		if (paths[i].rjetty_length) {
			memcpy(buffer + offset, rjetty[i], paths[i].rjetty_length);
			offset += paths[i].rjetty_length;
		}
	}
	for (uint32_t i = 0; i < path_count; i++) {
		if (paths[i].probe_length) {
			memcpy(buffer + offset, probe[i], paths[i].probe_length);
			offset += paths[i].probe_length;
		}
	}
	*out = buffer;
	*out_length = total;
	return 0;
}

int
spdk_urma_export_rjettys(struct spdk_urma_device *device, urma_jetty_t **jettys,
			 struct spdk_urma_endpoint_desc *desc, uint8_t **data)
{
	bool bonding = strncmp(device->dev_name, "bonding", 7) == 0;
	uint8_t *buffer = NULL;
	size_t used = 0;
	int rc = 0;

	*data = NULL;
	if (desc->jetty_count == 0 || desc->jetty_count > SPDK_URMA_MAX_JETTY_PER_EP) {
		return -EINVAL;
	}
	for (uint32_t i = 0; i < desc->jetty_count; i++) {
		urma_rjetty_t *rjetty = NULL;
		uint32_t length = 0;
		uint8_t *grown;
#ifndef SPDK_CONFIG_URMA_RJETTY
		urma_rjetty_t plain = {};

		if (bonding) {
			SPDK_ERRLOG("URMA bonding requires urma_get_rjetty/urma_put_rjetty; "
				    "rebuild with the matching UMDK SDK\n");
			rc = -ENOTSUP;
			break;
		}
		plain.jetty_id = jettys[i]->jetty_id;
		plain.trans_mode = device->opts.transport_mode;
		plain.type = URMA_JETTY;
		rjetty = &plain;
		length = sizeof(plain);
#else
		urma_status_t status = urma_get_rjetty(jettys[i], &rjetty, &length);

		if (status != URMA_SUCCESS || rjetty == NULL) {
			SPDK_ERRLOG("URMA export rjetty %u on %s failed status=%d\n", i,
				    device->dev_name, status);
			if (rjetty != NULL) {
				urma_put_rjetty(rjetty);
			}
			rc = -EIO;
			break;
		}
#endif
		if (length < sizeof(*rjetty) || length > SPDK_URMA_MAX_RJETTY_SIZE ||
		    (bonding && length == sizeof(*rjetty))) {
			SPDK_ERRLOG("URMA invalid rjetty length=%u on %s\n", length,
				    device->dev_name);
			rc = -EPROTO;
		} else {
			grown = realloc(buffer, used + length);
			if (grown == NULL) {
				rc = -ENOMEM;
			} else {
				urma_tp_type_t tp_type = device->opts.tp_type;

				buffer = grown;
				memcpy(buffer + used, rjetty, length);
				/* Match the selected CTP/RTP mode, as in the Mooncake TE
				 * path, but patch our own copy: urma_get_rjetty() returns a
				 * provider-owned descriptor that urma_put_rjetty() releases
				 * immediately after this block, and it may be const/shared.
				 * Concatenated blobs need not preserve the SDK's alignment,
				 * so patch by offset instead of casting to urma_rjetty_t *.
				 */
				memcpy(buffer + used + offsetof(urma_rjetty_t, tp_type),
				       &tp_type, sizeof(tp_type));
				desc->rjetty_lengths[i] = length;
				used += length;
			}
		}
#ifdef SPDK_CONFIG_URMA_RJETTY
		urma_put_rjetty(rjetty);
#endif
		if (rc != 0) {
			break;
		}
	}
	if (rc != 0) {
		free(buffer);
		return rc;
	}
	*data = buffer;
	return 0;
}

int
spdk_urma_import_rjetty(struct spdk_urma_device *device, const struct spdk_urma_endpoint_desc *desc,
			uint32_t index, const void *data, urma_target_jetty_t **target)
{
	urma_token_t token = {.token = SPDK_URMA_DEFAULT_TOKEN};
	urma_rjetty_t *rjetty;
	uint32_t length;
	int saved_errno, rc = 0;

	*target = NULL;
	if (index >= desc->jetty_count || index >= SPDK_URMA_MAX_JETTY_PER_EP || data == NULL) {
		return -EINVAL;
	}
#ifndef SPDK_CONFIG_URMA_RJETTY
	if (strncmp(device->dev_name, "bonding", 7) == 0) {
		return -ENOTSUP;
	}
#endif
	length = desc->rjetty_lengths[index];
	if (length < sizeof(*rjetty) || length > SPDK_URMA_MAX_RJETTY_SIZE ||
	    (strncmp(device->dev_name, "bonding", 7) == 0 && length == sizeof(*rjetty))) {
		return -EPROTO;
	}
	/* Concatenated blobs need not preserve the SDK's alignment. */
	rjetty = malloc(length);
	if (rjetty == NULL) {
		return -ENOMEM;
	}
	memcpy(rjetty, data, length);
	if (memcmp(&rjetty->jetty_id.eid, &desc->eid, sizeof(desc->eid)) != 0 ||
	    rjetty->jetty_id.id != desc->jetty_ids[index] ||
	    rjetty->trans_mode != device->opts.transport_mode ||
	    rjetty->tp_type != device->opts.tp_type || rjetty->type != URMA_JETTY) {
		free(rjetty);
		return -EPROTO;
	}
	errno = 0;
	*target = urma_import_jetty(device->context, rjetty, &token);
	saved_errno = errno;
	if (*target == NULL) {
		SPDK_ERRLOG("URMA import rjetty %u on %s failed errno=%d (%s), blob_length=%u\n",
			    index, device->dev_name, saved_errno,
			    saved_errno ? strerror(saved_errno) : "not set by provider", length);
		rc = -EIO;
	}
	free(rjetty);
	return rc;
}

/* SEND and RECV scheduling are independent: all in-flight capsules may reach
 * one jetty, and bondp may select any physical member of that jetty. Prepost
 * the negotiated window at each destination. Limit total posted memory to one
 * configured JFR depth per qpair, or one WR per destination for a shallow
 * multi-jetty endpoint. NVMe reserves one entry in its submission queue. */
uint32_t
spdk_urma_qpair_depth_limit(struct spdk_urma_device *device, urma_jetty_t **jettys,
			    uint32_t count, uint32_t jfr_depth, uint32_t *rx_width)
{
	uint32_t members = 1;

	if (device->opts.capsule_transport == SPDK_URMA_CAPSULE_TRANSPORT_TCP) {
		*rx_width = 0;
		return spdk_min((uint64_t)count * jfr_depth, (uint64_t)UINT32_MAX);
	}
	if (strncmp(device->dev_name, "bonding", 7) == 0) {
		for (uint32_t i = 0; i < count; i++) {
			bondp_query_port_in_t query = {.jetty = jettys[i]};
			bondp_query_port_out_t ports = {};
			urma_user_ctl_in_t in = {
				.opcode = BONDP_USER_CTL_QUERY_PORT,
				.addr = (uintptr_t)&query, .len = sizeof(query),
			};
			urma_user_ctl_out_t out = {.addr = (uintptr_t)&ports, .len = sizeof(ports)};

			if (urma_user_ctl(device->context, &in, &out) != URMA_SUCCESS ||
			    ports.enabled_count == 0 || ports.enabled_count > URMA_UBAGG_DEV_MAX_NUM ||
			    ports.active_count > ports.enabled_count) {
				/* An older provider may not export the member count. */
				members = URMA_UBAGG_DEV_MAX_NUM;
				break;
			}
			members = spdk_max(members, ports.enabled_count);
		}
	}
	*rx_width = members * count;
	if (*rx_width == 0 || jfr_depth < members) {
		return 0;
	}
	uint32_t credits = spdk_max(1u, jfr_depth / *rx_width);
	return credits == UINT32_MAX ? credits : credits + 1;
}

int
spdk_urma_validate_cmd(const struct spdk_urma_msg_hdr *hdr, const struct spdk_urma_capsule_cmd *cmd)
{
	if (hdr->magic != SPDK_URMA_WIRE_MAGIC ||
	    (hdr->version != SPDK_URMA_WIRE_VERSION &&
	     hdr->version != SPDK_URMA_WIRE_VERSION_RELIABLE) ||
	    hdr->type != SPDK_URMA_MSG_CAPSULE_CMD ||
	    (cmd->data.flags & ~SPDK_URMA_DATA_TRANSIENT) != 0 ||
	    cmd->seg_ctx_length > SPDK_URMA_MAX_SEG_CTX_SIZE ||
	    (cmd->seg_ctx_length != 0 && cmd->seg_ctx_length < sizeof(urma_seg_t)) ||
	    (cmd->data.length == 0 && cmd->seg_ctx_length != 0) ||
	    hdr->length != SPDK_URMA_CMD_BASE_SIZE + cmd->seg_ctx_length) {
		return -EPROTO;
	}
	return 0;
}

int
spdk_urma_import_segment(struct spdk_urma_device *device, const struct spdk_urma_data_desc *data,
			 const void *context, uint32_t context_length, urma_target_seg_t **target,
			 void **retained_context)
{
	urma_import_seg_flag_t flag = {};
	urma_token_t token = {.token = SPDK_URMA_DEFAULT_TOKEN};
	urma_seg_t *copy;
	bool bonding = strncmp(device->dev_name, "bonding", 7) == 0;
	uint32_t length = context_length ? context_length : sizeof(*copy);
	int saved_errno;

	*target = NULL;
	*retained_context = NULL;
	if (length < sizeof(*copy) || length > SPDK_URMA_MAX_SEG_CTX_SIZE ||
	    (context_length && context == NULL) || (bonding && context_length <= sizeof(*copy))) {
		return -EPROTO;
	}
	if (data->address < data->seg.ubva.va || data->length > data->seg.len ||
	    data->address - data->seg.ubva.va > data->seg.len - data->length) {
		return -EPROTO;
	}
	copy = malloc(length);
	if (copy == NULL) {
		return -ENOMEM;
	}
	memcpy(copy, context_length ? context : &data->seg, length);
	if (memcmp(&copy->ubva, &data->seg.ubva, sizeof(copy->ubva)) != 0 ||
	    copy->len != data->seg.len || copy->token_id != data->seg.token_id) {
		free(copy);
		return -EPROTO;
	}
	flag.bs.cacheable = URMA_NON_CACHEABLE;
	flag.bs.access = URMA_ACCESS_READ | URMA_ACCESS_WRITE;
	flag.bs.mapping = URMA_SEG_NOMAP;
	errno = 0;
	*target = urma_import_seg(device->context, copy, &token, 0, flag);
	saved_errno = errno;
	if (*target == NULL) {
		SPDK_ERRLOG("URMA segment import on %s failed errno=%d, context_length=%u\n",
			    device->dev_name, saved_errno, context_length);
		free(copy);
		return -EIO;
	}
	/* Match TE: retain the imported descriptor until unimport. */
	*retained_context = copy;
	return 0;
}

/* Same policy as Mooncake TE selectBondingChipIds(): electrical pairs the
 * remote chip with itself; optical uses the local and remote memory chips. */
void
spdk_urma_bonding_chip_ids(bool electrical, uint8_t local, uint8_t remote, uint32_t *src,
			   uint32_t *dst)
{
	*src = electrical ? remote : local;
	*dst = remote;
}

#ifdef SPDK_CONFIG_URMA_LOG_FUNC
/* liburma's urma_log() discards every message unless an output callback has
 * been registered; URMA_LOG_LEVEL only controls filtering.  The callback must
 * be installed BEFORE urma_init(), because provider drivers are opened during
 * init and inherit the sink via urma_register_log_func_to_providers().
 *
 * The sink is process-global and last-registration-wins.  In the master process
 * Mooncake TE may install its own sink; both write to streams captured by
 * kubectl logs, so either owner is usable.  We deliberately never unregister,
 * so driver logs emitted during teardown stay visible (same policy as TE). */
static pthread_once_t g_urma_log_once = PTHREAD_ONCE_INIT;

static bool
spdk_urma_log_redirect_enabled(void)
{
	const char *value = getenv("SPDK_URMA_LOG_REDIRECT");

	/* Share one switch with Mooncake TE, which lives in the same process. */
	if (value == NULL || value[0] == '\0') {
		value = getenv("MC_URMA_LOG_REDIRECT");
	}
	if (value == NULL || value[0] == '\0') {
		/* Default on: a provider ERROR line is the only way to locate an
		 * ENOENT from a seg/token ioctl.  Volume stays bounded by
		 * URMA_LOG_LEVEL and by SPDK's own log level. */
		return true;
	}
	return strcasecmp(value, "0") != 0 &&
	       strcasecmp(value, "off") != 0 &&
	       strcasecmp(value, "false") != 0 &&
	       strcasecmp(value, "no") != 0;
}

static void
spdk_urma_log_cb(int level, char *message)
{
	enum spdk_log_level spdk_level;
	const char *text = message != NULL ? message : "";
	size_t len = strlen(text);

	switch (level) {
	case 0:		/* EMERG */
	case 1:		/* ALERT */
	case 2:		/* CRIT */
	case 3:		/* ERR */
		spdk_level = SPDK_LOG_ERROR;
		break;
	case 4:		/* WARNING */
		spdk_level = SPDK_LOG_WARN;
		break;
	case 5:		/* NOTICE */
		spdk_level = SPDK_LOG_NOTICE;
		break;
	case 6:		/* INFO */
		spdk_level = SPDK_LOG_INFO;
		break;
	default:	/* DEBUG and unknown levels */
		spdk_level = SPDK_LOG_DEBUG;
		break;
	}

	/* liburma already prefixes the message with [URMA][file:func:line], so
	 * pass no SPDK file/line/func.  Pass the text as an argument, never as
	 * the format string: provider messages may contain '%'.  Trim liburma's
	 * trailing newline because spdk_log appends its own. */
	if (len > 0 && text[len - 1] == '\n') {
		spdk_log(spdk_level, NULL, -1, NULL, "%.*s", (int)(len - 1), text);
	} else {
		spdk_log(spdk_level, NULL, -1, NULL, "%s", text);
	}
}

static void
spdk_urma_log_register(void)
{
	urma_status_t status;

	if (!spdk_urma_log_redirect_enabled()) {
		SPDK_NOTICELOG("URMA provider log redirect disabled "
			       "(SPDK_URMA_LOG_REDIRECT=0)\n");
		return;
	}

	status = urma_register_log_func(spdk_urma_log_cb);
	if (status != URMA_SUCCESS) {
		SPDK_WARNLOG("URMA provider log redirect registration failed, ret=%d\n",
			     (int)status);
		return;
	}
	SPDK_NOTICELOG("URMA provider log redirect registered "
		       "(SPDK_URMA_LOG_REDIRECT / MC_URMA_LOG_REDIRECT)\n");
}

void
spdk_urma_log_redirect_init(void)
{
	pthread_once(&g_urma_log_once, spdk_urma_log_register);
}
#endif /* SPDK_CONFIG_URMA_LOG_FUNC */

static bool
spdk_urma_accel_memory_enabled(void)
{
#if defined(SPDK_CONFIG_URMA_PEERMEM) || defined(SPDK_CONFIG_URMA_DMABUF)
	return true;
#else
	return false;
#endif
}

static int spdk_urma_runtime_get(void)
{
	int rc = 0;

#ifdef SPDK_CONFIG_URMA_LOG_FUNC
	spdk_urma_log_redirect_init();
#endif
	pthread_mutex_lock(&g_runtime_mutex);
	if (g_runtime_refs == 0) {
		urma_status_t status = urma_init(NULL);
		if (status != URMA_SUCCESS && status != URMA_EEXIST) {
			rc = -EIO;
		} else {
			g_runtime_owned = status == URMA_SUCCESS;
		}
	}
	if (rc == 0) {
		g_runtime_refs++;
	}
	pthread_mutex_unlock(&g_runtime_mutex);
	return rc;
}

static void
spdk_urma_runtime_put(void)
{
	pthread_mutex_lock(&g_runtime_mutex);
	assert(g_runtime_refs > 0);
	if (--g_runtime_refs == 0 && g_runtime_owned) {
		urma_uninit();
		g_runtime_owned = false;
	}
	pthread_mutex_unlock(&g_runtime_mutex);
}

static urma_transport_mode_t
spdk_urma_parse_mode(const char *value)
{
	if (value != NULL && strcasecmp(value, "RC") == 0) {
		return URMA_TM_RC;
	}
	if (value != NULL && strcasecmp(value, "UM") == 0) {
		return URMA_TM_UM;
	}
	return URMA_TM_RM;
}

static uint32_t
spdk_urma_env_u32(const char *name, uint32_t default_value)
{
	const char *value = getenv(name);
	char *end = NULL;
	unsigned long parsed;

	if (value == NULL || value[0] == '\0') {
		return default_value;
	}
	errno = 0;
	parsed = strtoul(value, &end, 10);
	if (errno != 0 || end == value || *end != '\0' || parsed > UINT32_MAX) {
		SPDK_WARNLOG("Ignoring invalid %s=%s\n", name, value);
		return default_value;
	}
	return (uint32_t)parsed;
}

static int32_t
spdk_urma_env_i32(const char *name, int32_t default_value)
{
	const char *value = getenv(name);
	char *end = NULL;
	long parsed;

	if (value == NULL || value[0] == '\0') {
		return default_value;
	}
	errno = 0;
	parsed = strtol(value, &end, 10);
	if (errno != 0 || end == value || *end != '\0' || parsed < INT32_MIN || parsed > INT32_MAX) {
		SPDK_WARNLOG("Ignoring invalid %s=%s\n", name, value);
		return default_value;
	}
	return (int32_t)parsed;
}

static bool
spdk_urma_env_bool(const char *name, bool default_value)
{
	const char *value = getenv(name);

	if (value == NULL || value[0] == '\0') {
		return default_value;
	}
	if (strcasecmp(value, "1") == 0 || strcasecmp(value, "true") == 0 ||
	    strcasecmp(value, "on") == 0) {
		return true;
	}
	if (strcasecmp(value, "0") == 0 || strcasecmp(value, "false") == 0 ||
	    strcasecmp(value, "off") == 0) {
		return false;
	}
	SPDK_WARNLOG("Ignoring invalid %s=%s\n", name, value);
	return default_value;
}

void
spdk_urma_opts_init(struct spdk_urma_transport_opts *opts)
{
	const char *value;

	memset(opts, 0, sizeof(*opts));
	opts->active_port = -1;
	value = getenv("SPDK_URMA_TRANS_MODE");
	opts->transport_mode = spdk_urma_parse_mode(value);
	opts->eid_index = spdk_urma_env_u32("SPDK_URMA_EID_INDEX", 0);
	opts->send_jfc_count = spdk_urma_env_u32("SPDK_URMA_SEND_JFC_COUNT",
			      spdk_urma_env_u32("SPDK_URMA_JFC_COUNT", SPDK_URMA_DEFAULT_JFC_COUNT));
	opts->recv_jfc_count = spdk_urma_env_u32("SPDK_URMA_RECV_JFC_COUNT",
			      spdk_urma_env_u32("SPDK_URMA_JFC_COUNT", SPDK_URMA_DEFAULT_JFC_COUNT));
	opts->jfc_depth = spdk_urma_env_u32("SPDK_URMA_JFC_DEPTH", SPDK_URMA_DEFAULT_JFC_DEPTH);
	opts->num_jetty_per_ep = spdk_urma_env_u32("SPDK_URMA_NUM_JETTY_PER_EP",
				spdk_urma_env_u32("SPDK_URMA_JETTY_COUNT",
						  SPDK_URMA_DEFAULT_JETTY_COUNT));
	opts->jetty_depth = spdk_urma_env_u32("SPDK_URMA_JETTY_DEPTH",
			    SPDK_URMA_DEFAULT_JETTY_DEPTH);
	opts->max_io_size = spdk_urma_env_u32("SPDK_URMA_MAX_IO_SIZE", 131072);
	opts->priority = spdk_urma_env_i32("SPDK_URMA_JETTY_PRIORITY", -1);
	opts->tp_type = URMA_CTP;
	value = getenv("SPDK_URMA_TP_TYPE");
	if (value != NULL && strcasecmp(value, "rtp") == 0) {
		opts->tp_type = URMA_RTP;
	} else if (value != NULL && value[0] != '\0' && strcasecmp(value, "ctp") != 0) {
		SPDK_WARNLOG("Ignoring invalid SPDK_URMA_TP_TYPE=%s (expected ctp or rtp)\n", value);
	}
	opts->capsule_transport = SPDK_URMA_CAPSULE_TRANSPORT_TCP;
	value = getenv("SPDK_URMA_CAPSULE_TRANSPORT");
	if (value != NULL && value[0] != '\0' &&
	    spdk_urma_parse_capsule_transport(value, &opts->capsule_transport) != 0) {
		SPDK_WARNLOG("Ignoring invalid SPDK_URMA_CAPSULE_TRANSPORT=%s\n", value);
		opts->capsule_transport = SPDK_URMA_CAPSULE_TRANSPORT_TCP;
	}
	opts->bonding_balance = spdk_urma_env_bool("SPDK_URMA_BONDING_BALANCE", false);
	opts->bonding_multipath = spdk_urma_env_bool("SPDK_URMA_BONDING_MULTIPATH_ENABLE", false);
	opts->numa_affinity = spdk_urma_env_bool("SPDK_URMA_NUMA_AFFINITY_ENABLE", false);
	opts->electrical_network =
	    spdk_urma_env_bool("SPDK_URMA_ELECTRICAL_NETWORK_ENABLE",
			       spdk_urma_env_bool("MC_UB_ELECTRICAL_NETWORK_ENABLE", false));

	value = getenv("SPDK_URMA_ACTIVE_PORT");
	if (value != NULL && value[0] != '\0') {
		char *end = NULL;
		long port = strtol(value, &end, 10);
		if (end != value && *end == '\0' && port >= 0 && port < MAX_PORT_CNT) {
			opts->active_port = (int32_t)port;
		}
	}
	value = getenv("SPDK_URMA_DEV_NAME");
	if (value != NULL) {
		snprintf(opts->dev_name, sizeof(opts->dev_name), "%s", value);
	}
	opts->reliability_enable = spdk_urma_env_bool("SPDK_URMA_RELIABILITY_ENABLE", false);
	opts->reliability_send_jettys = spdk_urma_env_u32("SPDK_URMA_RELIABILITY_SEND_JETTYS",
				      SPDK_URMA_REL_DEFAULT_SEND_JETTYS);
	opts->reliability_probe = spdk_urma_env_bool("SPDK_URMA_RELIABILITY_PROBE", true);
	opts->reliability_send_timeout_ms = spdk_urma_env_u32(
					   "SPDK_URMA_RELIABILITY_SEND_TIMEOUT_MS", 5000);
	opts->reliability_path_count = 1;
	value = getenv("SPDK_URMA_RELIABILITY_DEVS");
	if (value != NULL && value[0] != '\0') {
		const char *start = value;
		uint32_t count = 0;

		while (*start != '\0' && count < SPDK_URMA_MAX_REL_PATHS) {
			const char *end = strchr(start, ',');
			size_t len = end ? (size_t)(end - start) : strlen(start);

			if (len > 0 && len < URMA_MAX_NAME) {
				memcpy(opts->reliability_dev_names[count], start, len);
				opts->reliability_dev_names[count][len] = '\0';
				count++;
			}
			if (end == NULL) {
				break;
			}
			start = end + 1;
		}
		if (count > 0) {
			opts->reliability_path_count = count;
		}
	}
	if (opts->reliability_enable) {
		if (opts->transport_mode != URMA_TM_RM ||
		    opts->capsule_transport != SPDK_URMA_CAPSULE_TRANSPORT_TCP ||
		    opts->numa_affinity || opts->reliability_path_count != 1 ||
		    opts->reliability_send_jettys == 0) {
			SPDK_ERRLOG("URMA reliability requires RM, TCP capsule, no NUMA affinity, "
				    "one rail and a non-zero send pool in v5\n");
			opts->reliability_enable = false;
		}
	}
}

int
spdk_urma_parse_capsule_transport(const char *value,
				   enum spdk_urma_capsule_transport *transport)
{
	if (value == NULL || transport == NULL) {
		return -EINVAL;
	}
	if (strcasecmp(value, "tcp") == 0) {
		*transport = SPDK_URMA_CAPSULE_TRANSPORT_TCP;
		return 0;
	}
	if (strcasecmp(value, "urma") == 0) {
		*transport = SPDK_URMA_CAPSULE_TRANSPORT_URMA;
		return 0;
	}
	return -EINVAL;
}

const char *
spdk_urma_capsule_transport_name(enum spdk_urma_capsule_transport transport)
{
	switch (transport) {
	case SPDK_URMA_CAPSULE_TRANSPORT_TCP:
		return "tcp";
	case SPDK_URMA_CAPSULE_TRANSPORT_URMA:
		return "urma";
	default:
		return "unknown";
	}
}

int
spdk_nvme_urma_register_memory_provider(const struct spdk_nvme_urma_memory_provider *provider)
{
	int rc = 0;

	if (provider == NULL || provider->name == NULL || provider->pin == NULL ||
	    provider->unpin == NULL || provider->type <= SPDK_NVME_URMA_MEM_HOST ||
	    provider->type >= SPDK_URMA_PROVIDER_COUNT) {
		return -EINVAL;
	}
	if (!spdk_urma_accel_memory_enabled()) {
		return -ENOTSUP;
	}
#ifndef SPDK_CONFIG_URMA_PEERMEM
	if (provider->export_dmabuf == NULL) {
		return -ENOTSUP;
	}
#endif
	pthread_mutex_lock(&g_provider_mutex);
	if (g_providers[provider->type] != NULL) {
		rc = -EEXIST;
	} else {
		g_providers[provider->type] = provider;
	}
	pthread_mutex_unlock(&g_provider_mutex);
	return rc;
}

int
spdk_nvme_urma_unregister_memory_provider(enum spdk_nvme_urma_memory_type type)
{
	int rc = 0;

	if (type <= SPDK_NVME_URMA_MEM_HOST || type >= SPDK_URMA_PROVIDER_COUNT) {
		return -EINVAL;
	}
	if (!spdk_urma_accel_memory_enabled()) {
		return -ENOTSUP;
	}
	pthread_mutex_lock(&g_provider_mutex);
	if (g_provider_refs[type] != 0) {
		rc = -EBUSY;
	} else {
		g_providers[type] = NULL;
	}
	pthread_mutex_unlock(&g_provider_mutex);
	return rc;
}

/* Modified By Yida(v7): 整池注册表 —— 由 initiator 预注册缓冲或 target iobuf
 * 整池注册填充；I/O 提交路径用 find() 采纳覆盖本 I/O 缓冲的 region，跳过
 * per-I/O register，capsule 携带全区 seg，对端可整池 import 一次。
 * 按共享 urma_context 键控；使用动态表避免 target iobuf chunk 数超过固定槽位。 */

struct nvme_urma_region_entry {
	void *context;
	uintptr_t start;
	uintptr_t end;   /* start + length */
	struct spdk_nvme_urma_memory_region *region;
	TAILQ_ENTRY(nvme_urma_region_entry) link;
};

static TAILQ_HEAD(, nvme_urma_region_entry) g_region_registry =
	TAILQ_HEAD_INITIALIZER(g_region_registry);
static pthread_mutex_t g_region_registry_mutex = PTHREAD_MUTEX_INITIALIZER;
/* Serialize shared acquisition through the final provider ungrant.
 * Lock order is registration -> registry. Direct registrations remain private. */
static pthread_mutex_t g_registration_mutex = PTHREAD_MUTEX_INITIALIZER;
static TAILQ_HEAD(, spdk_nvme_urma_memory_region) g_io_regions =
	TAILQ_HEAD_INITIALIZER(g_io_regions);

int
spdk_nvme_urma_region_registry_add(void *urma_context, void *addr, size_t length,
			      struct spdk_nvme_urma_memory_region *region)
{
	struct nvme_urma_region_entry *e;
	uintptr_t start = (uintptr_t)addr;

	if (urma_context == NULL || addr == NULL || length == 0 || region == NULL ||
	    length > UINTPTR_MAX - start) {
		return -EINVAL;
	}
	e = calloc(1, sizeof(*e));

	if (e == NULL) {
		SPDK_ERRLOG("Unable to add URMA memory region to registry\n");
		return -ENOMEM;
	}
	e->context = urma_context;
	e->start = start;
	e->end = start + length;
	e->region = region;
	pthread_mutex_lock(&g_region_registry_mutex);
	TAILQ_INSERT_TAIL(&g_region_registry, e, link);
	pthread_mutex_unlock(&g_region_registry_mutex);
	return 0;
}

void
spdk_nvme_urma_region_registry_remove(struct spdk_nvme_urma_memory_region *region)
{
	struct nvme_urma_region_entry *e, *tmp;

	if (region == NULL) {
		return;
	}
	pthread_mutex_lock(&g_region_registry_mutex);
	TAILQ_FOREACH_SAFE(e, &g_region_registry, link, tmp) {
		if (e->region == region) {
			TAILQ_REMOVE(&g_region_registry, e, link);
			free(e);
		}
	}
	pthread_mutex_unlock(&g_region_registry_mutex);
}

struct spdk_nvme_urma_memory_region *
spdk_nvme_urma_region_registry_find(void *urma_context, uint64_t addr, size_t length)
{
	struct spdk_nvme_urma_memory_region *found = NULL;
	struct nvme_urma_region_entry *e;

	if (length > UINT64_MAX - addr) {
		return NULL;
	}
	pthread_mutex_lock(&g_region_registry_mutex);
	TAILQ_FOREACH(e, &g_region_registry, link) {
		if (e->context == urma_context &&
		    addr >= e->start && addr + length <= e->end) {
			found = e->region;
			break;
		}
	}
	pthread_mutex_unlock(&g_region_registry_mutex);
	return found;
}

int
spdk_nvme_urma_register_memory(void *urma_context, void *addr, size_t length,
				  enum spdk_nvme_urma_memory_type type,
				  struct spdk_nvme_urma_memory_region **region_out)
{
	struct spdk_nvme_urma_memory_region *region;
	urma_seg_cfg_t cfg = {};
	int rc;

	if (urma_context == NULL || addr == NULL || length == 0 || region_out == NULL ||
	    type >= SPDK_URMA_PROVIDER_COUNT) {
		return -EINVAL;
	}
	*region_out = NULL;
	if (type != SPDK_NVME_URMA_MEM_HOST && !spdk_urma_accel_memory_enabled()) {
		return -ENOTSUP;
	}
	region = calloc(1, sizeof(*region));
	if (region == NULL) {
		return -ENOMEM;
	}
	region->addr = addr;
	region->length = length;
	region->type = type;
	region->dmabuf_fd = -1;
	if (type == SPDK_NVME_URMA_MEM_HOST) {
		SPDK_URMA_STAT_INC(host_registrations);
	} else {
		SPDK_URMA_STAT_INC(accelerator_registrations);
	}

	if (type != SPDK_NVME_URMA_MEM_HOST) {
		pthread_mutex_lock(&g_provider_mutex);
		region->provider = g_providers[type];
		if (region->provider != NULL) {
			g_provider_refs[type]++;
		}
		pthread_mutex_unlock(&g_provider_mutex);
		if (region->provider == NULL) {
			SPDK_URMA_STAT_INC(registration_failures);
			free(region);
			return -ENOTSUP;
		}
		rc = region->provider->pin(region->provider->provider_ctx, addr, length,
					   &region->pin_handle);
		if (rc != 0) {
			SPDK_URMA_STAT_INC(registration_failures);
			goto fail_provider;
		}
	}

	cfg.va = (uint64_t)addr;
	/* Modified by Yin: grant 长度向上取整到 4K，UMMU Table mode 页粒度 */
	cfg.len = SPDK_ALIGN_CEIL(length, (size_t)4096);
	cfg.token_value.token = SPDK_URMA_DEFAULT_TOKEN;
	cfg.flag.bs.token_policy = URMA_TOKEN_NONE;
	cfg.flag.bs.cacheable = URMA_NON_CACHEABLE;
	cfg.flag.bs.access = URMA_ACCESS_READ | URMA_ACCESS_WRITE;
#ifdef SPDK_CONFIG_URMA_PEERMEM
	cfg.is_gpu_seg = type == SPDK_NVME_URMA_MEM_HOST ? 0 : 1;
#endif

#ifdef SPDK_CONFIG_URMA_DMABUF
	if (region->provider != NULL && region->provider->export_dmabuf != NULL) {
		uint64_t offset = 0;
		rc = region->provider->export_dmabuf(region->provider->provider_ctx,
					     region->pin_handle, &region->dmabuf_fd, &offset);
		if (rc == 0) {
			errno = 0;
			region->target_seg = urma_register_seg_dmabuf(urma_context, &cfg,
								       region->dmabuf_fd, offset);
			if (region->target_seg != NULL) {
				SPDK_URMA_STAT_INC(dmabuf_registrations);
			} else {
				rc = errno != 0 ? -errno : -EIO;
			}
		}
#ifndef SPDK_CONFIG_URMA_PEERMEM
		if (rc != 0) {
			goto fail_pin;
		}
#endif
	}
#endif
	if (region->target_seg == NULL) {
#ifndef SPDK_CONFIG_URMA_PEERMEM
		if (type != SPDK_NVME_URMA_MEM_HOST) {
			rc = -ENOTSUP;
			goto fail_pin;
		}
#endif
		/* Modified By Yida (v3): UMMU Table mode 要求注册区间从 4K 对齐的
		 * base 起始并覆盖完整页。应用 buffer 可能位于子页偏移（Mooncake
		 * ClientBufferAllocator 仅保证 64B 对齐，torch tensor 是 caching
		 * allocator 大块显存的子区间），因此对常规/peer-memory 注册路径把
		 * base 向下对齐到 4K、grant 长度向上扩展覆盖 (offset + length) 的
		 * 完整页区间。wire capsule 仍携带原始 I/O 地址（nvme_urma.c 的
		 * capsule.data.address），远端访问的 [addr, addr+length) 完整落在
		 * 注册区间内即可。
		 * 注意：dma-buf 路径不走此对齐——cfg.va 与 export_dmabuf 返回的
		 * offset 一一对应，移位 base 会错位映射，故保持 v2 行为（精确 va）。 */
		uintptr_t base = SPDK_ALIGN_FLOOR((uintptr_t)addr, (uintptr_t)4096);
		cfg.va = (uint64_t)base;
		cfg.len = SPDK_ALIGN_CEIL(((uintptr_t)addr - base) + length,
					  (size_t)4096);
		/* Do not attribute a provider failure without errno to a previous
		 * syscall (for example ENOENT from device discovery). */
		errno = 0;
		uint64_t register_start = spdk_urma_memory_now_ns();

		region->target_seg = urma_register_seg(urma_context, &cfg);
		URMA_HOST_STAT_ADD(provider_registers, 1);
		URMA_HOST_STAT_ADD(provider_register_ns,
				   spdk_urma_memory_now_ns() - register_start);
		if (region->target_seg != NULL && type != SPDK_NVME_URMA_MEM_HOST) {
			SPDK_URMA_STAT_INC(peer_memory_registrations);
		}
	}
	if (region->target_seg == NULL) {
		int saved_errno = errno;

		rc = saved_errno != 0 ? -saved_errno : -EIO;
		SPDK_ERRLOG("URMA_DIAG role=memory stage=register_failed context=%p "
			    "addr=%p length=%zu grant_addr=0x%" PRIx64 " grant_length=%" PRIu64
			    " mem_type=%d provider_errno=%d rc=%d\n",
			    urma_context, addr, length, (uint64_t)cfg.va, (uint64_t)cfg.len,
			    type, saved_errno, rc);
		goto fail_pin;
	}
#ifdef SPDK_CONFIG_URMA_SEG_CTX
	/* Snapshot once per registration, including whole-pool registrations.
	 * Export failure affects publishing this region, not local SEND/RECV use. */
	urma_seg_t *context = NULL;
	uint32_t context_length = 0;
	urma_status_t status = urma_get_seg_ctx(region->target_seg, &context, &context_length);

	if (status != URMA_SUCCESS || context == NULL) {
		region->seg_ctx_error = -EIO;
	} else if (context_length < sizeof(*context) ||
		   context_length > SPDK_URMA_MAX_SEG_CTX_SIZE) {
		region->seg_ctx_error = -EMSGSIZE;
	} else {
		region->seg_ctx = malloc(context_length);
		if (region->seg_ctx == NULL) {
			region->seg_ctx_error = -ENOMEM;
		} else {
			memcpy(region->seg_ctx, context, context_length);
			region->seg_ctx_length = context_length;
		}
	}
	if (context != NULL) {
		urma_put_seg_ctx(context);
	}
#endif
	*region_out = region;
	return 0;

fail_pin:
	SPDK_URMA_STAT_INC(registration_failures);
	if (region->provider != NULL && region->pin_handle != NULL) {
		region->provider->unpin(region->provider->provider_ctx, region->pin_handle);
	}
	/* Modified by Yin: 失败路径补 close 释放 dma-buf fd，防泄漏 */
	if (region->dmabuf_fd >= 0) {
		close(region->dmabuf_fd);
		region->dmabuf_fd = -1;
	}
fail_provider:
	if (region->provider != NULL) {
		pthread_mutex_lock(&g_provider_mutex);
		g_provider_refs[type]--;
		pthread_mutex_unlock(&g_provider_mutex);
	}
	free(region);
	return rc;
}

static void
spdk_urma_memory_region_destroy(struct spdk_nvme_urma_memory_region *region)
{
	uint64_t cleanup_start;

	/* Modified By Yida(v7): 整池 region 注销时同步移出注册表，防悬垂采纳 */
	spdk_nvme_urma_region_registry_remove(region);
	if (region->target_seg != NULL) {
		uint64_t start = spdk_urma_memory_now_ns();

		urma_unregister_seg(region->target_seg);
		URMA_HOST_STAT_ADD(provider_unregisters, 1);
		URMA_HOST_STAT_ADD(provider_unregister_ns, spdk_urma_memory_now_ns() - start);
	}
	cleanup_start = spdk_urma_memory_now_ns();
	/* Modified by Yin: 注销路径补 close 释放 dma-buf fd，防每 I/O 泄漏 */
	if (region->dmabuf_fd >= 0) {
		close(region->dmabuf_fd);
		region->dmabuf_fd = -1;
	}
	if (region->provider != NULL) {
		region->provider->unpin(region->provider->provider_ctx, region->pin_handle);
		pthread_mutex_lock(&g_provider_mutex);
		g_provider_refs[region->type]--;
		pthread_mutex_unlock(&g_provider_mutex);
	}
	free(region->seg_ctx);
	free(region);
	URMA_HOST_STAT_ADD(region_cleanup_ns, spdk_urma_memory_now_ns() - cleanup_start);
}

int
spdk_urma_register_memory_pool(void *urma_context, void *addr, size_t length,
			       enum spdk_nvme_urma_memory_type type,
			       struct spdk_nvme_urma_memory_region **region_out)
{
	struct spdk_nvme_urma_memory_region *region;
	struct nvme_urma_region_entry *entry;
	uintptr_t start = (uintptr_t)addr;
	int rc;

	if (region_out == NULL) {
		return -EINVAL;
	}
	*region_out = NULL;
	if (urma_context == NULL || addr == NULL || length == 0 ||
	    length > UINTPTR_MAX - start || (unsigned)type >= SPDK_URMA_PROVIDER_COUNT) {
		return -EINVAL;
	}
	pthread_mutex_lock(&g_registration_mutex);
	pthread_mutex_lock(&g_region_registry_mutex);
	TAILQ_FOREACH(entry, &g_region_registry, link) {
		region = entry->region;
		/* Exact application range and memory kind preserve the returned
		 * handle's get_addr/get_length and provider-pinning semantics.
		 * Registry find() is a borrowed I/O lookup, not an ownership acquire. */
		if (entry->context == urma_context && entry->start == start &&
		    entry->end == start + length && region->shared_pool && region->type == type) {
			if (region->owner_refs == UINT32_MAX) {
				rc = -EOVERFLOW;
			} else {
				region->owner_refs++;
				*region_out = region;
				rc = 0;
			}
			pthread_mutex_unlock(&g_region_registry_mutex);
			pthread_mutex_unlock(&g_registration_mutex);
			return rc;
		}
	}
	pthread_mutex_unlock(&g_region_registry_mutex);

	rc = spdk_nvme_urma_register_memory(urma_context, addr, length, type, &region);
	if (rc == 0) {
		region->shared_pool = true;
		region->owner_refs = 1;
		rc = spdk_nvme_urma_region_registry_add(urma_context, addr, length, region);
		if (rc == 0) {
			*region_out = region;
		} else {
			spdk_urma_memory_region_destroy(region);
		}
	}
	pthread_mutex_unlock(&g_registration_mutex);
	return rc;
}

void
spdk_nvme_urma_unregister_memory(struct spdk_nvme_urma_memory_region *region)
{
	uint64_t start, locked;

	if (region == NULL) {
		return;
	}
	if (!region->shared_pool && !region->shared_io) {
		spdk_urma_memory_region_destroy(region);
		return;
	}
	start = spdk_urma_memory_now_ns();
	pthread_mutex_lock(&g_registration_mutex);
	locked = spdk_urma_memory_now_ns();
	URMA_HOST_STAT_ADD(release_lock_wait_ns, locked - start);
	assert(region->owner_refs > 0);
	if (--region->owner_refs == 0) {
		/* Keep the lock through ungrant: a concurrent acquire must not
		 * register the same range while the previous grant is still live. */
		if (region->shared_io) {
			TAILQ_REMOVE(&g_io_regions, region, io_link);
		}
		spdk_urma_memory_region_destroy(region);
	}
	URMA_HOST_STAT_ADD(release_lock_hold_ns, spdk_urma_memory_now_ns() - locked);
	pthread_mutex_unlock(&g_registration_mutex);
}

static bool
spdk_urma_host_staging_env(const char *name, uint32_t fallback, uint32_t *value)
{
	const char *text = getenv(name);
	char *end;
	unsigned long long parsed;

	if (text == NULL) {
		*value = fallback;
		return true;
	}
	if (*text < '0' || *text > '9') {
		return false;
	}
	errno = 0;
	parsed = strtoull(text, &end, 10);
	if (errno != 0 || *end != '\0' || parsed > UINT32_MAX) {
		return false;
	}
	*value = (uint32_t)parsed;
	return true;
}

int
spdk_urma_host_staging_acquire(struct spdk_urma_device *device, size_t length,
		struct spdk_urma_host_staging_slot **slot, void **addr,
		struct spdk_nvme_urma_memory_region **region)
{
	struct spdk_urma_host_staging_pool *pool;
	uint64_t start = spdk_urma_memory_now_ns(), locked;
	int rc = -ENOTSUP;

	if (device == NULL || device->context == NULL || slot == NULL || addr == NULL ||
	    region == NULL || length == 0) {
		return -EINVAL;
	}
	*slot = NULL;
	*addr = NULL;
	*region = NULL;
	URMA_HOST_STAT_ADD(staging_acquires, 1);
	pthread_mutex_lock(&g_host_staging_mutex);
	locked = spdk_urma_memory_now_ns();
	URMA_HOST_STAT_ADD(staging_lock_wait_ns, locked - start);
	if (strncmp(device->dev_name, "bonding", 7) != 0) {
		goto out;
	}
	if (!device->host_staging_configured) {
		uint32_t count = 0, bytes = 0;

		device->host_staging_configured = true;
		if (!spdk_urma_host_staging_env("SPDK_URMA_HOST_STAGING_SLOTS",
					      SPDK_URMA_HOST_STAGING_DEFAULT_SLOTS, &count) ||
		    !spdk_urma_host_staging_env("SPDK_URMA_HOST_STAGING_SLOT_BYTES",
					      SPDK_URMA_HOST_STAGING_DEFAULT_BYTES, &bytes) ||
		    count > 4096 || bytes < 4096 || bytes > (8u << 20) ||
		    (bytes & (bytes - 1)) != 0 || (uint64_t)count * bytes > (256u << 20)) {
			SPDK_ERRLOG("Invalid URMA HOST staging configuration; "
				    "using transient registrations\n");
			count = 0;
		}
		device->host_staging_slots = count;
		device->host_staging_slot_bytes = bytes;
	}
	if (device->host_staging_slots == 0 || length == 0 ||
	    length > (size_t)device->host_staging_slots * device->host_staging_slot_bytes) {
		goto out;
	}
	pool = device->host_staging;
	if (pool == NULL) {
		pool = calloc(1, sizeof(*pool) + device->host_staging_slots * sizeof(*pool->slots));
		if (pool == NULL) {
			rc = -ENOMEM;
			goto out;
		}
		pool->count = device->host_staging_slots;
		pool->slot_bytes = device->host_staging_slot_bytes;
		pool->buffer = spdk_urma_alloc_capsule_slots(pool->count, pool->slot_bytes);
		if (pool->buffer == NULL) {
			free(pool);
			rc = -ENOMEM;
			goto out;
		}
		rc = spdk_nvme_urma_register_memory(device->context, pool->buffer,
				(size_t)pool->count * pool->slot_bytes,
				SPDK_NVME_URMA_MEM_HOST, &pool->region);
		if (rc != 0) {
			free(pool->buffer);
			free(pool);
			goto out;
		}
		device->host_staging = pool;
		URMA_HOST_STAT_ADD(staging_registers, 1);
		/* Retain ownership even after export failure: final teardown must
		 * check ungrant success before these registered pages can be freed. */
		if (pool->region->seg_ctx_error != 0) {
			rc = pool->region->seg_ctx_error;
			pool->unusable = true;
			goto out;
		}
		for (uint32_t i = 0; i < pool->count; i++) {
			pool->slots[i].pool = pool;
			pool->slots[i].addr = (char *)pool->buffer + (size_t)i * pool->slot_bytes;
		}
	}
	if (pool->unusable) {
		rc = -ENOTSUP;
		goto out;
	}
	rc = -EAGAIN;
	uint32_t needed = 1 + (length - 1) / pool->slot_bytes;
	if (needed > pool->count - pool->used) {
		goto out;
	}
	/* Larger requests must find a contiguous interval within the allocation.
	 * Scan in address order so a free run spanning the cursor is usable. */
	uint32_t index = needed == 1 ? pool->next : 0;
	uint32_t run = 0;
	for (uint32_t scanned = 0; scanned < pool->count; scanned++) {
		run = pool->slots[index].span == 0 ? run + 1 : 0;
		if (run == needed) {
			break;
		}
		if (++index == pool->count) {
			index = 0;
		}
	}
	if (run != needed) {
		goto out;
	}

	struct spdk_urma_host_staging_slot *first = &pool->slots[index + 1 - run];
	for (uint32_t i = 0; i < run; i++) {
		first[i].span = run - i;
	}
	pool->used += run;
	pool->next = (index + 1) % pool->count;
	*slot = first;
	*addr = first->addr;
	*region = pool->region;
	URMA_HOST_STAT_ADD(staging_hits, 1);
	rc = 0;

out:
	if (rc != 0) {
		URMA_HOST_STAT_ADD(staging_fallbacks, 1);
	}
	URMA_HOST_STAT_ADD(staging_lock_hold_ns, spdk_urma_memory_now_ns() - locked);
	pthread_mutex_unlock(&g_host_staging_mutex);
	return rc;
}

void
spdk_urma_host_staging_release(struct spdk_urma_host_staging_slot *slot)
{
	uint64_t start = spdk_urma_memory_now_ns(), locked;

	pthread_mutex_lock(&g_host_staging_mutex);
	locked = spdk_urma_memory_now_ns();
	URMA_HOST_STAT_ADD(staging_lock_wait_ns, locked - start);
	uint32_t count = slot->span;
	assert(count != 0 && slot->pool->used >= count);
	for (uint32_t i = 0; i < count; i++) {
		slot[i].span = 0;
	}
	slot->pool->used -= count;
	URMA_HOST_STAT_ADD(staging_releases, 1);
	URMA_HOST_STAT_ADD(staging_lock_hold_ns, spdk_urma_memory_now_ns() - locked);
	pthread_mutex_unlock(&g_host_staging_mutex);
}

bool
spdk_urma_host_staging_fini(struct spdk_urma_device *device)
{
	struct spdk_urma_host_staging_pool *pool;
	uint64_t start;
	urma_status_t status;

	pthread_mutex_lock(&g_host_staging_mutex);
	pool = device->host_staging;
	if (pool != NULL) {
		if (pool->used != 0) {
			pthread_mutex_unlock(&g_host_staging_mutex);
			return false;
		}
		start = spdk_urma_memory_now_ns();
		status = urma_unregister_seg(pool->region->target_seg);
		URMA_HOST_STAT_ADD(provider_unregisters, 1);
		URMA_HOST_STAT_ADD(provider_unregister_ns, spdk_urma_memory_now_ns() - start);
		if (status != URMA_SUCCESS) {
			pool->unusable = true;
			pthread_mutex_unlock(&g_host_staging_mutex);
			return false;
		}
		pool->region->target_seg = NULL;
		spdk_nvme_urma_unregister_memory(pool->region);
		free(pool->buffer);
		free(pool);
		device->host_staging = NULL;
		URMA_HOST_STAT_ADD(staging_unregisters, 1);
	}
	device->host_staging_configured = false;
	pthread_mutex_unlock(&g_host_staging_mutex);
	return true;
}

int
spdk_urma_acquire_host_memory(void *urma_context, void *addr, size_t length,
				  struct spdk_nvme_urma_memory_region **region_out)
{
	struct spdk_nvme_urma_memory_region *region;
	struct nvme_urma_region_entry *entry;
	uintptr_t start = (uintptr_t)addr, base, end;
	int rc;

	if (region_out == NULL) {
		return -EINVAL;
	}
	*region_out = NULL;
	if (urma_context == NULL || addr == NULL || length == 0 ||
	    length > UINTPTR_MAX - start || start + length > UINTPTR_MAX - 4095) {
		return -EINVAL;
	}
	base = SPDK_ALIGN_FLOOR(start, (uintptr_t)4096);
	end = SPDK_ALIGN_CEIL(start + length, (uintptr_t)4096);
	pthread_mutex_lock(&g_registration_mutex);
	/* The submit path already borrowed any logically covering application
	 * pool. A request outside its logical range may still share a grant page
	 * with that pool; stage it instead of registering the page a second time. */
	pthread_mutex_lock(&g_region_registry_mutex);
	TAILQ_FOREACH(entry, &g_region_registry, link) {
		urma_seg_t *seg = &entry->region->target_seg->seg;

		if (entry->context == urma_context && base < seg->ubva.va + seg->len &&
		    seg->ubva.va < end) {
			pthread_mutex_unlock(&g_region_registry_mutex);
			pthread_mutex_unlock(&g_registration_mutex);
			return -EADDRINUSE;
		}
	}
	pthread_mutex_unlock(&g_region_registry_mutex);
	TAILQ_FOREACH(region, &g_io_regions, io_link) {
		uintptr_t old_base = (uintptr_t)region->addr;
		uintptr_t old_end = old_base + region->length;

		if (region->io_context != urma_context || end <= old_base || base >= old_end) {
			continue;
		}
		if (base < old_base || end > old_end) {
			/* A live grant cannot be extended in place. The caller can stage
			 * this request on independent pages instead of re-granting them. */
			rc = -EADDRINUSE;
		} else if (region->owner_refs == UINT32_MAX) {
			rc = -EOVERFLOW;
		} else {
			region->owner_refs++;
			*region_out = region;
			rc = 0;
		}
		pthread_mutex_unlock(&g_registration_mutex);
		return rc;
	}
	rc = spdk_nvme_urma_register_memory(urma_context, (void *)base, end - base,
			SPDK_NVME_URMA_MEM_HOST, &region);
	if (rc == 0) {
		region->shared_io = true;
		region->io_context = urma_context;
		region->owner_refs = 1;
		TAILQ_INSERT_TAIL(&g_io_regions, region, io_link);
		*region_out = region;
	}
	pthread_mutex_unlock(&g_registration_mutex);
	return rc;
}

void *
spdk_nvme_urma_memory_region_get_addr(const struct spdk_nvme_urma_memory_region *region)
{
	return region == NULL ? NULL : region->addr;
}

size_t
spdk_nvme_urma_memory_region_get_length(const struct spdk_nvme_urma_memory_region *region)
{
	return region == NULL ? 0 : region->length;
}

urma_target_seg_t *
spdk_urma_memory_region_get_tseg(struct spdk_nvme_urma_memory_region *region)
{
	return region == NULL ? NULL : region->target_seg;
}

int
spdk_nvme_urma_memory_region_export(const struct spdk_nvme_urma_memory_region *region, void *buf,
				    size_t *length)
{
	if (region == NULL || length == NULL) {
		return -EINVAL;
	}
	if (region->seg_ctx_error != 0) {
		return region->seg_ctx_error;
	}
	const void *context = region->seg_ctx ? (const void *)region->seg_ctx
					      : (const void *)&region->target_seg->seg;
	size_t required =
	    region->seg_ctx ? region->seg_ctx_length : sizeof(region->target_seg->seg);

	if (buf == NULL || *length < required) {
		*length = required;
		return buf == NULL ? 0 : -ENOSPC;
	}
	memcpy(buf, context, required);
	*length = required;
	return 0;
}

void
spdk_nvme_urma_get_memory_stats(struct spdk_nvme_urma_memory_stats *stats)
{
	if (stats == NULL) {
		return;
	}
	stats->host_registrations = __atomic_load_n(&g_memory_stats.host_registrations,
						     __ATOMIC_RELAXED);
	stats->accelerator_registrations = __atomic_load_n(&g_memory_stats.accelerator_registrations,
							    __ATOMIC_RELAXED);
	stats->dmabuf_registrations = __atomic_load_n(&g_memory_stats.dmabuf_registrations,
						       __ATOMIC_RELAXED);
	stats->peer_memory_registrations = __atomic_load_n(&g_memory_stats.peer_memory_registrations,
							     __ATOMIC_RELAXED);
	stats->registration_failures = __atomic_load_n(&g_memory_stats.registration_failures,
							__ATOMIC_RELAXED);
}

void
spdk_nvme_urma_reset_memory_stats(void)
{
	__atomic_store_n(&g_memory_stats.host_registrations, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&g_memory_stats.accelerator_registrations, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&g_memory_stats.dmabuf_registrations, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&g_memory_stats.peer_memory_registrations, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&g_memory_stats.registration_failures, 0, __ATOMIC_RELAXED);
}

static bool
spdk_urma_device_opts_compatible(const struct spdk_urma_device *device,
				 const struct spdk_urma_transport_opts *opts)
{
	return (opts->dev_name[0] == '\0' || strcmp(device->dev_name, opts->dev_name) == 0) &&
	       device->opts.eid_index == opts->eid_index &&
	       device->opts.active_port == opts->active_port &&
	       device->opts.transport_mode == opts->transport_mode &&
	       device->opts.send_jfc_count == opts->send_jfc_count &&
	       device->opts.recv_jfc_count == opts->recv_jfc_count &&
	       device->opts.jfc_depth == opts->jfc_depth &&
	       device->opts.num_jetty_per_ep == opts->num_jetty_per_ep &&
	       device->opts.jetty_depth == opts->jetty_depth &&
	       device->opts.capsule_transport == opts->capsule_transport &&
	       device->opts.bonding_balance == opts->bonding_balance &&
	       device->opts.bonding_multipath == opts->bonding_multipath &&
	       device->opts.numa_affinity == opts->numa_affinity &&
	       device->opts.electrical_network == opts->electrical_network &&
	       device->opts.priority == opts->priority && device->opts.tp_type == opts->tp_type;
}

static int
spdk_urma_select_priority(const urma_device_attr_t *attr, urma_tp_type_t tp_type,
			  int32_t configured)
{
	union urma_tp_type_en wanted = {};

	if (tp_type == URMA_CTP) {
		wanted.bs.ctp = 1;
	} else if (tp_type == URMA_RTP) {
		wanted.bs.rtp = 1;
	} else {
		return -EINVAL;
	}
	if (configured >= 0) {
		if (configured > URMA_MAX_PRIORITY ||
		    attr->dev_cap.priority_info[configured].tp_type.value != wanted.value) {
			SPDK_ERRLOG("URMA priority %d does not provide requested %s path\n",
				    configured, tp_type == URMA_CTP ? "CTP" : "RTP");
			return -EINVAL;
		}
		return configured;
	}
	for (int i = 0; i <= URMA_MAX_PRIORITY; i++) {
		if (attr->dev_cap.priority_info[i].tp_type.value == wanted.value) {
			return i;
		}
	}
	SPDK_ERRLOG("No URMA priority provides requested %s path\n",
		    tp_type == URMA_CTP ? "CTP" : "RTP");
	return -ENOTSUP;
}

uint32_t
spdk_urma_device_next_send_jfc(struct spdk_urma_device *device)
{
	return __atomic_fetch_add(&device->next_send_jfc, 1, __ATOMIC_RELAXED) %
	       device->send_jfc_count;
}

uint32_t
spdk_urma_device_next_jfr(struct spdk_urma_device *device)
{
	return __atomic_fetch_add(&device->next_jfr, 1, __ATOMIC_RELAXED) % device->jfr_count;
}

int
spdk_urma_device_poll_send_jfc_timed(struct spdk_urma_device *device, uint32_t index,
		int max_cr, urma_cr_t *cr, struct spdk_urma_jfc_poll_timing *timing)
{
	int rc;

	memset(timing, 0, sizeof(*timing));
	if (index >= device->send_jfc_count) {
		return 0;
	}
	if (pthread_mutex_trylock(&device->send_jfc_poll_locks[index]) != 0) {
		timing->busy = true;
		return 0;
	}
	if (device->send_jfc_poll_history != NULL) {
		timing->previous_end_tick = device->send_jfc_poll_history[index].end_tick;
	}
	timing->start_tick = spdk_get_ticks();
	rc = urma_poll_jfc(device->send_jfcs[index], max_cr, cr);
	timing->end_tick = spdk_get_ticks();
	if (device->send_jfc_poll_history != NULL) {
		device->send_jfc_poll_history[index].end_tick = timing->end_tick;
	}
	pthread_mutex_unlock(&device->send_jfc_poll_locks[index]);
	return rc;
}

int
spdk_urma_device_poll_send_jfc(struct spdk_urma_device *device, uint32_t index,
			       int max_cr, urma_cr_t *cr)
{
	int rc;

	if (index >= device->send_jfc_count ||
	    pthread_mutex_trylock(&device->send_jfc_poll_locks[index]) != 0) {
		return 0;
	}
	rc = urma_poll_jfc(device->send_jfcs[index], max_cr, cr);
	pthread_mutex_unlock(&device->send_jfc_poll_locks[index]);
	return rc;
}

int
spdk_urma_device_poll_recv_jfc_locked(struct spdk_urma_device *device, uint32_t index,
				      int max_cr, urma_cr_t *cr,
				      spdk_urma_recv_cr_prepare_cb prepare_cb, void *prepare_ctx)
{
	int count, prepared = 0;

	if (index >= device->recv_jfc_count) {
		return -EINVAL;
	}
	count = urma_poll_jfc(device->recv_jfcs[index], max_cr, cr);
	if (count <= 0 || prepare_cb == NULL) {
		return count;
	}
	for (int i = 0; i < count; i++) {
		if (prepare_cb(&cr[i], prepare_ctx)) {
			if (prepared != i) {
				cr[prepared] = cr[i];
			}
			prepared++;
		}
	}
	return prepared;
}

int
spdk_urma_device_poll_recv_jfc(struct spdk_urma_device *device, uint32_t index,
			       int max_cr, urma_cr_t *cr,
			       spdk_urma_recv_cr_prepare_cb prepare_cb, void *prepare_ctx)
{
	int rc;

	if (index >= device->recv_jfc_count ||
	    pthread_mutex_trylock(&device->recv_jfc_poll_locks[index]) != 0) {
		return 0;
	}
	rc = spdk_urma_device_poll_recv_jfc_locked(device, index, max_cr, cr,
			prepare_cb, prepare_ctx);
	pthread_mutex_unlock(&device->recv_jfc_poll_locks[index]);
	return rc;
}

int
spdk_urma_device_poll_recv_jfc_timed(struct spdk_urma_device *device, uint32_t index,
		int max_cr, urma_cr_t *cr, spdk_urma_recv_cr_prepare_cb prepare_cb,
		void *prepare_ctx, struct spdk_urma_jfc_poll_timing *timing)
{
	int rc;

	memset(timing, 0, sizeof(*timing));
	timing->start_tick = spdk_get_ticks();
	if (index >= device->recv_jfc_count) {
		timing->end_tick = spdk_get_ticks();
		return 0;
	}
	if (pthread_mutex_trylock(&device->recv_jfc_poll_locks[index]) != 0) {
		timing->busy = true;
		timing->end_tick = spdk_get_ticks();
		return 0;
	}
	rc = spdk_urma_device_poll_recv_jfc_locked(device, index, max_cr, cr,
			prepare_cb, prepare_ctx);
	timing->end_tick = spdk_get_ticks();
	pthread_mutex_unlock(&device->recv_jfc_poll_locks[index]);
	return rc;
}

void
spdk_urma_device_lock_recv_jfcs(struct spdk_urma_device *device)
{
	for (uint32_t i = 0; i < device->recv_jfc_poll_lock_count; i++) {
		pthread_mutex_lock(&device->recv_jfc_poll_locks[i]);
	}
}

void
spdk_urma_device_unlock_recv_jfcs(struct spdk_urma_device *device)
{
	for (uint32_t i = device->recv_jfc_poll_lock_count; i > 0; i--) {
		pthread_mutex_unlock(&device->recv_jfc_poll_locks[i - 1]);
	}
}

static int
spdk_urma_compare_int32(const void *lhs, const void *rhs)
{
	const int32_t a = *(const int32_t *)lhs;
	const int32_t b = *(const int32_t *)rhs;

	return (a > b) - (a < b);
}

static int32_t
spdk_urma_read_numa_package_id(int32_t numa_id)
{
	char path[PATH_MAX];
	FILE *file;
	int32_t cpu_id, package_id;

	snprintf(path, sizeof(path), "/sys/devices/system/node/node%d/cpulist", numa_id);
	file = fopen(path, "r");
	if (file == NULL) {
		return -1;
	}
	if (fscanf(file, "%" SCNd32, &cpu_id) != 1 || cpu_id < 0) {
		fclose(file);
		return -1;
	}
	fclose(file);

	snprintf(path, sizeof(path),
		 "/sys/devices/system/cpu/cpu%d/topology/physical_package_id", cpu_id);
	file = fopen(path, "r");
	if (file == NULL) {
		return -1;
	}
	if (fscanf(file, "%" SCNd32, &package_id) != 1 || package_id < 0) {
		fclose(file);
		return -1;
	}
	fclose(file);
	return package_id;
}

static void
spdk_urma_numa_chip_map_init(void)
{
	int32_t *package_ids = NULL, *packages = NULL;
	int32_t first = spdk_env_get_first_numa_id();
	int32_t last = spdk_env_get_last_numa_id();
	int32_t numa_id;
	size_t node_count = 0, package_count = 0;
	bool have_sysfs_mapping = false;

	if (first < 0 || last < first || last == INT32_MAX) {
		return;
	}
	g_numa_chip_id_count = (size_t)last + 1;
	g_numa_chip_ids = malloc(g_numa_chip_id_count * sizeof(*g_numa_chip_ids));
	package_ids = malloc(g_numa_chip_id_count * sizeof(*package_ids));
	packages = malloc(g_numa_chip_id_count * sizeof(*packages));
	if (g_numa_chip_ids == NULL || package_ids == NULL || packages == NULL) {
		free(g_numa_chip_ids);
		g_numa_chip_ids = NULL;
		g_numa_chip_id_count = 0;
		goto out;
	}
	memset(g_numa_chip_ids, SPDK_URMA_INVALID_CHIP_ID,
	       g_numa_chip_id_count * sizeof(*g_numa_chip_ids));
	for (size_t i = 0; i < g_numa_chip_id_count; i++) {
		package_ids[i] = -1;
	}
	SPDK_ENV_FOREACH_NUMA_ID(numa_id) {
		int32_t package_id;
		bool seen = false;

		if (numa_id < 0 || (size_t)numa_id >= g_numa_chip_id_count) {
			continue;
		}
		node_count++;
		package_id = spdk_urma_read_numa_package_id(numa_id);
		if (package_id < 0) {
			continue;
		}
		package_ids[numa_id] = package_id;
		have_sysfs_mapping = true;
		for (size_t i = 0; i < package_count; i++) {
			if (packages[i] == package_id) {
				seen = true;
				break;
			}
		}
		if (!seen) {
			packages[package_count++] = package_id;
		}
	}
	if (have_sysfs_mapping) {
		qsort(packages, package_count, sizeof(*packages), spdk_urma_compare_int32);
		SPDK_ENV_FOREACH_NUMA_ID(numa_id) {
			if (numa_id < 0 || (size_t)numa_id >= g_numa_chip_id_count ||
			    package_ids[numa_id] < 0) {
				continue;
			}
			for (size_t i = 0; i < package_count && i < UINT8_MAX - 1; i++) {
				if (packages[i] == package_ids[numa_id]) {
					g_numa_chip_ids[numa_id] = (uint8_t)i + 1;
					SPDK_NOTICELOG("URMA NUMA affinity: node %d package %d -> chip %u\n",
						       numa_id, package_ids[numa_id],
						       (unsigned)g_numa_chip_ids[numa_id]);
					break;
				}
			}
		}
	} else if (node_count != 0) {
		/* Restricted containers may hide CPU topology. Preserve Mooncake's
		 * fallback by assigning the lower half of NUMA nodes to chip 1. */
		size_t ordinal = 0;
		size_t first_half = (node_count + 1) / 2;

		SPDK_WARNLOG("URMA NUMA affinity: physical package topology unavailable; "
			     "using node-order fallback\n");
		SPDK_ENV_FOREACH_NUMA_ID(numa_id) {
			if (numa_id >= 0 && (size_t)numa_id < g_numa_chip_id_count) {
				g_numa_chip_ids[numa_id] = ordinal++ < first_half ? 1 : 2;
			}
		}
	}
out:
	free(packages);
	free(package_ids);
}

uint8_t
spdk_urma_memory_chip_id(const void *addr)
{
	int32_t numa_id = spdk_mem_get_numa_id(addr, NULL);

	if (numa_id < 0) {
		return SPDK_URMA_INVALID_CHIP_ID;
	}
	pthread_once(&g_numa_chip_once, spdk_urma_numa_chip_map_init);
	if (g_numa_chip_ids == NULL || (size_t)numa_id >= g_numa_chip_id_count) {
		return SPDK_URMA_INVALID_CHIP_ID;
	}
	return g_numa_chip_ids[numa_id];
}

int
spdk_urma_device_open(const struct spdk_urma_transport_opts *opts,
			  struct spdk_urma_device **device_out)
{
	struct spdk_urma_device *device, *existing;
	urma_device_t **devices = NULL;
	urma_device_t *selected = NULL;
	urma_eid_info_t *eids = NULL;
	uint32_t eid_count = 0;
	uint32_t max_jfc;
	bool eid_found = false;
	int count = 0, rc = -ENODEV;

	if (opts == NULL || device_out == NULL) {
		return -EINVAL;
	}
	if (opts->send_jfc_count == 0 || opts->recv_jfc_count == 0 ||
	    opts->jfc_depth == 0 || opts->jetty_depth == 0 || opts->max_io_size == 0 ||
	    opts->num_jetty_per_ep == 0 ||
	    opts->num_jetty_per_ep > SPDK_URMA_MAX_JETTY_PER_EP ||
	    opts->priority < -1 || opts->priority > URMA_MAX_PRIORITY ||
	    (opts->tp_type != URMA_CTP && opts->tp_type != URMA_RTP) ||
	    opts->capsule_transport > SPDK_URMA_CAPSULE_TRANSPORT_URMA ||
	    (opts->reliability_enable &&
	     (opts->transport_mode != URMA_TM_RM ||
	      opts->capsule_transport != SPDK_URMA_CAPSULE_TRANSPORT_TCP ||
	      opts->numa_affinity || opts->reliability_path_count != 1 ||
	      opts->reliability_send_jettys == 0))) {
		SPDK_ERRLOG("Invalid URMA transport options\n");
		return -EINVAL;
	}
	pthread_mutex_lock(&g_device_mutex);
	TAILQ_FOREACH(device, &g_devices, link) {
		if (spdk_urma_device_opts_compatible(device, opts)) {
			device->refs++;
			*device_out = device;
			pthread_mutex_unlock(&g_device_mutex);
			return 0;
		}
		if (opts->dev_name[0] == '\0' || strcmp(device->dev_name, opts->dev_name) == 0) {
			SPDK_ERRLOG("URMA NIC '%s' already has a context with incompatible options\n",
				    device->dev_name);
			pthread_mutex_unlock(&g_device_mutex);
			return -EINVAL;
		}
	}
	pthread_mutex_unlock(&g_device_mutex);
	if (spdk_urma_runtime_get() != 0) {
		SPDK_ERRLOG("urma device open '%s': runtime init failed\n", opts->dev_name);
		return -EIO;
	}
	device = calloc(1, sizeof(*device));
	if (device == NULL) {
		rc = -ENOMEM;
		goto fail_runtime;
	}
	device->opts = *opts;
	device->refs = 1;
	devices = urma_get_device_list(&count);
	for (int i = 0; devices != NULL && i < count; i++) {
		if (opts->dev_name[0] == '\0' || strcmp(opts->dev_name, devices[i]->name) == 0) {
			selected = devices[i];
			break;
		}
	}
	if (selected == NULL) {
		SPDK_ERRLOG("urma device open: device '%s' not found in device list\n",
			    opts->dev_name);
		goto fail;
	}
#if !defined(SPDK_CONFIG_URMA_RJETTY) || !defined(SPDK_CONFIG_URMA_SEG_CTX)
	if (strncmp(selected->name, "bonding", 7) == 0) {
		SPDK_ERRLOG("URMA bonding requires complete rjetty and segment context APIs; "
			    "rebuild with a matching UMDK SDK\n");
		rc = -ENOTSUP;
		goto fail;
	}
#endif
	snprintf(device->dev_name, sizeof(device->dev_name), "%s", selected->name);
	eids = urma_get_eid_list(selected, &eid_count);
	if (eids == NULL || eid_count == 0) {
		SPDK_ERRLOG("urma device open '%s': no eid list\n", selected->name);
		goto fail;
	}
	for (uint32_t i = 0; i < eid_count; i++) {
		if (eids[i].eid_index == opts->eid_index) {
			device->eid = eids[i].eid;
			device->eid_index = eids[i].eid_index;
			eid_found = true;
			break;
		}
	}
	if (!eid_found) {
		device->eid = eids[0].eid;
		device->eid_index = eids[0].eid_index;
	}
	device->context = urma_create_context(selected, device->eid_index);
	if (device->context == NULL || urma_query_device(selected, &device->attr) != URMA_SUCCESS) {
		/* Modified By Yida(v6): 原本静默返回——失败后只剩 transport.c 一行兜底，
		 * 卡 ~5s 才报 = 驱动层超时，这里标出设备名与 eid 便于定位 */
		SPDK_ERRLOG("urma device open '%s' eid%u: create_context/query failed (~5s delay means driver timeout)\n",
			    selected->name, (unsigned)device->eid_index);
		rc = -EIO;
		goto fail;
	}
	rc = spdk_urma_select_priority(&device->attr, opts->tp_type, opts->priority);
	if (rc < 0) {
		goto fail;
	}
	device->priority = (uint32_t)rc;
	SPDK_NOTICELOG("URMA device %s selected priority %u for %s\n", selected->name,
		       device->priority, opts->tp_type == URMA_CTP ? "CTP" : "RTP");
	/* BONDP_USER_CTL_SET_BONDING_MODE is opcode 7, and its meaning is
	 * provider-specific: the bondp provider reads the payload as a bonding
	 * mode, while the plain UDMA provider interprets it as DELETE_JETTY_EX
	 * and treats the payload bytes as a jetty pointer. Guard on the device
	 * name prefix (same check as YLT / Mooncake 6c00c2ed) so a bare UDMA
	 * device never receives this control, even when bonding options are
	 * explicitly requested.
	 *
	 * Modified by Yin: only BALANCE/MULTIPATH issues SET_BONDING_MODE;
	 * STANDALONE is left alone to avoid the jetty use-after-free crash.
	 */
	if ((opts->bonding_balance || opts->bonding_multipath) &&
	    strncmp(selected->name, "bonding", 7) == 0) {
		bondp_set_bonding_mode_in_t mode = {
			/* Modified by Yin: bonding_mode 直接固定为 BALANCE（与上面守卫一致） */
			.bonding_mode = BONDP_BONDING_MODE_BALANCE,
			.bonding_level = opts->bonding_multipath ?
					BONDP_BONDING_LEVEL_IODIE : BONDP_BONDING_LEVEL_PORT,
		};
		urma_user_ctl_in_t in = {
			.addr = (uint64_t)&mode,
			.len = sizeof(mode),
			.opcode = BONDP_USER_CTL_SET_BONDING_MODE,
		};
		urma_user_ctl_out_t out = {};
		if (urma_user_ctl(device->context, &in, &out) != URMA_SUCCESS) {
			SPDK_ERRLOG("urma device open '%s': set bonding mode failed\n",
				    selected->name);
			rc = -EIO;
			goto fail;
		}
	} else if (opts->bonding_balance || opts->bonding_multipath) {
		SPDK_WARNLOG("urma device open '%s': bonding mode requested on a non-bonding "
			     "device, skipping SET_BONDING_MODE (opcode 7 is DELETE_JETTY_EX "
			     "for the plain UDMA provider)\n", selected->name);
	}
	if (opts->active_port >= 0 && opts->active_port < MAX_PORT_CNT) {
		device->active_port = opts->active_port;
	} else {
		bool found = false;
		for (uint32_t i = 0; i < MAX_PORT_CNT; i++) {
			if (device->attr.port_attr[i].state == URMA_PORT_ACTIVE ||
			    device->attr.port_attr[i].state == URMA_PORT_ACTIVE_DEFER) {
				device->active_port = i;
				found = true;
				break;
			}
		}
		if (!found && device->attr.port_cnt != 0) {
			SPDK_ERRLOG("urma device open '%s': no active port\n", selected->name);
			rc = -ENETDOWN;
			goto fail;
		}
	}
	max_jfc = device->attr.dev_cap.max_jfc;
	if (max_jfc < 2) {
		SPDK_ERRLOG("urma device open '%s': at least two JFCs are required\n",
			    selected->name);
		rc = -ENOTSUP;
		goto fail;
	}
	device->send_jfc_count = spdk_min(opts->send_jfc_count, max_jfc - 1);
	if (device->send_jfc_count == 0) {
		device->send_jfc_count = 1;
	}
	device->recv_jfc_count = spdk_min(opts->recv_jfc_count,
					  max_jfc - device->send_jfc_count);
	if (device->recv_jfc_count == 0) {
		device->recv_jfc_count = 1;
	}
	device->send_jfcs = calloc(device->send_jfc_count, sizeof(*device->send_jfcs));
	device->send_jfc_poll_history = calloc(device->send_jfc_count,
					     sizeof(*device->send_jfc_poll_history));
	device->recv_jfcs = calloc(device->recv_jfc_count, sizeof(*device->recv_jfcs));
	device->jfrs = calloc(device->recv_jfc_count, sizeof(*device->jfrs));
	device->send_jfc_poll_locks = calloc(device->send_jfc_count,
						 sizeof(*device->send_jfc_poll_locks));
	device->recv_jfc_poll_locks = calloc(device->recv_jfc_count,
						 sizeof(*device->recv_jfc_poll_locks));
	if (device->send_jfcs == NULL || device->send_jfc_poll_history == NULL ||
	    device->recv_jfcs == NULL || device->jfrs == NULL ||
	    device->send_jfc_poll_locks == NULL || device->recv_jfc_poll_locks == NULL) {
		SPDK_ERRLOG("urma device open '%s': allocate shared JFC/JFR tables failed\n",
			    selected->name);
		rc = -ENOMEM;
		goto fail;
	}
	for (uint32_t i = 0; i < device->send_jfc_count; i++) {
		urma_jfc_cfg_t cfg = {};

		cfg.depth = spdk_min(opts->jfc_depth,
				     (uint32_t)device->attr.dev_cap.max_jfc_depth);
		if (pthread_mutex_init(&device->send_jfc_poll_locks[i], NULL) != 0) {
			SPDK_ERRLOG("urma device open '%s': initialize send JFC lock %u failed\n",
				    selected->name, i);
			rc = -EIO;
			goto fail;
		}
		device->send_jfc_poll_lock_count++;
		device->send_jfcs[i] = urma_create_jfc(device->context, &cfg);
		if (device->send_jfcs[i] == NULL) {
			SPDK_ERRLOG("urma device open '%s': create send jfc %u (depth %u) failed\n",
				    selected->name, i, cfg.depth);
			rc = -EIO;
			goto fail;
		}
	}
	device->jfr_count = device->recv_jfc_count;
	for (uint32_t i = 0; i < device->recv_jfc_count; i++) {
		urma_jfc_cfg_t jfc_cfg = {};
		urma_jfr_cfg_t jfr_cfg = {};
		uint32_t max_jfr_depth = device->attr.dev_cap.max_jfr_depth;
		uint8_t max_jfr_sge = device->attr.dev_cap.max_jfr_sge;

		jfc_cfg.depth = spdk_min(opts->jfc_depth,
					 (uint32_t)device->attr.dev_cap.max_jfc_depth);
		if (pthread_mutex_init(&device->recv_jfc_poll_locks[i], NULL) != 0) {
			SPDK_ERRLOG("urma device open '%s': initialize recv JFC lock %u failed\n",
				    selected->name, i);
			rc = -EIO;
			goto fail;
		}
		device->recv_jfc_poll_lock_count++;
		device->recv_jfcs[i] = urma_create_jfc(device->context, &jfc_cfg);
		if (device->recv_jfcs[i] == NULL) {
			SPDK_ERRLOG("urma device open '%s': create recv jfc %u failed\n",
				    selected->name, i);
			rc = -EIO;
			goto fail;
		}
		if (max_jfr_depth == 0) {
			max_jfr_depth = device->attr.dev_cap.max_jfs_depth ?
					 device->attr.dev_cap.max_jfs_depth : opts->jetty_depth;
		}
		if (max_jfr_sge == 0) {
			max_jfr_sge = SPDK_URMA_DEFAULT_MAX_SGE;
		}
		jfr_cfg.depth = spdk_min(opts->jetty_depth, max_jfr_depth);
		if (jfr_cfg.depth == 0) {
			jfr_cfg.depth = opts->jetty_depth;
		}
		jfr_cfg.flag.bs.tag_matching = URMA_NO_TAG_MATCHING;
		jfr_cfg.trans_mode = opts->transport_mode;
		jfr_cfg.max_sge = spdk_min(SPDK_URMA_DEFAULT_MAX_SGE, max_jfr_sge);
		jfr_cfg.min_rnr_timer = URMA_TYPICAL_MIN_RNR_TIMER;
		jfr_cfg.token_value.token = SPDK_URMA_DEFAULT_TOKEN;
		jfr_cfg.jfc = device->recv_jfcs[i];
		device->jfrs[i] = urma_create_jfr(device->context, &jfr_cfg);
		if (device->jfrs[i] == NULL) {
			SPDK_ERRLOG("urma device open '%s': create shared jfr %u (depth %u) failed\n",
				    selected->name, i, jfr_cfg.depth);
			rc = -EIO;
			goto fail;
		}
	}
	{
		struct spdk_memory_domain_ctx domain_ctx = {
			.size = sizeof(domain_ctx),
			/* Modified by Yin: user_ctx 改指向指针本身，user_ctx_size 才能正确复制 */
			.user_ctx = &device,
			.user_ctx_size = sizeof(device),
		};
		char id[URMA_MAX_NAME + 32];
		snprintf(id, sizeof(id), "SPDK_URMA_DMA_DEVICE:%s", selected->name);
		if (spdk_memory_domain_create(&device->memory_domain,
				SPDK_DMA_DEVICE_VENDOR_SPECIFIC_TYPE_START, &domain_ctx, id) != 0) {
			SPDK_ERRLOG("urma device open '%s': memory domain create failed\n",
				    selected->name);
			rc = -ENOMEM;
			goto fail;
		}
	}
	if (eids != NULL) {
		urma_free_eid_list(eids);
	}
	urma_free_device_list(devices);
	pthread_mutex_lock(&g_device_mutex);
	TAILQ_FOREACH(existing, &g_devices, link) {
		if (spdk_urma_device_opts_compatible(existing, opts)) {
			existing->refs++;
			pthread_mutex_unlock(&g_device_mutex);
			spdk_urma_device_close(device);
			*device_out = existing;
			return 0;
		}
		if (strcmp(existing->dev_name, device->dev_name) == 0) {
			pthread_mutex_unlock(&g_device_mutex);
			SPDK_ERRLOG("URMA NIC '%s' raced with incompatible context creation\n",
				    device->dev_name);
			spdk_urma_device_close(device);
			return -EINVAL;
		}
	}
	TAILQ_INSERT_TAIL(&g_devices, device, link);
	pthread_mutex_unlock(&g_device_mutex);
	*device_out = device;
	return 0;

fail:
	if (eids != NULL) {
		urma_free_eid_list(eids);
	}
	if (devices != NULL) {
		urma_free_device_list(devices);
	}
	spdk_urma_device_close(device);
	return rc;
fail_runtime:
	spdk_urma_runtime_put();
	return rc;
}

void
spdk_urma_device_get(struct spdk_urma_device *device)
{
	if (device == NULL) {
		return;
	}
	pthread_mutex_lock(&g_device_mutex);
	device->refs++;
	pthread_mutex_unlock(&g_device_mutex);
}

void
spdk_urma_device_close(struct spdk_urma_device *device)
{
	struct spdk_urma_device *it;
	bool registered = false;

	if (device == NULL) {
		return;
	}
	pthread_mutex_lock(&g_device_mutex);
	TAILQ_FOREACH(it, &g_devices, link) {
		if (it == device) {
			registered = true;
			break;
		}
	}
	if (registered) {
		assert(device->refs > 0);
		if (--device->refs != 0) {
			pthread_mutex_unlock(&g_device_mutex);
			return;
		}
		TAILQ_REMOVE(&g_devices, device, link);
	}
	pthread_mutex_unlock(&g_device_mutex);

	if (!spdk_urma_host_staging_fini(device)) {
		SPDK_ERRLOG("URMA device %s quarantined: staging still busy or ungrant failed\n",
			    device->dev_name);
		return;
	}
	for (uint32_t i = 0; i < device->jfr_count; i++) {
		if (device->jfrs != NULL && device->jfrs[i] != NULL) {
			urma_delete_jfr(device->jfrs[i]);
		}
	}
	for (uint32_t i = 0; i < device->recv_jfc_count; i++) {
		if (device->recv_jfcs != NULL && device->recv_jfcs[i] != NULL) {
			urma_delete_jfc(device->recv_jfcs[i]);
		}
	}
	for (uint32_t i = 0; i < device->send_jfc_count; i++) {
		if (device->send_jfcs != NULL && device->send_jfcs[i] != NULL) {
			urma_delete_jfc(device->send_jfcs[i]);
		}
	}
	for (uint32_t i = 0; i < device->recv_jfc_poll_lock_count; i++) {
		pthread_mutex_destroy(&device->recv_jfc_poll_locks[i]);
	}
	for (uint32_t i = 0; i < device->send_jfc_poll_lock_count; i++) {
		pthread_mutex_destroy(&device->send_jfc_poll_locks[i]);
	}
	free(device->jfrs);
	free(device->recv_jfcs);
	free(device->send_jfcs);
	free(device->send_jfc_poll_history);
	free(device->send_jfc_poll_locks);
	free(device->recv_jfc_poll_locks);
	if (device->memory_domain != NULL) {
		spdk_memory_domain_destroy(device->memory_domain);
	}
	if (device->context != NULL) {
		urma_delete_context(device->context);
	}
	free(device);
	spdk_urma_runtime_put();
}
