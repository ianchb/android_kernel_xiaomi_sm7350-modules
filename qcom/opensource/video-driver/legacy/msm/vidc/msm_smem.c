// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2012-2020, The Linux Foundation. All rights reserved.
 */

#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/mem-buf.h>
#include <linux/qcom_dma_heap.h>
#include <soc/qcom/secure_buffer.h>
#include <linux/qcom-dma-mapping.h>
#include "msm_vidc.h"
#include "msm_vidc_debug.h"
#include "msm_vidc_resources.h"

static int msm_smem_buffer_vmid(struct dma_buf *dbuf, int vmid, bool *secure)
{
	int *vmids, *perms, nr_entries;
	int i, ret;

	ret = mem_buf_dma_buf_copy_vmperm(dbuf, &vmids, &perms, &nr_entries);
	if (ret)
		return ret;

	*secure = nr_entries != 1 || vmids[0] != VMID_HLOS;
	if (vmid >= 0) {
		ret = -EACCES;
		for (i = 0; i < nr_entries; i++) {
			if (vmids[i] == vmid && perms[i] & (PERM_READ | PERM_WRITE)) {
				ret = 0;
				break;
			}
		}
	}
	kfree(perms);
	kfree(vmids);
	return ret;
}

static int msm_dma_get_device_address(struct dma_buf *dbuf, unsigned long align,
	dma_addr_t *iova, unsigned long *buffer_size,
	unsigned long flags, enum hal_buffer buffer_type,
	unsigned long session_type, struct msm_vidc_platform_resources *res,
	struct dma_mapping_info *mapping_info, u32 sid)
{
	int rc = 0;
	struct dma_buf_attachment *attach;
	struct sg_table *table = NULL;
	struct context_bank_info *cb = NULL;
	u32 vmid;
	bool secure;

	if (!dbuf || !iova || !buffer_size || !mapping_info) {
		s_vpr_e(sid, "%s: invalid params: %pK, %pK, %pK, %pK\n",
			__func__, dbuf, iova, buffer_size, mapping_info);
		return -EINVAL;
	}

	if (is_iommu_present(res)) {
		cb = msm_smem_get_context_bank(
				session_type, (flags & SMEM_SECURE),
				res, buffer_type, sid);
		if (!cb) {
			s_vpr_e(sid, "%s: Failed to get context bank device\n",
				 __func__);
			rc = -EIO;
			goto mem_map_failed;
		}

		if (cb->is_secure) {
			rc = of_property_read_u32(cb->dev->of_node, "qcom,iommu-vmid", &vmid);
			if (rc)
				return rc;
			rc = msm_smem_buffer_vmid(dbuf, vmid, &secure);
			if (rc || !secure)
				return rc ?: -EACCES;
		}

		/* Check if the dmabuf size matches expected size */
		if (dbuf->size < *buffer_size) {
			rc = -EINVAL;
			s_vpr_e(sid,
				"Size mismatch: Dmabuf size: %zu Expected Size: %lu",
				dbuf->size, *buffer_size);
			msm_vidc_res_handle_fatal_hw_error(res,
					true);
			goto mem_buf_size_mismatch;
		}

		/* Prepare a dma buf for dma on the given device */
		attach = dma_buf_attach(dbuf, cb->dev);
		if (IS_ERR_OR_NULL(attach)) {
			rc = PTR_ERR(attach) ? PTR_ERR(attach) : -ENOMEM;
			s_vpr_e(sid, "Failed to attach dmabuf\n");
			goto mem_buf_attach_failed;
		}

		/*
		 * Get the scatterlist for the given attachment
		 * Mapping of sg is taken care by map attachment
		 */
		attach->dma_map_attrs = DMA_ATTR_DELAYED_UNMAP;
		/*
		 * We do not need dma_map function to perform cache operations
		 * on the whole buffer size and hence pass skip sync flag.
		 * We do the required cache operations separately for the
		 * required buffer size
		 */
		attach->dma_map_attrs |= DMA_ATTR_SKIP_CPU_SYNC;

		table = dma_buf_map_attachment_unlocked(attach, DMA_BIDIRECTIONAL);
		if (IS_ERR_OR_NULL(table)) {
			rc = PTR_ERR(table) ? PTR_ERR(table) : -ENOMEM;
			s_vpr_e(sid, "Failed to map table\n");
			goto mem_map_table_failed;
		}

		/* debug trace's need to be updated later */
		trace_msm_smem_buffer_iommu_op_start("MAP", 0, 0,
			align, *iova, *buffer_size);

		if (!table->sgl || sg_dma_len(table->sgl) < *buffer_size) {
			s_vpr_e(sid, "DMA mapping is shorter than the buffer\n");
			rc = -EINVAL;
			goto mem_map_sg_failed;
		}
		*iova = sg_dma_address(table->sgl);
		*buffer_size = sg_dma_len(table->sgl);

		mapping_info->dev = cb->dev;
		mapping_info->domain = cb->domain;
		mapping_info->table = table;
		mapping_info->attach = attach;
		mapping_info->buf = dbuf;
		mapping_info->cb_info = (void *)cb;

		trace_msm_smem_buffer_iommu_op_end("MAP", 0, 0,
			align, *iova, *buffer_size);
	} else {
		s_vpr_h(sid, "iommu not present, use phys mem addr\n");
	}

	return 0;
mem_map_sg_failed:
	dma_buf_unmap_attachment_unlocked(attach, table, DMA_BIDIRECTIONAL);
mem_map_table_failed:
	dma_buf_detach(dbuf, attach);
mem_buf_size_mismatch:
mem_buf_attach_failed:
mem_map_failed:
	return rc;
}

static int msm_dma_put_device_address(u32 flags,
	struct dma_mapping_info *mapping_info,
	enum hal_buffer buffer_type, u32 sid)
{
	int rc = 0;
	struct sg_table *table = NULL;
	dma_addr_t iova;
	unsigned long buffer_size;

	if (!mapping_info) {
		s_vpr_e(sid, "Invalid mapping_info\n");
		return -EINVAL;
	}

	if (!mapping_info->dev || !mapping_info->table ||
		!mapping_info->buf || !mapping_info->attach ||
		!mapping_info->cb_info) {
		s_vpr_e(sid, "%s: invalid params\n", __func__);
		return -EINVAL;
	}

	table = mapping_info->table;
	iova = table->sgl->dma_address;
	buffer_size = table->sgl->dma_length;
	trace_msm_smem_buffer_iommu_op_start("UNMAP", 0, 0,
			0, iova, buffer_size);
	dma_buf_unmap_attachment_unlocked(mapping_info->attach,
		mapping_info->table, DMA_BIDIRECTIONAL);
	dma_buf_detach(mapping_info->buf, mapping_info->attach);
	trace_msm_smem_buffer_iommu_op_end("UNMAP", 0, 0, 0, 0, 0);

	mapping_info->dev = NULL;
	mapping_info->domain = NULL;
	mapping_info->table = NULL;
	mapping_info->attach = NULL;
	mapping_info->buf = NULL;
	mapping_info->cb_info = NULL;

	return rc;
}

struct dma_buf *msm_smem_get_dma_buf(int fd, u32 sid)
{
	struct dma_buf *dma_buf;

	dma_buf = dma_buf_get(fd);
	if (IS_ERR_OR_NULL(dma_buf)) {
		s_vpr_e(sid, "Failed to get dma_buf for %d, error %ld\n",
				fd, PTR_ERR(dma_buf));
		dma_buf = NULL;
	}

	return dma_buf;
}

void msm_smem_put_dma_buf(void *dma_buf, u32 sid)
{
	if (!dma_buf) {
		s_vpr_e(sid, "%s: NULL dma_buf\n", __func__);
		return;
	}

	dma_buf_put((struct dma_buf *)dma_buf);
}

int msm_smem_map_dma_buf(struct msm_vidc_inst *inst, struct msm_smem *smem)
{
	int rc = 0;

	dma_addr_t iova = 0;
	u32 temp = 0;
	unsigned long buffer_size = 0;
	unsigned long align = SZ_4K;
	struct dma_buf *dbuf;
	bool secure;
	u32 b_type = HAL_BUFFER_INPUT | HAL_BUFFER_OUTPUT | HAL_BUFFER_OUTPUT2;

	if (!inst || !smem) {
		d_vpr_e("%s: invalid params: %pK %pK\n",
				__func__, inst, smem);
		rc = -EINVAL;
		goto exit;
	}

	if (smem->refcount) {
		smem->refcount++;
		goto exit;
	}

	dbuf = msm_smem_get_dma_buf(smem->fd, inst->sid);
	if (!dbuf) {
		rc = -EINVAL;
		goto exit;
	}

	smem->dma_buf = dbuf;

	rc = msm_smem_buffer_vmid(dbuf, -1, &secure);
	if (rc)
		goto fail_map_dma_buf;
	if (secure)
		smem->flags |= SMEM_SECURE;
	else
		smem->flags &= ~SMEM_SECURE;

	if ((smem->buffer_type & b_type) &&
	    secure != !!(inst->flags & VIDC_SECURE)) {
		s_vpr_e(inst->sid, "Failed to map %s buffer with %s session\n",
			smem->flags & SMEM_SECURE ? "secure" : "non-secure",
			inst->flags & VIDC_SECURE ? "secure" : "non-secure");
		rc = -EINVAL;
		goto fail_map_dma_buf;
	}
	if (smem->offset > smem->size) {
		rc = -ERANGE;
		goto fail_map_dma_buf;
	}
	buffer_size = smem->size;

	rc = msm_dma_get_device_address(dbuf, align, &iova, &buffer_size,
			smem->flags, smem->buffer_type,	inst->session_type,
			&(inst->core->resources), &smem->mapping_info,
			inst->sid);
	if (rc) {
		s_vpr_e(inst->sid, "Failed to get device address: %d\n", rc);
		goto fail_map_dma_buf;
	}
	temp = (u32)iova;
	if ((dma_addr_t)temp != iova || smem->offset > U32_MAX - temp) {
		s_vpr_e(inst->sid, "iova(%pa) truncated to %#x", &iova, temp);
		rc = -EINVAL;
		goto fail_iova_truncation;
	}

	smem->device_addr = (u32)iova + smem->offset;

	smem->refcount++;
	return 0;

fail_iova_truncation:
	msm_dma_put_device_address(smem->flags, &smem->mapping_info,
			smem->buffer_type, inst->sid);
fail_map_dma_buf:
	smem->dma_buf = NULL;
	msm_smem_put_dma_buf(dbuf, inst->sid);
exit:
	return rc;
}

int msm_smem_unmap_dma_buf(struct msm_vidc_inst *inst, struct msm_smem *smem)
{
	int rc = 0;

	if (!inst || !smem) {
		d_vpr_e("%s: invalid params: %pK %pK\n",
				__func__, inst, smem);
		rc = -EINVAL;
		goto exit;
	}

	if (smem->refcount) {
		smem->refcount--;
	} else {
		s_vpr_e(inst->sid,
			"unmap called while refcount is zero already\n");
		return -EINVAL;
	}

	if (smem->refcount)
		goto exit;

	rc = msm_dma_put_device_address(smem->flags, &smem->mapping_info,
		smem->buffer_type, inst->sid);
	if (rc) {
		s_vpr_e(inst->sid, "Failed to put device address: %d\n", rc);
		goto exit;
	}

	msm_smem_put_dma_buf(smem->dma_buf, inst->sid);

	smem->device_addr = 0x0;
	smem->dma_buf = NULL;

exit:
	return rc;
}

static int msm_smem_secure_vmid(
	u32 session_type, enum hal_buffer buffer_type)
{
	switch (buffer_type) {
	case HAL_BUFFER_INPUT:
		if (session_type == MSM_VIDC_ENCODER)
			return VMID_CP_PIXEL;
		else
			return VMID_CP_BITSTREAM;
	case HAL_BUFFER_OUTPUT:
	case HAL_BUFFER_OUTPUT2:
		if (session_type == MSM_VIDC_ENCODER)
			return VMID_CP_BITSTREAM;
		else
			return VMID_CP_PIXEL;
	case HAL_BUFFER_INTERNAL_SCRATCH:
		return VMID_CP_BITSTREAM;
	case HAL_BUFFER_INTERNAL_SCRATCH_1:
		return VMID_CP_NON_PIXEL;
	case HAL_BUFFER_INTERNAL_SCRATCH_2:
		return VMID_CP_PIXEL;
	case HAL_BUFFER_INTERNAL_PERSIST:
		if (session_type == MSM_VIDC_ENCODER)
			return VMID_CP_NON_PIXEL;
		else
			return VMID_CP_BITSTREAM;
	case HAL_BUFFER_INTERNAL_PERSIST_1:
		return VMID_CP_NON_PIXEL;
	default:
		WARN(1, "No matching secure flag for buffer type : %x\n",
				buffer_type);
		return -EINVAL;
	}
}

static const char *msm_smem_heap_for_vmid(int vmid)
{
	switch (vmid) {
	case VMID_CP_PIXEL:
		return "qcom,secure-pixel";
	case VMID_CP_NON_PIXEL:
		return "qcom,secure-non-pixel";
	case VMID_CP_BITSTREAM:
		return "qcom,secure-bitstream";
	default:
		return NULL;
	}
}

static struct dma_buf *msm_smem_heap_alloc(const char *name, size_t size)
{
	struct dma_heap *heap;
	struct dma_buf *buf;

	if (!name)
		return ERR_PTR(-EINVAL);

	heap = dma_heap_find(name);
	if (IS_ERR_OR_NULL(heap))
		return ERR_PTR(heap ? PTR_ERR(heap) : -ENODEV);

	buf = dma_heap_buffer_alloc(heap, size, O_RDWR | O_CLOEXEC, 0);
	dma_heap_put(heap);
	return buf;
}

static int alloc_dma_mem(size_t size, u32 align, u32 flags,
	enum hal_buffer buffer_type, int map_kernel,
	struct msm_vidc_platform_resources *res, u32 session_type,
	struct msm_smem *mem, u32 sid)
{
	dma_addr_t iova = 0;
	unsigned long buffer_size = 0;
	const char *heap_name;
	int rc = 0;
	struct dma_buf *dbuf;

	if (!res || !size || !is_iommu_present(res))
		return -EINVAL;

	align = ALIGN(align, SZ_4K);
	size = ALIGN(size, SZ_4K);

	if ((flags & SMEM_SECURE) ||
	    (buffer_type == HAL_BUFFER_INTERNAL_PERSIST &&
	     session_type == MSM_VIDC_ENCODER)) {
		heap_name = msm_smem_heap_for_vmid(
			msm_smem_secure_vmid(session_type, buffer_type));
		if (res->slave_side_cp)
			return -EOPNOTSUPP;
		flags |= SMEM_SECURE;
	} else if (flags & SMEM_ADSP) {
		heap_name = "qcom,adsp";
	} else {
		heap_name = flags & SMEM_UNCACHED ? "qcom,system-uncached" : "qcom,system";
	}

	trace_msm_smem_buffer_dma_op_start("ALLOC", (u32)buffer_type,
		0, size, align, flags, map_kernel);
	dbuf = msm_smem_heap_alloc(heap_name, size);
	if (IS_ERR(dbuf))
		return PTR_ERR(dbuf);
	trace_msm_smem_buffer_dma_op_end("ALLOC", (u32)buffer_type,
		0, size, align, flags, map_kernel);

	mem->flags = flags;
	mem->buffer_type = buffer_type;
	mem->offset = 0;
	mem->size = size;
	mem->dma_buf = dbuf;
	mem->kvaddr = NULL;

	rc = msm_dma_get_device_address(dbuf, align, &iova,
			&buffer_size, flags, buffer_type,
			session_type, res, &mem->mapping_info, sid);
	if (rc) {
		s_vpr_e(sid, "Failed to get device address: %d\n",
			rc);
		goto fail_device_address;
	}
	if (upper_32_bits(iova)) {
		s_vpr_e(sid, "IOVA %pad exceeds the firmware address width\n", &iova);
		rc = -ERANGE;
		goto fail_unmap_device;
	}
	mem->device_addr = lower_32_bits(iova);

	if (map_kernel) {
		rc = dma_buf_begin_cpu_access(dbuf, DMA_BIDIRECTIONAL);
		if (rc)
			goto fail_unmap_device;
		rc = dma_buf_vmap_unlocked(dbuf, &mem->kernel_map);
		if (rc)
			goto fail_end_access;
		if (mem->kernel_map.is_iomem || iosys_map_is_null(&mem->kernel_map)) {
			dma_buf_vunmap_unlocked(dbuf, &mem->kernel_map);
			iosys_map_clear(&mem->kernel_map);
			rc = -EOPNOTSUPP;
			goto fail_end_access;
		}
		mem->kvaddr = mem->kernel_map.vaddr;
	}

	s_vpr_h(sid,
		"%s: dma_buf = %pK, inode = %lu, ref = %ld, device_addr = %x, size = %d, kvaddr = %pK, buffer_type = %#x, flags = %#lx\n",
		__func__, mem->dma_buf, (dbuf ? file_inode(dbuf->file)->i_ino : -1),
		(dbuf ? file_count(dbuf->file) : -1), mem->device_addr, mem->size,
		mem->kvaddr, mem->buffer_type, mem->flags);
	return rc;

fail_end_access:
	dma_buf_end_cpu_access(dbuf, DMA_BIDIRECTIONAL);
fail_unmap_device:
	msm_dma_put_device_address(mem->flags, &mem->mapping_info,
				   mem->buffer_type, sid);
	mem->device_addr = 0;
fail_device_address:
	dma_buf_put(dbuf);
	mem->dma_buf = NULL;
	return rc;
}

static int free_dma_mem(struct msm_smem *mem, u32 sid)
{
	struct dma_buf *dbuf = NULL;

	dbuf = (struct dma_buf *)mem->dma_buf;
	s_vpr_h(sid,
		"%s: dma_buf = %pK, inode = %lu, ref = %ld, device_addr = %x, size = %d, kvaddr = %pK, buffer_type = %#x\n",
		__func__, dbuf, (dbuf ? file_inode(dbuf->file)->i_ino : -1),
		(dbuf ? file_count(dbuf->file) : -1), mem->device_addr,
		mem->size, mem->kvaddr, mem->buffer_type);

	if (mem->device_addr) {
		msm_dma_put_device_address(mem->flags,
			&mem->mapping_info, mem->buffer_type, sid);
		mem->device_addr = 0x0;
	}

	if (mem->kvaddr) {
		dma_buf_vunmap_unlocked(dbuf, &mem->kernel_map);
		iosys_map_clear(&mem->kernel_map);
		mem->kvaddr = NULL;
		dma_buf_end_cpu_access(dbuf, DMA_BIDIRECTIONAL);
	}

	if (dbuf) {
		trace_msm_smem_buffer_dma_op_start("FREE",
				(u32)mem->buffer_type, -1, mem->size, -1,
				mem->flags, -1);
		dma_buf_put(dbuf);
		mem->dma_buf = NULL;
		trace_msm_smem_buffer_dma_op_end("FREE", (u32)mem->buffer_type,
			-1, mem->size, -1, mem->flags, -1);
	}

	return 0;
}

int msm_smem_alloc(size_t size, u32 align, u32 flags,
	enum hal_buffer buffer_type, int map_kernel,
	void *res, u32 session_type, struct msm_smem *smem, u32 sid)
{
	int rc = 0;

	if (!smem || !size) {
		s_vpr_e(sid, "%s: NULL smem or %d size\n",
			__func__, (u32)size);
		return -EINVAL;
	}

	rc = alloc_dma_mem(size, align, flags, buffer_type, map_kernel,
				(struct msm_vidc_platform_resources *)res,
				session_type, smem, sid);

	return rc;
}

int msm_smem_free(struct msm_smem *smem, u32 sid)
{
	int rc = 0;

	if (!smem) {
		s_vpr_e(sid, "NULL smem passed\n");
		return -EINVAL;
	}
	rc = free_dma_mem(smem, sid);

	return rc;
};

int msm_smem_cache_operations(struct msm_smem *smem,
	enum smem_cache_ops cache_op, unsigned long offset,
	unsigned long size, u32 sid)
{
	int rc = 0;
	struct dma_buf *dbuf = smem->dma_buf;

	if (!dbuf || offset > dbuf->size || size > dbuf->size - offset)
		return -EINVAL;
	if (!size || (smem->flags & SMEM_SECURE))
		return 0;

	switch (cache_op) {
	case SMEM_CACHE_CLEAN:
	case SMEM_CACHE_CLEAN_INVALIDATE:
		rc = dma_buf_begin_cpu_access_partial(dbuf, DMA_TO_DEVICE,
				offset, size);
		if (rc)
			break;
		rc = dma_buf_end_cpu_access_partial(dbuf, DMA_TO_DEVICE,
				offset, size);
		break;
	case SMEM_CACHE_INVALIDATE:
		rc = dma_buf_begin_cpu_access_partial(dbuf, DMA_TO_DEVICE,
				offset, size);
		if (rc)
			break;
		rc = dma_buf_end_cpu_access_partial(dbuf, DMA_FROM_DEVICE,
				offset, size);
		break;
	default:
		s_vpr_e(sid, "%s: cache (%d) operation not supported\n",
			__func__, cache_op);
		rc = -EINVAL;
		break;
	}

	return rc;
}

struct context_bank_info *msm_smem_get_context_bank(u32 session_type,
	bool is_secure, struct msm_vidc_platform_resources *res,
	enum hal_buffer buffer_type, u32 sid)
{
	struct context_bank_info *cb = NULL, *match = NULL;

	/*
	 * HAL_BUFFER_INPUT is directly mapped to bitstream CB in DT
	 * as the buffer type structure was initially designed
	 * just for decoder. For Encoder, input should be mapped to
	 * yuvpixel CB. Persist is mapped to nonpixel CB.
	 * So swap the buffer types just in this local scope.
	 */
	if (is_secure && session_type == MSM_VIDC_ENCODER) {
		if (buffer_type == HAL_BUFFER_INPUT)
			buffer_type = HAL_BUFFER_OUTPUT;
		else if (buffer_type == HAL_BUFFER_OUTPUT)
			buffer_type = HAL_BUFFER_INPUT;
		else if (buffer_type == HAL_BUFFER_INTERNAL_PERSIST)
			buffer_type = HAL_BUFFER_INTERNAL_PERSIST_1;
	}

	mutex_lock(&res->cb_lock);
	list_for_each_entry(cb, &res->context_banks, list) {
		if (cb->is_secure == is_secure &&
				cb->buffer_type & buffer_type) {
			match = cb;
			break;
		}
	}
	mutex_unlock(&res->cb_lock);
	if (!match)
		s_vpr_e(sid,
			"%s: cb not found for buffer_type %x, is_secure %d\n",
			__func__, buffer_type, is_secure);

	return match;
}

int msm_smem_memory_prefetch(struct msm_vidc_inst *inst)
{
	struct dma_buf *buffers[MEMORY_REGIONS_MAX];
	unsigned int count = 0;
	int ret = 0;

	if (!inst || inst->regions.num_regions > ARRAY_SIZE(buffers))
		return -EINVAL;

	for (count = 0; count < inst->regions.num_regions; count++) {
		const char *heap = msm_smem_heap_for_vmid(inst->regions.region[count].vmid);

		buffers[count] = msm_smem_heap_alloc(heap, inst->regions.region[count].size);
		if (IS_ERR(buffers[count])) {
			ret = PTR_ERR(buffers[count]);
			break;
		}
	}
	/* Returning the buffers primes the secure heap's page pools. */
	while (count)
		dma_buf_put(buffers[--count]);
	return ret;
}

int msm_smem_memory_drain(struct msm_vidc_inst *inst)
{
	unsigned int i;
	int ret;

	if (!inst || inst->regions.num_regions > MEMORY_REGIONS_MAX)
		return -EINVAL;

	for (i = 0; i < inst->regions.num_regions; i++) {
		const char *name = msm_smem_heap_for_vmid(inst->regions.region[i].vmid);
		struct dma_heap *heap;

		if (!name)
			return -EINVAL;
		heap = dma_heap_find(name);
		if (IS_ERR_OR_NULL(heap))
			return heap ? PTR_ERR(heap) : -ENODEV;
		ret = qcom_secure_system_heap_drain(heap, inst->regions.region[i].size);
		dma_heap_put(heap);
		if (ret)
			return ret;
	}
	return 0;
}
