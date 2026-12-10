/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef RENOIR_FASTRPC_MEMORY_H
#define RENOIR_FASTRPC_MEMORY_H

#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/mem-buf.h>

static inline bool fastrpc_buffer_secure(struct dma_buf *buffer)
{
	return !mem_buf_dma_buf_exclusive_owner(buffer);
}

static inline int fastrpc_assign_phys(phys_addr_t address, u64 size,
		const int *source, int source_count, const int *dest,
		const int *permissions, int dest_count)
{
	struct qcom_scm_vmperm owners[16];
	u64 sources = 0;
	int i;

	if (!source || !dest || !permissions || source_count < 1 ||
	    source_count > 64 || dest_count < 1 ||
	    dest_count > ARRAY_SIZE(owners))
		return -EINVAL;
	for (i = 0; i < source_count; i++) {
		if (source[i] < 0 || source[i] >= 64)
			return -EINVAL;
		sources |= BIT_ULL(source[i]);
	}
	for (i = 0; i < dest_count; i++) {
		if (dest[i] < 0 || permissions[i] < 0)
			return -EINVAL;
		owners[i].vmid = dest[i];
		owners[i].perm = permissions[i];
	}
	return qcom_scm_assign_mem(address, size, &sources, owners, dest_count);
}
#endif
