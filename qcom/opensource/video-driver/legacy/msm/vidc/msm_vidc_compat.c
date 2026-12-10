// SPDX-License-Identifier: GPL-2.0-only
#include <linux/compat.h>
#include <linux/uaccess.h>
#include <media/v4l2-dev.h>
#include <media/v4l2-ioctl.h>
#include "msm_vidc_compat.h"

#ifdef CONFIG_COMPAT
/* Shima carries the DMA-BUF fd, offset and frame tags in plane.reserved. */
struct shima_plane32 {
	u32 bytesused, length, mem, data_offset, reserved[11];
};

struct shima_buffer_head {
	u32 index, type, bytesused, flags, field;
};

struct shima_buffer_tail {
	struct v4l2_timecode timecode;
	u32 sequence, memory;
	compat_uptr_t planes;
	u32 length, reserved2;
	s32 request_fd;
};

struct shima_buffer_time32 {
	struct shima_buffer_head head;
	struct old_timeval32 timestamp;
	struct shima_buffer_tail tail;
};

struct shima_buffer_time64 {
	struct shima_buffer_head head;
	compat_s64 sec, usec;
	struct shima_buffer_tail tail;
};

static long shima_compat_buffer(struct file *file, unsigned int cmd,
				void __user *arg)
{
	union {
		struct shima_buffer_head head;
		struct shima_buffer_time32 t32;
		struct shima_buffer_time64 t64;
	} in;
	struct shima_buffer_tail *tail;
	struct shima_plane32 __user *user_planes;
	struct shima_plane32 compat_planes[VIDEO_MAX_PLANES];
	struct v4l2_plane planes[VIDEO_MAX_PLANES] = {};
	struct v4l2_buffer b = {};
	const struct v4l2_ioctl_ops *ops = video_devdata(file)->ioctl_ops;
	bool time32 = _IOC_SIZE(cmd) == sizeof(in.t32);
	unsigned int i, count;
	int ret;

	if (copy_from_user(&in, arg, _IOC_SIZE(cmd)))
		return -EFAULT;
	if (in.head.type != V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE &&
	    in.head.type != V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)
		return -EINVAL;
	if (time32) {
		tail = &in.t32.tail;
		b.timestamp.tv_sec = in.t32.timestamp.tv_sec;
		b.timestamp.tv_usec = in.t32.timestamp.tv_usec;
	} else {
		tail = &in.t64.tail;
		b.timestamp.tv_sec = in.t64.sec;
		b.timestamp.tv_usec = in.t64.usec;
	}
	count = tail->length;
	if (!count || count > ARRAY_SIZE(planes))
		return -EINVAL;
	user_planes = compat_ptr(tail->planes);
	if (copy_from_user(compat_planes, user_planes, count * sizeof(*compat_planes)))
		return -EFAULT;
	for (i = 0; i < count; i++) {
		planes[i].bytesused = compat_planes[i].bytesused;
		planes[i].length = compat_planes[i].length;
		planes[i].m.userptr = compat_planes[i].mem;
		planes[i].data_offset = compat_planes[i].data_offset;
		memcpy(planes[i].reserved, compat_planes[i].reserved, sizeof(planes[i].reserved));
	}
	b.index = in.head.index;
	b.type = in.head.type;
	b.bytesused = in.head.bytesused;
	b.flags = in.head.flags;
	b.field = in.head.field;
	b.timecode = tail->timecode;
	b.sequence = tail->sequence;
	b.memory = tail->memory;
	b.m.planes = planes;
	b.length = count;
	b.request_fd = tail->request_fd;

	if (_IOC_NR(cmd) == _IOC_NR(VIDIOC_QBUF))
		ret = ops->vidioc_qbuf(file, file->private_data, &b);
	else
		ret = ops->vidioc_dqbuf(file, file->private_data, &b);
	if (ret)
		return ret;
	if (b.length > count)
		return -EOVERFLOW;

	in.head.index = b.index;
	in.head.type = b.type;
	in.head.bytesused = b.bytesused;
	in.head.flags = b.flags;
	in.head.field = b.field;
	if (time32) {
		in.t32.timestamp.tv_sec = b.timestamp.tv_sec;
		in.t32.timestamp.tv_usec = b.timestamp.tv_usec;
	} else {
		in.t64.sec = b.timestamp.tv_sec;
		in.t64.usec = b.timestamp.tv_usec;
	}
	tail->timecode = b.timecode;
	tail->sequence = b.sequence;
	tail->memory = b.memory;
	tail->length = b.length;
	tail->reserved2 = b.reserved2;
	tail->request_fd = b.request_fd;
	for (i = 0; i < b.length; i++) {
		compat_planes[i].bytesused = planes[i].bytesused;
		compat_planes[i].length = planes[i].length;
		compat_planes[i].mem = (u32)planes[i].m.userptr;
		compat_planes[i].data_offset = planes[i].data_offset;
		memcpy(compat_planes[i].reserved, planes[i].reserved, sizeof(planes[i].reserved));
	}
	if (copy_to_user(user_planes, compat_planes, b.length * sizeof(*compat_planes)) ||
	    copy_to_user(arg, &in, _IOC_SIZE(cmd)))
		return -EFAULT;
	return 0;
}
#endif

long msm_vidc_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
#ifdef CONFIG_COMPAT
	if (in_compat_syscall()) {
		switch (cmd) {
#ifdef CONFIG_COMPAT_32BIT_TIME
		case _IOWR('V', 15, struct shima_buffer_time32):
		case _IOWR('V', 17, struct shima_buffer_time32):
#endif
		case _IOWR('V', 15, struct shima_buffer_time64):
		case _IOWR('V', 17, struct shima_buffer_time64):
			return shima_compat_buffer(file, cmd, compat_ptr(arg));
		}
	}
#endif
	return video_ioctl2(file, cmd, arg);
}
