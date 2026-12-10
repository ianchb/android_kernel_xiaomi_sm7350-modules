// SPDX-License-Identifier: GPL-2.0-only
/* Legacy Renoir ION allocation ABI backed by the board's DMA-BUF heaps. */
#include <linux/compat.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/qcom_dma_heap.h>
#include <linux/uaccess.h>

#include "ion-uapi.h"

struct renoir_heap {
	struct ion_heap_data ion;
	const char *cached;
	const char *uncached;
};

/* ION gives the highest requested heap ID priority. */
static const struct renoir_heap renoir_heaps[] = {
	{ { "system", ION_HEAP_TYPE_MSM_SYSTEM, 25 }, "qcom,system", "qcom,system-uncached" },
	{ { "secure_carveout", ION_HEAP_TYPE_SECURE_CARVEOUT, 15 }, "qcom,secure-cdsp" },
	{ { "secure_display", ION_HEAP_TYPE_HYP_CMA, 11 }, "qcom,secure-display" },
	{ { "system_secure", ION_HEAP_TYPE_SYSTEM_SECURE, 10 }, "qcom,secure-pixel" },
	{ { "qsecom", ION_HEAP_TYPE_DMA, 7 }, "qcom,qseecom", "qcom,qseecom-uncached" },
	{ { "user_contig", ION_HEAP_TYPE_DMA, 6 }, "qcom,user-contig", "qcom,user-contig-uncached" },
	{ { "audio_ml", ION_HEAP_TYPE_DMA, 5 }, "qcom,audio-ml", "qcom,audio-ml-uncached" },
	{ { "qsecom_ta", ION_HEAP_TYPE_DMA, 1 }, "qcom,qseecom-ta", "qcom,qseecom-ta-uncached" },
	{ { "ion_system_heap", ION_HEAP_TYPE_SYSTEM, 0 }, "qcom,system", "qcom,system-uncached" },
};

static long renoir_ion_query(void __user *arg)
{
	struct ion_heap_data result[ARRAY_SIZE(renoir_heaps)];
	struct ion_heap_query query;
	unsigned int i, count = 0;

	if (copy_from_user(&query, arg, sizeof(query)))
		return -EFAULT;
	if (query.reserved0 || query.reserved1 || query.reserved2 ||
	    (query.heaps && !query.cnt))
		return -EINVAL;

	for (i = 0; i < ARRAY_SIZE(renoir_heaps); i++) {
		struct dma_heap *heap = dma_heap_find(renoir_heaps[i].cached);

		if (!heap)
			continue;
		dma_heap_put(heap);
		result[count++] = renoir_heaps[i].ion;
	}
	if (query.heaps) {
		count = min(query.cnt, count);
		if (copy_to_user(u64_to_user_ptr(query.heaps), result,
				 count * sizeof(result[0])))
			return -EFAULT;
	}
	query.cnt = count;
	return copy_to_user(arg, &query, sizeof(query)) ? -EFAULT : 0;
}

static const char *secure_system_name(u32 owners)
{
	/* The original SYSTEM_SECURE heap accepts exactly one of these owners. */
	switch (owners) {
	case QCOM_DMA_HEAP_FLAG_CP_TOUCH:
		return "qcom,secure-touch";
	case QCOM_DMA_HEAP_FLAG_CP_BITSTREAM:
		return "qcom,secure-bitstream";
	case QCOM_DMA_HEAP_FLAG_CP_PIXEL:
		return "qcom,secure-pixel";
	case QCOM_DMA_HEAP_FLAG_CP_NON_PIXEL:
		return "qcom,secure-non-pixel";
	case QCOM_DMA_HEAP_FLAG_CP_CAMERA:
		return "qcom,secure-camera";
	default:
		return NULL;
	}
}

static struct dma_buf *renoir_alloc_from_heap(const struct renoir_heap *desc,
					      const struct ion_allocation_data *alloc)
{
	/* FORCE_ALLOC and ALLOW_NON_CONTIG have different meanings in QCOM heap flags. */
	u32 owners = alloc->flags & ION_FLAGS_CP_MASK;
	const char *name = desc->cached;
	struct dma_heap *heap;
	struct dma_buf *buf;

	switch (desc->ion.type) {
	case ION_HEAP_TYPE_SYSTEM_SECURE:
		name = secure_system_name(owners);
		if (!name)
			return ERR_PTR(-EINVAL);
		break;
	case ION_HEAP_TYPE_HYP_CMA:
		if (!owners || owners == QCOM_DMA_HEAP_FLAG_CP_HLOS)
			return ERR_PTR(-EINVAL);
		break;
	case ION_HEAP_TYPE_SECURE_CARVEOUT:
		if (owners != QCOM_DMA_HEAP_FLAG_CP_CDSP)
			return ERR_PTR(-EINVAL);
		break;
	default:
		if (owners || (alloc->flags & ION_FLAG_SECURE))
			return ERR_PTR(-EOPNOTSUPP);
		/* CMA is already contiguous and unpooled. Never forward legacy
		 * bits 16/28 as QCOM CP_TZ/CP_MSS_MSA permissions.
		 */
		if (desc->ion.type != ION_HEAP_TYPE_DMA &&
		    (alloc->flags & ION_FLAG_POOL_FORCE_ALLOC))
			return qcom_system_heap_alloc_fresh(!(alloc->flags & ION_FLAG_CACHED),
							    alloc->len);
		if (!(alloc->flags & ION_FLAG_CACHED))
			name = desc->uncached;
	}
	heap = dma_heap_find(name);
	if (!heap)
		return ERR_PTR(-ENODEV);
	if (desc->ion.type == ION_HEAP_TYPE_HYP_CMA)
		buf = qcom_secure_cma_heap_alloc(heap, alloc->len, owners);
	else if (desc->ion.type == ION_HEAP_TYPE_SYSTEM_SECURE &&
		 (alloc->flags & ION_FLAG_POOL_FORCE_ALLOC))
		buf = qcom_secure_system_heap_alloc_fresh(heap, alloc->len);
	else
		buf = dma_heap_buffer_alloc(heap, alloc->len, O_RDWR | O_CLOEXEC, 0);
	dma_heap_put(heap);
	return buf ?: ERR_PTR(-ENOMEM);
}

static long renoir_ion_alloc(void __user *arg)
{
	struct ion_allocation_data alloc;
	struct dma_buf *buf = ERR_PTR(-ENODEV);
	unsigned int i;
	int fd;

	if (copy_from_user(&alloc, arg, sizeof(alloc)))
		return -EFAULT;
	if (!alloc.len || alloc.len > SIZE_MAX - (PAGE_SIZE - 1) ||
	    !alloc.heap_id_mask)
		return -EINVAL;
	if (alloc.flags & ~(ION_FLAG_CACHED | ION_FLAGS_CP_MASK | ION_FLAG_SECURE |
			    ION_FLAG_POOL_FORCE_ALLOC | ION_FLAG_ALLOW_NON_CONTIG))
		return -EOPNOTSUPP;

	for (i = 0; i < ARRAY_SIZE(renoir_heaps); i++) {
		const struct renoir_heap *desc = &renoir_heaps[i];

		if (!(alloc.heap_id_mask & BIT(desc->ion.heap_id)))
			continue;
		buf = renoir_alloc_from_heap(desc, &alloc);
		if (!IS_ERR(buf) || PTR_ERR(buf) == -EADDRNOTAVAIL)
			break;
	}
	if (IS_ERR(buf))
		return PTR_ERR(buf);

	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0) {
		dma_buf_put(buf);
		return fd;
	}
	alloc.fd = fd;
	if (copy_to_user(arg, &alloc, sizeof(alloc))) {
		put_unused_fd(fd);
		dma_buf_put(buf);
		return -EFAULT;
	}
	fd_install(fd, buf->file);
	return 0;
}

static long renoir_ion_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *ptr = (void __user *)arg;

	switch (cmd) {
	case ION_IOC_ABI_VERSION:
		return put_user(2U, (__u32 __user *)ptr);
	case ION_IOC_HEAP_QUERY:
		return renoir_ion_query(ptr);
	case ION_IOC_ALLOC:
		return renoir_ion_alloc(ptr);
	default:
		return -ENOTTY;
	}
}

static const struct file_operations renoir_ion_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = renoir_ion_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static struct miscdevice renoir_ion = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "ion",
	.fops = &renoir_ion_fops,
};
module_misc_device(renoir_ion);

MODULE_IMPORT_NS(DMA_BUF);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Renoir ION allocation interface for DMA-BUF heaps");
