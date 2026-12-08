// SPDX-License-Identifier: GPL-2.0-only
#include <linux/kobject.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/platform_device.h>
#include <linux/remoteproc.h>
#include <linux/slab.h>
#include <linux/sysfs.h>

struct renoir_subsystem {
	struct rproc *rproc;
	const char *name;
	struct device legacy_dev;
	struct miscdevice misc;
	struct kobject kobj;
	struct mutex lock;
	bool booted;
	bool removing;
};

struct renoir_subsystem_data {
	const char *name;
	unsigned int id;
};

/* Stable board indices keep the original vendor sysfs labeling paths. */
static const struct renoir_subsystem_data modem_data = { "modem", 5 };
static const struct renoir_subsystem_data cdsp_data = { "cdsp", 7 };

static ssize_t name_show(struct device *dev, struct device_attribute *attr,
		char *buf)
{
	struct renoir_subsystem *subsystem = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", subsystem->name);
}
static DEVICE_ATTR_RO(name);

static ssize_t state_show(struct device *dev, struct device_attribute *attr,
		char *buf)
{
	struct renoir_subsystem *subsystem = dev_get_drvdata(dev);
	enum rproc_state state = READ_ONCE(subsystem->rproc->state);

	return sysfs_emit(buf, "%s\n", state == RPROC_RUNNING ? "ONLINE" :
			  state == RPROC_CRASHED ? "CRASHED" : "OFFLINE");
}
static DEVICE_ATTR_RO(state);

static ssize_t restart_level_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct renoir_subsystem *subsystem = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", READ_ONCE(subsystem->rproc->recovery_disabled) ?
			  "disabled" : "related");
}

static ssize_t restart_level_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t count)
{
	struct renoir_subsystem *subsystem = dev_get_drvdata(dev);

	if (!sysfs_streq(buf, "related"))
		return -EOPNOTSUPP;
	mutex_lock(&subsystem->rproc->lock);
	subsystem->rproc->recovery_disabled = false;
	mutex_unlock(&subsystem->rproc->lock);
	return count;
}
static DEVICE_ATTR_RW(restart_level);

static struct attribute *legacy_attrs[] = {
	&dev_attr_name.attr,
	&dev_attr_state.attr,
	&dev_attr_restart_level.attr,
	NULL,
};
ATTRIBUTE_GROUPS(legacy);

static struct bus_type renoir_subsys_bus = {
	.name = "msm_subsys",
	.dev_groups = legacy_groups,
};

static int renoir_subsystem_set_boot(struct renoir_subsystem *subsystem, bool boot)
{
	int ret = 0;

	mutex_lock(&subsystem->lock);
	if (subsystem->removing) {
		ret = -ENODEV;
	} else if (boot && !subsystem->booted) {
		ret = rproc_boot(subsystem->rproc);
		if (!ret)
			subsystem->booted = true;
	} else if (!boot && subsystem->booted) {
		rproc_shutdown(subsystem->rproc);
		subsystem->booted = false;
	}
	mutex_unlock(&subsystem->lock);
	return ret;
}

static int renoir_subsystem_open(struct inode *inode, struct file *file)
{
	struct renoir_subsystem *subsystem =
		container_of(file->private_data, struct renoir_subsystem, misc);
	int ret;

	get_device(&subsystem->legacy_dev);
	mutex_lock(&subsystem->lock);
	ret = subsystem->removing ? -ENODEV : rproc_boot(subsystem->rproc);
	mutex_unlock(&subsystem->lock);
	if (ret) {
		put_device(&subsystem->legacy_dev);
		return ret;
	}
	file->private_data = subsystem;
	return 0;
}

static int renoir_subsystem_close(struct inode *inode, struct file *file)
{
	struct renoir_subsystem *subsystem = file->private_data;

	mutex_lock(&subsystem->lock);
	rproc_shutdown(subsystem->rproc);
	mutex_unlock(&subsystem->lock);
	put_device(&subsystem->legacy_dev);
	return 0;
}

static const struct file_operations renoir_subsystem_fops = {
	.owner = THIS_MODULE,
	.open = renoir_subsystem_open,
	.release = renoir_subsystem_close,
};

static ssize_t renoir_subsystem_boot_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct renoir_subsystem *subsystem =
		container_of(kobj, struct renoir_subsystem, kobj);
	unsigned int command;
	int ret;

	ret = kstrtouint(buf, 10, &command);
	if (ret)
		return ret;
	if (command > 2)
		return -EINVAL;
	ret = renoir_subsystem_set_boot(subsystem, command != 0);
	if (ret)
		return ret;
	return count;
}

static struct kobj_attribute boot_attribute =
	__ATTR(boot, 0220, NULL, renoir_subsystem_boot_store);
static struct attribute *boot_attrs[] = {
	&boot_attribute.attr,
	NULL,
};
ATTRIBUTE_GROUPS(boot);

static void renoir_subsystem_release(struct kobject *kobj)
{
	struct renoir_subsystem *subsystem =
		container_of(kobj, struct renoir_subsystem, kobj);

	put_device(&subsystem->legacy_dev);
}

static struct kobj_type renoir_subsystem_ktype = {
	.release = renoir_subsystem_release,
	.sysfs_ops = &kobj_sysfs_ops,
};

static void renoir_subsystem_device_release(struct device *dev)
{
	struct renoir_subsystem *subsystem =
		container_of(dev, struct renoir_subsystem, legacy_dev);

	rproc_put(subsystem->rproc);
	kfree(subsystem->misc.name);
	kfree(subsystem);
}

static int renoir_subsystem_probe(struct platform_device *pdev)
{
	const struct renoir_subsystem_data *data = of_device_get_match_data(&pdev->dev);
	struct renoir_subsystem *subsystem;
	u32 phandle;
	int ret;

	if (!data)
		return -EINVAL;
	ret = of_property_read_u32(pdev->dev.of_node, "qcom,rproc", &phandle);
	if (ret)
		return ret;
	subsystem = kzalloc(sizeof(*subsystem), GFP_KERNEL);
	if (!subsystem)
		return -ENOMEM;
	subsystem->name = data->name;
	subsystem->rproc = rproc_get_by_phandle(phandle);
	if (!subsystem->rproc) {
		kfree(subsystem);
		return -EPROBE_DEFER;
	}
	mutex_init(&subsystem->lock);
	device_initialize(&subsystem->legacy_dev);
	subsystem->legacy_dev.parent = subsystem->rproc->dev.parent;
	subsystem->legacy_dev.bus = &renoir_subsys_bus;
	subsystem->legacy_dev.release = renoir_subsystem_device_release;
	dev_set_drvdata(&subsystem->legacy_dev, subsystem);
	ret = dev_set_name(&subsystem->legacy_dev, "subsys%u", data->id);
	if (ret)
		goto put_device;
	ret = device_add(&subsystem->legacy_dev);
	if (ret)
		goto put_device;
	subsystem->misc.minor = MISC_DYNAMIC_MINOR;
	subsystem->misc.name = kasprintf(GFP_KERNEL, "subsys_%s", data->name);
	if (!subsystem->misc.name) {
		ret = -ENOMEM;
		goto del_device;
	}
	subsystem->misc.fops = &renoir_subsystem_fops;
	subsystem->misc.parent = subsystem->rproc->dev.parent;
	subsystem->misc.mode = 0640;
	ret = misc_register(&subsystem->misc);
	if (ret)
		goto del_device;
	get_device(&subsystem->legacy_dev);
	ret = kobject_init_and_add(&subsystem->kobj, &renoir_subsystem_ktype,
				   kernel_kobj, "boot_%s", data->name);
	if (ret)
		goto put;
	ret = sysfs_create_groups(&subsystem->kobj, boot_groups);
	if (ret)
		goto del;
	platform_set_drvdata(pdev, subsystem);
	dev_info(&pdev->dev, "%s sysfs and legacy open/close boot consumers ready\n",
		 data->name);
	return 0;
del:
	kobject_del(&subsystem->kobj);
put:
	kobject_put(&subsystem->kobj);
	misc_deregister(&subsystem->misc);
del_device:
	mutex_lock(&subsystem->lock);
	subsystem->removing = true;
	mutex_unlock(&subsystem->lock);
	device_del(&subsystem->legacy_dev);
put_device:
	put_device(&subsystem->legacy_dev);
	return ret;
}

static void renoir_subsystem_remove(struct platform_device *pdev)
{
	struct renoir_subsystem *subsystem = platform_get_drvdata(pdev);

	sysfs_remove_groups(&subsystem->kobj, boot_groups);
	misc_deregister(&subsystem->misc);
	renoir_subsystem_set_boot(subsystem, false);
	mutex_lock(&subsystem->lock);
	subsystem->removing = true;
	mutex_unlock(&subsystem->lock);
	kobject_del(&subsystem->kobj);
	kobject_put(&subsystem->kobj);
	device_unregister(&subsystem->legacy_dev);
}

static const struct of_device_id renoir_subsystem_match[] = {
	{ .compatible = "xiaomi,renoir-modem-loader", .data = &modem_data },
	{ .compatible = "xiaomi,renoir-cdsp-loader", .data = &cdsp_data },
	{ }
};
MODULE_DEVICE_TABLE(of, renoir_subsystem_match);

static struct platform_driver renoir_subsystem_driver = {
	.probe = renoir_subsystem_probe,
	.remove = renoir_subsystem_remove,
	.driver = {
		.name = "renoir-subsystem-loader",
		.of_match_table = renoir_subsystem_match,
		.suppress_bind_attrs = true,
	},
};

static int __init renoir_subsystem_init(void)
{
	int ret = bus_register(&renoir_subsys_bus);

	if (ret)
		return ret;
	ret = platform_driver_register(&renoir_subsystem_driver);
	if (ret)
		bus_unregister(&renoir_subsys_bus);
	return ret;
}
module_init(renoir_subsystem_init);

static void __exit renoir_subsystem_exit(void)
{
	platform_driver_unregister(&renoir_subsystem_driver);
	bus_unregister(&renoir_subsys_bus);
}
module_exit(renoir_subsystem_exit);
MODULE_DESCRIPTION("Renoir legacy userspace boot consumers over remoteproc KMI");
MODULE_LICENSE("GPL v2");
