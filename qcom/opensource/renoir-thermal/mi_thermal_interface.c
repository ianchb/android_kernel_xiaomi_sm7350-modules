// SPDX-License-Identifier: GPL-2.0-only
/* Xiaomi thermal userspace interface. */
#include <linux/cpufreq.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_qos.h>
#include <linux/power_supply.h>
#include <linux/thermal.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <drm/mi_disp_notifier.h>

struct mi_policy_limit {
	struct list_head node;
	struct cpufreq_policy *policy;
	struct freq_qos_request request;
};

struct mi_thermal {
	struct device *dev, *message;
	struct mutex limits_lock, text_lock;
	struct list_head policies;
	bool limits_active;
	u32 requested[NR_CPUS];
	struct notifier_block policy_nb, display_nb, psy_nb;
	struct work_struct usb_work;
	atomic_t values[9], screen_state, usb_online;
	char text[3][128];
	const char *board_sensor;
};

/* Match the old cooling table's highest supported frequency <= the cap. */
static int mi_limit_frequency(struct cpufreq_policy *policy, u32 cap)
{
	struct cpufreq_frequency_table *entry;
	unsigned int best = 0;

	if (cap == FREQ_QOS_MAX_DEFAULT_VALUE)
		return FREQ_QOS_MAX_DEFAULT_VALUE;
	if (!policy->freq_table)
		return -ENODEV;
	cpufreq_for_each_valid_entry(entry, policy->freq_table)
		if (entry->frequency <= cap && entry->frequency > best)
			best = entry->frequency;
	return best ? (int)best : -ERANGE;
}

static struct mi_policy_limit *mi_find_policy(struct mi_thermal *mi,
					    struct cpufreq_policy *policy)
{
	struct mi_policy_limit *limit;

	list_for_each_entry(limit, &mi->policies, node)
		if (limit->policy == policy)
			return limit;
	return NULL;
}

static int mi_add_policy(struct mi_thermal *mi, struct cpufreq_policy *policy)
{
	struct mi_policy_limit *limit;
	int key = cpumask_first(policy->related_cpus), frequency, ret;

	if (!mi->limits_active || mi_find_policy(mi, policy))
		return 0;
	if (key >= NR_CPUS)
		return -EINVAL;
	frequency = mi_limit_frequency(policy, mi->requested[key]);
	if (frequency < 0)
		return frequency;
	limit = kzalloc(sizeof(*limit), GFP_KERNEL);
	if (!limit)
		return -ENOMEM;
	limit->policy = policy;
	ret = freq_qos_add_request(&policy->constraints, &limit->request,
				  FREQ_QOS_MAX, frequency);
	if (ret < 0) {
		kfree(limit);
		return ret;
	}
	list_add_tail(&limit->node, &mi->policies);
	return 0;
}

static int mi_policy_event(struct notifier_block *nb, unsigned long event,
			   void *data)
{
	struct mi_thermal *mi = container_of(nb, struct mi_thermal, policy_nb);
	struct mi_policy_limit *limit;
	int ret = 0;

	mutex_lock(&mi->limits_lock);
	if (event == CPUFREQ_CREATE_POLICY)
		ret = mi_add_policy(mi, data);
	else if (event == CPUFREQ_REMOVE_POLICY) {
		limit = mi_find_policy(mi, data);
		if (limit) {
			freq_qos_remove_request(&limit->request);
			list_del(&limit->node);
			kfree(limit);
		}
	}
	mutex_unlock(&mi->limits_lock);
	if (ret)
		dev_err(mi->dev, "cannot restore CPU frequency limit: %d\n", ret);
	return NOTIFY_OK;
}

static void mi_limits_stop(struct mi_thermal *mi)
{
	struct mi_policy_limit *limit, *next;

	/* Keep the notifier installed until all referenced QoS objects are gone. */
	mutex_lock(&mi->limits_lock);
	mi->limits_active = false;
	list_for_each_entry_safe(limit, next, &mi->policies, node) {
		freq_qos_remove_request(&limit->request);
		list_del(&limit->node);
		kfree(limit);
	}
	mutex_unlock(&mi->limits_lock);
	cpufreq_unregister_notifier(&mi->policy_nb, CPUFREQ_POLICY_NOTIFIER);
}

static int mi_limits_start(struct mi_thermal *mi)
{
	struct cpufreq_policy *policy;
	int cpu, ret;

	for (cpu = 0; cpu < NR_CPUS; cpu++)
		mi->requested[cpu] = FREQ_QOS_MAX_DEFAULT_VALUE;
	mi->limits_active = true;
	mi->policy_nb.notifier_call = mi_policy_event;
	ret = cpufreq_register_notifier(&mi->policy_nb, CPUFREQ_POLICY_NOTIFIER);
	if (ret)
		return ret;
	for_each_possible_cpu(cpu) {
		policy = cpufreq_cpu_get(cpu);
		if (!policy)
			continue;
		mutex_lock(&mi->limits_lock);
		ret = mi_add_policy(mi, policy);
		mutex_unlock(&mi->limits_lock);
		cpufreq_cpu_put(policy);
		if (ret) {
			mi_limits_stop(mi);
			return ret;
		}
	}
	return 0;
}

struct mi_int_attribute {
	struct device_attribute attr;
	unsigned int index;
};

static ssize_t mi_int_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct mi_thermal *mi = dev_get_drvdata(dev);
	struct mi_int_attribute *a = container_of(attr, struct mi_int_attribute, attr);

	return sysfs_emit(buf, "%d\n", atomic_read(&mi->values[a->index]));
}

static ssize_t mi_int_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct mi_thermal *mi = dev_get_drvdata(dev);
	struct mi_int_attribute *a = container_of(attr, struct mi_int_attribute, attr);
	int value, ret;

	ret = kstrtoint(buf, 10, &value);
	if (ret)
		return ret;
	atomic_set(&mi->values[a->index], value);
	return count;
}

#define MI_INT(name, index_value) \
static struct mi_int_attribute mi_attr_##name = { \
	.attr = __ATTR(name, 0664, mi_int_show, mi_int_store), .index = index_value, \
}
MI_INT(sconfig, 0);
MI_INT(balance_mode, 1);
MI_INT(temp_state, 2);
MI_INT(charger_temp, 3);
MI_INT(modem_limit, 4);
MI_INT(market_download_limit, 5);
MI_INT(flash_state, 6);
MI_INT(wifi_limit, 7);
MI_INT(poor_modem_limit, 8);

static ssize_t mi_text_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct mi_thermal *mi = dev_get_drvdata(dev);
	struct mi_int_attribute *a = container_of(attr, struct mi_int_attribute, attr);
	ssize_t ret;

	mutex_lock(&mi->text_lock);
	ret = sysfs_emit(buf, "%s", mi->text[a->index]);
	mutex_unlock(&mi->text_lock);
	return ret;
}

static ssize_t mi_text_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct mi_thermal *mi = dev_get_drvdata(dev);
	struct mi_int_attribute *a = container_of(attr, struct mi_int_attribute, attr);

	if (count >= sizeof(mi->text[0]))
		return -E2BIG;
	mutex_lock(&mi->text_lock);
	memcpy(mi->text[a->index], buf, count);
	mi->text[a->index][count] = '\0';
	mutex_unlock(&mi->text_lock);
	return count;
}

#define MI_TEXT(name, mode, index_value) \
static struct mi_int_attribute mi_attr_##name = { \
	.attr = __ATTR(name, mode, mi_text_show, mi_text_store), .index = index_value, \
}
MI_TEXT(boost, 0644, 0);
MI_TEXT(board_sensor_temp, 0664, 1);
MI_TEXT(board_sensor_second_temp, 0664, 2);

static ssize_t board_sensor_show(struct device *dev, struct device_attribute *attr,
				char *buf)
{
	struct mi_thermal *mi = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s", mi->board_sensor);
}
static DEVICE_ATTR(board_sensor, 0664, board_sensor_show, NULL);

static ssize_t cpu_limits_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	return 0;
}

static ssize_t cpu_limits_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct mi_thermal *mi = dev_get_drvdata(dev);
	struct cpufreq_policy *policy;
	struct mi_policy_limit *limit;
	unsigned int cpu, cap, key;
	int frequency, ret;

	if (sscanf(buf, "cpu%u %u", &cpu, &cap) != 2 ||
	    cpu >= nr_cpu_ids || !cpu_possible(cpu))
		return -EINVAL;
	policy = cpufreq_cpu_get(cpu);
	if (!policy)
		return -ENODEV;
	frequency = mi_limit_frequency(policy, cap);
	if (frequency == -ERANGE) {
		/* The original cooling-table search also leaves this request unchanged. */
		cpufreq_cpu_put(policy);
		return count;
	}
	if (frequency < 0) {
		cpufreq_cpu_put(policy);
		return frequency;
	}
	mutex_lock(&mi->limits_lock);
	ret = mi_add_policy(mi, policy);
	if (ret)
		goto unlock;
	limit = mi_find_policy(mi, policy);
	if (!limit) {
		ret = -ENODEV;
		goto unlock;
	}
	ret = freq_qos_update_request(&limit->request, frequency);
	if (ret >= 0) {
		key = cpumask_first(policy->related_cpus);
		mi->requested[key] = cap;
	}
unlock:
	mutex_unlock(&mi->limits_lock);
	cpufreq_cpu_put(policy);
	return ret < 0 ? ret : count;
}
static DEVICE_ATTR(cpu_limits, 0664, cpu_limits_show, cpu_limits_store);

static ssize_t screen_state_show(struct device *dev, struct device_attribute *attr,
				char *buf)
{
	struct mi_thermal *mi = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", atomic_read(&mi->screen_state));
}
static DEVICE_ATTR(screen_state, 0664, screen_state_show, NULL);

static ssize_t usb_online_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	struct mi_thermal *mi = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", atomic_read(&mi->usb_online));
}
static DEVICE_ATTR(usb_online, 0664, usb_online_show, NULL);

static struct attribute *mi_thermal_attrs[] = {
	&mi_attr_sconfig.attr.attr, &mi_attr_balance_mode.attr.attr,
	&mi_attr_temp_state.attr.attr, &mi_attr_charger_temp.attr.attr,
	&mi_attr_modem_limit.attr.attr, &mi_attr_market_download_limit.attr.attr,
	&mi_attr_flash_state.attr.attr, &mi_attr_wifi_limit.attr.attr,
	&mi_attr_poor_modem_limit.attr.attr, &mi_attr_boost.attr.attr,
	&mi_attr_board_sensor_temp.attr.attr, &mi_attr_board_sensor_second_temp.attr.attr,
	&dev_attr_board_sensor.attr, &dev_attr_cpu_limits.attr,
	&dev_attr_screen_state.attr, &dev_attr_usb_online.attr, NULL,
};
ATTRIBUTE_GROUPS(mi_thermal);

static int mi_screen_event(struct notifier_block *nb, unsigned long event,
			   void *data)
{
	struct mi_thermal *mi = container_of(nb, struct mi_thermal, display_nb);
	struct mi_disp_notifier *notification = data;
	int mode;

	if (event != MI_DISP_DPMS_EVENT || !notification || !notification->data ||
	    notification->disp_id != MI_DISPLAY_PRIMARY)
		return NOTIFY_DONE;
	mode = *(int *)notification->data;
	switch (mode) {
	case MI_DISP_DPMS_ON:
		atomic_set(&mi->screen_state, 1);
		break;
	case MI_DISP_DPMS_LP1:
	case MI_DISP_DPMS_LP2:
	case MI_DISP_DPMS_POWERDOWN:
		atomic_set(&mi->screen_state, 0);
		break;
	default:
		return NOTIFY_DONE;
	}
	sysfs_notify(&mi->message->kobj, NULL, "screen_state");
	return NOTIFY_OK;
}

static void mi_usb_work(struct work_struct *work)
{
	struct mi_thermal *mi = container_of(work, struct mi_thermal, usb_work);
	struct power_supply *psy;
	union power_supply_propval value;
	int ret;

	psy = power_supply_get_by_name("usb");
	if (!psy)
		return;
	ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_ONLINE, &value);
	power_supply_put(psy);
	if (ret)
		return;
	atomic_set(&mi->usb_online, value.intval);
	sysfs_notify(&mi->message->kobj, NULL, "usb_online");
}

static int mi_usb_event(struct notifier_block *nb, unsigned long event, void *data)
{
	struct mi_thermal *mi = container_of(nb, struct mi_thermal, psy_nb);
	struct power_supply *psy = data;

	if (event == PSY_EVENT_PROP_CHANGED && psy && !strcmp(psy->desc->name, "usb"))
		schedule_work(&mi->usb_work);
	return NOTIFY_OK;
}

static int mi_cooling_get_state(struct thermal_cooling_device *cdev,
				unsigned long *state)
{
	*state = 0;
	return 0;
}

static int mi_cooling_set_state(struct thermal_cooling_device *cdev,
				unsigned long state)
{
	return state ? -EINVAL : 0;
}

static const struct thermal_cooling_device_ops mi_class_ops = {
	.get_max_state = mi_cooling_get_state,
	.get_cur_state = mi_cooling_get_state,
	.set_cur_state = mi_cooling_set_state,
};

static struct device *mi_create_message(struct mi_thermal *mi)
{
	struct thermal_cooling_device *cdev;
	struct device *message;

	/*
	 * The thermal core is built in. Use the class from a cooling device
	 * registered through the public thermal API. The message device has
	 * its own release callback and lifetime.
	 */
	cdev = thermal_cooling_device_register("xiaomi-thermal-message", NULL,
					       &mi_class_ops);
	if (IS_ERR(cdev))
		return ERR_CAST(cdev);

	message = device_create_with_groups(cdev->device.class, mi->dev, 0,
					    mi, mi_thermal_groups,
					    "thermal_message");
	thermal_cooling_device_unregister(cdev);
	return message;
}

static int mi_thermal_probe(struct platform_device *pdev)
{
	struct mi_thermal *mi;
	int ret;

	mi = devm_kzalloc(&pdev->dev, sizeof(*mi), GFP_KERNEL);
	if (!mi)
		return -ENOMEM;
	mi->dev = &pdev->dev;
	mutex_init(&mi->limits_lock);
	mutex_init(&mi->text_lock);
	INIT_LIST_HEAD(&mi->policies);
	INIT_WORK(&mi->usb_work, mi_usb_work);
	atomic_set(&mi->values[0], -1);
	atomic_set(&mi->values[3], -1);
	mi->board_sensor = "invalid";
	of_property_read_string(pdev->dev.of_node, "board-sensor", &mi->board_sensor);
	ret = mi_limits_start(mi);
	if (ret)
		return ret;
	mi->message = mi_create_message(mi);
	if (IS_ERR(mi->message)) {
		ret = PTR_ERR(mi->message);
		goto stop_limits;
	}
	mi->display_nb.notifier_call = mi_screen_event;
	ret = mi_disp_register_client(&mi->display_nb);
	if (ret)
		goto unregister_device;
	mi->psy_nb.notifier_call = mi_usb_event;
	ret = power_supply_reg_notifier(&mi->psy_nb);
	if (ret)
		goto unregister_display;
	platform_set_drvdata(pdev, mi);
	schedule_work(&mi->usb_work);
	return 0;

unregister_display:
	mi_disp_unregister_client(&mi->display_nb);
unregister_device:
	device_unregister(mi->message);
stop_limits:
	mi_limits_stop(mi);
	return ret;
}

static void mi_thermal_remove(struct platform_device *pdev)
{
	struct mi_thermal *mi = platform_get_drvdata(pdev);

	power_supply_unreg_notifier(&mi->psy_nb);
	mi_disp_unregister_client(&mi->display_nb);
	cancel_work_sync(&mi->usb_work);
	device_unregister(mi->message);
	mi_limits_stop(mi);
}

static const struct of_device_id mi_thermal_match[] = {
	{ .compatible = "xiaomi,renoir-thermal-message" },
	{}
};
MODULE_DEVICE_TABLE(of, mi_thermal_match);
static struct platform_driver mi_thermal_driver = {
	.probe = mi_thermal_probe,
	.remove = mi_thermal_remove,
	.driver = {
		.name = "mi-thermal-interface",
		.of_match_table = mi_thermal_match,
	},
};
module_platform_driver(mi_thermal_driver);
MODULE_DESCRIPTION("Renoir Xiaomi thermal controls through public GKI APIs");
MODULE_LICENSE("GPL v2");
