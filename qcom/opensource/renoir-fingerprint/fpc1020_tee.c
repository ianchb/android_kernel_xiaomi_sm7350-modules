/*
 * FPC1020 Fingerprint sensor device driver
 *
 * This driver will control the platform resources that the FPC fingerprint
 * sensor needs to operate. The major things are probing the sensor to check
 * that it is actually connected and let the Kernel know this and with that also
 * enabling and disabling of regulators, controlling GPIOs such as sensor reset
 * line, sensor IRQ line.
 *
 * The driver will expose most of its available functionality in sysfs which
 * enables dynamic control of these features from eg. a user space process.
 *
 * The sensor's IRQ events will be pushed to Kernel's event handling system and
 * are exposed in the drivers event node.
 *
 * This driver will NOT send any commands to the sensor it only controls the
 * electrical parts.
 *
 *
 * Copyright (c) 2015 Fingerprint Cards AB <tech@fingerprints.com>
 * Copyright (C) 2021 XiaoMi, Inc.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License Version 2
 * as published by the Free Software Foundation.
 */

#define FPC_DRM_INTERFACE_WA

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/platform_device.h>
#include <linux/pinctrl/consumer.h>
#include <linux/regulator/consumer.h>
#include <linux/pm_wakeup.h>
#include <linux/fb.h>
#ifndef FPC_DRM_INTERFACE_WA
#include <drm/mi_disp_notifier.h>
#endif

#define FPC_GPIO_NO_DEFAULT -1
#define FPC_GPIO_NO_DEFINED -2
#define FPC_GPIO_REQUEST_FAIL -3
#define FPC_TTW_HOLD_TIME 2000
#define FP_UNLOCK_REJECTION_TIMEOUT (FPC_TTW_HOLD_TIME - 500)

#define RESET_LOW_SLEEP_MIN_US 5000
#define RESET_LOW_SLEEP_MAX_US (RESET_LOW_SLEEP_MIN_US + 100)
#define RESET_HIGH_SLEEP1_MIN_US 100
#define RESET_HIGH_SLEEP1_MAX_US (RESET_HIGH_SLEEP1_MIN_US + 100)
#define RESET_HIGH_SLEEP2_MIN_US 5000
#define RESET_HIGH_SLEEP2_MAX_US (RESET_HIGH_SLEEP2_MIN_US + 100)
#define PWR_ON_SLEEP_MIN_US 100
#define PWR_ON_SLEEP_MAX_US (PWR_ON_SLEEP_MIN_US + 900)

#define NUM_PARAMS_REG_ENABLE_SET 2

#define RELEASE_WAKELOCK_W_V "release_wakelock_with_verification"
#define RELEASE_WAKELOCK "release_wakelock"
#define START_IRQS_RECEIVED_CNT "start_irqs_received_counter"


static const char *const pctl_names[] = {
	"fpc1020_reset_reset",
	"fpc1020_reset_active",
	"fpc1020_irq_active",
};

struct vreg_config {
	char *name;
	unsigned long vmin;
	unsigned long vmax;
	int ua_load;
	int gpio;
};


static const struct vreg_config vreg_conf[] = {
	{"vdd_ana", 1800000UL, 1800000UL, 6000, FPC_GPIO_NO_DEFAULT},
	/*{ "vcc_spi", 1800000UL, 1800000UL, 10, }, */
	/*{ "vdd_io", 1800000UL, 1800000UL, 6000, }, */
};


struct fpc1020_data {
	struct device *dev;
	struct regulator *vreg;
	int power_cfg;
	bool supply_enabled;
	bool irq_wake_enabled;
	bool irq_enabled;

	struct pinctrl *fingerprint_pinctrl;
	struct pinctrl_state *pinctrl_state[ARRAY_SIZE(pctl_names)];
	//struct regulator *vreg[ARRAY_SIZE(vreg_conf)];

	struct wakeup_source *ttw_wl;
	int irq_gpio;
	int rst_gpio;

	/*GPIO for voltage control */
	int vdd1v8_gpio;

	atomic_t nbr_irqs_received;
	int nbr_irqs_received_counter_start;

	struct mutex lock;	/* To set/get exported values in sysfs */
	bool prepared;
	bool irq_requested;
	bool gpios_requested;

	atomic_t wakeup_enabled;	/* Used both in ISR and non-ISR */
	int irqf;
#ifndef FPC_DRM_INTERFACE_WA
	struct notifier_block notifier;
#endif
	bool fb_black;
	bool wait_finger_down;
#ifndef FPC_DRM_INTERFACE_WA
	struct work_struct work;
#endif
};

static int reset_gpio_res(struct fpc1020_data *fpc1020);

/*
 * request/release GPIO for voltage control.
 *
 */
static int request_vreg_gpio(struct fpc1020_data *fpc1020, bool enable);
static int irq_setup(struct fpc1020_data *fpc1020, bool enable);
static int vreg_setup(struct fpc1020_data *fpc1020, const char *name,
		      bool enable);
static int device_prepare(struct fpc1020_data *fpc1020, bool enable);
static irqreturn_t fpc1020_irq_handler(int irq, void *handle);
static int fpc1020_request_named_gpio(struct fpc1020_data *fpc1020,
				      const char *label, int *gpio);
static int hw_reset(struct fpc1020_data *fpc1020);
static int select_pin_ctl(struct fpc1020_data *fpc1020, const char *name);

static int reset_gpio_res(struct fpc1020_data *fpc1020)
{
	int rc = 0;
	struct device *dev;

	if (!fpc1020) {
		rc = -ENOMEM;
		printk
		    ("fpc %s: failed to allocate memory for struct fpc1020_data!\n",
		     __func__);
		return rc;
	}

	dev = fpc1020->dev;
	dev_info(dev, "fpc %s --->: enter!\n", __func__);

	fpc1020->vdd1v8_gpio = FPC_GPIO_NO_DEFAULT;
	fpc1020->irq_gpio = FPC_GPIO_NO_DEFAULT;
	dev_info(dev, "fpc %s <---: exit!\n", __func__);

	return rc;
}

static int request_vreg_gpio(struct fpc1020_data *fpc1020, bool enable)
{
	struct device *dev = fpc1020->dev;
	int rc = 0, irq;

	mutex_lock(&fpc1020->lock);
	if (enable == fpc1020->gpios_requested)
		goto out;
	if (!enable)
		goto release;

	rc = fpc1020_request_named_gpio(fpc1020, "fpc,gpio_vdd1v8",
				      &fpc1020->vdd1v8_gpio);
	if (rc == FPC_GPIO_NO_DEFINED)
		rc = 0; /* The regulator-powered board has no 1V8 GPIO. */
	if (rc)
		goto release;
	rc = select_pin_ctl(fpc1020, "fpc1020_irq_active");
	if (rc)
		goto release;
	rc = fpc1020_request_named_gpio(fpc1020, "fpc,gpio_irq",
				      &fpc1020->irq_gpio);
	if (rc)
		goto release;
	rc = gpio_direction_input(fpc1020->irq_gpio);
	if (rc)
		goto release;
	irq = gpio_to_irq(fpc1020->irq_gpio);
	if (irq < 0) {
		rc = irq;
		goto release;
	}
	rc = devm_request_threaded_irq(dev, irq, NULL, fpc1020_irq_handler,
				       fpc1020->irqf, dev_name(dev), fpc1020);
	if (rc)
		goto release;
	fpc1020->irq_requested = true;
	fpc1020->irq_enabled = true;
	fpc1020->gpios_requested = true;
	goto out;
release:
	if (fpc1020->irq_requested) {
		irq_setup(fpc1020, false);
		/* The IRQ thread never takes this control mutex. */
		devm_free_irq(dev, gpio_to_irq(fpc1020->irq_gpio), fpc1020);
		fpc1020->irq_requested = false;
		fpc1020->irq_enabled = false;
	}
	if (gpio_is_valid(fpc1020->irq_gpio)) {
		gpio_free(fpc1020->irq_gpio);
		fpc1020->irq_gpio = FPC_GPIO_NO_DEFAULT;
	}
	if (gpio_is_valid(fpc1020->vdd1v8_gpio)) {
		gpio_free(fpc1020->vdd1v8_gpio);
		fpc1020->vdd1v8_gpio = FPC_GPIO_NO_DEFAULT;
	}
	fpc1020->gpios_requested = false;
out:
	mutex_unlock(&fpc1020->lock);
	return rc;
}

static int irq_setup(struct fpc1020_data *fpc1020, bool enable)
{
	int rc;

	if (!fpc1020->irq_requested)
		return -ENODEV;
	if (enable == fpc1020->irq_wake_enabled)
		return 0;
	if (enable)
		rc = enable_irq_wake(gpio_to_irq(fpc1020->irq_gpio));
	else
		rc = disable_irq_wake(gpio_to_irq(fpc1020->irq_gpio));
	if (!rc)
		fpc1020->irq_wake_enabled = enable;
	return rc;
}

static int vreg_setup(struct fpc1020_data *fpc1020, const char *name,
		      bool enable)
{
	size_t i;
	int rc = 0;
	int gpio = 0;
	struct device *dev = fpc1020->dev;

	if (enable) {
		dev_info(dev, "fpc %s --->: enter, for power on at %s.\n",
			 __func__, name);
	} else {
		dev_info(dev, "fpc %s --->: enter, for power off at %s.\n",
			 __func__, name);
	}

	for (i = 0; i < ARRAY_SIZE(vreg_conf); i++) {
		const char *n = vreg_conf[i].name;

		if (!memcmp(n, name, strlen(n)))
			goto found;
	}

	dev_err(dev, "fpc %s: Regulator %s not found\n", __func__, name);

	return -EINVAL;

found:
	gpio = fpc1020->vdd1v8_gpio;
	if (!gpio_is_valid(gpio))
		return -ENODEV;
	if (enable) {
		if (gpio_is_valid(gpio)) {
			rc = gpio_direction_output(gpio, 1);
			if (rc) {
				dev_err(dev, "fpc %s: fail to set gpio %d !\n",
					__func__, gpio);
				return rc;
			}
		} else {
			dev_err(dev, "fpc %s: unable to get gpio %d!\n",
				__func__, gpio);
		}
	} else {
		if (gpio_is_valid(gpio)) {
			rc = gpio_direction_output(gpio, 0);
			if (rc) {
				dev_err(dev, "fpc %s: fail to clear gpio %d!\n",
					__func__, gpio);
				return rc;
			}
		} else {
			dev_err(dev, "fpc %s: unable to get gpio %d!\n",
				__func__, gpio);
		}
	}

	dev_info(dev, "fpc %s <---: exit!\n", __func__);
	return rc;
}

/*
 * sysfs node for release GPIO.
 *
 */

static ssize_t request_vreg_gpio_set(struct device *dev,
				     struct device_attribute *attr,
				     const char *buf, size_t count)
{
	int rc;
	struct fpc1020_data *fpc1020 = dev_get_drvdata(dev);

	if (!memcmp(buf, "enable", strlen("enable")))
		rc = request_vreg_gpio(fpc1020, true);
	else if (!memcmp(buf, "disable", strlen("disable"))) {
		rc = device_prepare(fpc1020, false);
		if (!rc)
			rc = request_vreg_gpio(fpc1020, false);
	}
	else
		return -EINVAL;

	return rc ? rc : count;
}

static DEVICE_ATTR(request_vreg, S_IWUSR, NULL, request_vreg_gpio_set);

/*
 * sysfs node for controlling clocks.
 *
 * This is disabled in platform variant of this driver but kept for
 * backwards compatibility. Only prints a debug print that it is
 * disabled.
 */
static ssize_t clk_enable_set(struct device *dev,
			      struct device_attribute *attr,
			      const char *buf, size_t count)
{
	dev_dbg(dev, "clk_enable sysfs node not enabled in platform driver\n");

	return count;
}

static DEVICE_ATTR(clk_enable, S_IWUSR, NULL, clk_enable_set);

/*
 * Will try to select the set of pins (GPIOS) defined in a pin control node of
 * the device tree named @p name.
 *
 * The node can contain several eg. GPIOs that is controlled when selecting it.
 * The node may activate or deactivate the pins it contains, the action is
 * defined in the device tree node itself and not here. The states used
 * internally is fetched at probe time.
 *
 * @see pctl_names
 * @see fpc1020_probe
 */
static int select_pin_ctl(struct fpc1020_data *fpc1020, const char *name)
{
	size_t i;
	int rc;
	struct device *dev = fpc1020->dev;
	dev_dbg(dev, "fpc %s --->: enter! \n", __func__);

	for (i = 0; i < ARRAY_SIZE(pctl_names); i++) {
		const char *n = pctl_names[i];

		if (!memcmp(n, name, strlen(n))) {
			rc = pinctrl_select_state(fpc1020->fingerprint_pinctrl,
						  fpc1020->pinctrl_state[i]);
			if (rc)
				dev_err(dev, "fpc %s: cannot select '%s'\n",
					__func__, name);
			else
				dev_dbg(dev, "fpc %s: selected '%s'\n",
					__func__, name);
			goto exit;
		}
	}

	rc = -EINVAL;
	dev_err(dev, "%s:'%s' not found gpio\n", __func__, name);

exit:
	return rc;
}

static ssize_t pinctl_set(struct device *dev,
			  struct device_attribute *attr, const char *buf,
			  size_t count)
{
	struct fpc1020_data *fpc1020 = dev_get_drvdata(dev);
	int rc;

	mutex_lock(&fpc1020->lock);
	rc = select_pin_ctl(fpc1020, buf);
	mutex_unlock(&fpc1020->lock);

	return rc ? rc : count;
}

static DEVICE_ATTR(pinctl_set, S_IWUSR, NULL, pinctl_set);

static ssize_t regulator_enable_set(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct fpc1020_data *fpc1020 = dev_get_drvdata(dev);
	char op;
	char name[16];
	int rc;
	bool enable;

	if (NUM_PARAMS_REG_ENABLE_SET != sscanf(buf, "%15[^,],%c", name, &op))
		return -EINVAL;
	if (op == 'e')
		enable = true;
	else if (op == 'd')
		enable = false;
	else
		return -EINVAL;

	mutex_lock(&fpc1020->lock);
	rc = vreg_setup(fpc1020, name, enable);
	mutex_unlock(&fpc1020->lock);

	return rc ? rc : count;
}

static DEVICE_ATTR(regulator_enable, S_IWUSR, NULL, regulator_enable_set);

static int hw_reset(struct fpc1020_data *fpc1020)
{
	int irq_gpio;
	int rc;
	struct device *dev = fpc1020->dev;

	dev_dbg(dev, "fpc %s --->: enter! \n", __func__);

	rc = select_pin_ctl(fpc1020, "fpc1020_reset_active");
	if (rc)
		goto exit;
	usleep_range(RESET_HIGH_SLEEP1_MIN_US, RESET_HIGH_SLEEP1_MAX_US);

	rc = select_pin_ctl(fpc1020, "fpc1020_reset_reset");
	if (rc)
		goto exit;
	usleep_range(RESET_LOW_SLEEP_MIN_US, RESET_LOW_SLEEP_MAX_US);

	rc = select_pin_ctl(fpc1020, "fpc1020_reset_active");
	if (rc)
		goto exit;
	usleep_range(RESET_HIGH_SLEEP2_MIN_US, RESET_HIGH_SLEEP2_MAX_US);

	irq_gpio = gpio_get_value(fpc1020->irq_gpio);
	dev_info(dev, "IRQ after reset %d\n", irq_gpio);

exit:
	dev_dbg(dev, "fpc %s <---: exit! \n", __func__);
	return rc;
}

static ssize_t hw_reset_set(struct device *dev,
			    struct device_attribute *attr, const char *buf,
			    size_t count)
{
	int rc;
	struct fpc1020_data *fpc1020 = dev_get_drvdata(dev);

	if (!strncmp(buf, "reset", strlen("reset"))) {
		mutex_lock(&fpc1020->lock);
		rc = hw_reset(fpc1020);
		mutex_unlock(&fpc1020->lock);
	} else {
		return -EINVAL;
	}

	return rc ? rc : count;
}

static DEVICE_ATTR(hw_reset, S_IWUSR, NULL, hw_reset_set);

/*
 * Will setup GPIOs, and regulators to correctly initialize the touch sensor to
 * be ready for work.
 *
 * In the correct order according to the sensor spec this function will
 * enable/disable regulators, and reset line, all to set the sensor in a
 * correct power on or off state "electrical" wise.
 *
 * @see  device_prepare_set
 * @note This function will not send any commands to the sensor it will only
 *       control it "electrically".
 */
static int device_prepare(struct fpc1020_data *fpc1020, bool enable)
{
	int rc = 0, undo;

	mutex_lock(&fpc1020->lock);
	if (enable == fpc1020->prepared &&
	    (enable || !fpc1020->supply_enabled))
		goto out;
	if (enable) {
		rc = irq_setup(fpc1020, true);
		if (rc)
			goto out;
		rc = select_pin_ctl(fpc1020, "fpc1020_reset_reset");
		if (rc)
			goto undo_wake;
		if (fpc1020->power_cfg == 1) {
			if (!fpc1020->vreg) {
				rc = -ENODEV;
				goto undo_wake;
			}
			if (!fpc1020->supply_enabled) {
				rc = regulator_enable(fpc1020->vreg);
				if (rc)
					goto undo_wake;
				fpc1020->supply_enabled = true;
			}
		} else {
			rc = vreg_setup(fpc1020, "vdd_ana", true);
			if (rc)
				goto undo_wake;
		}
		usleep_range(PWR_ON_SLEEP_MIN_US, PWR_ON_SLEEP_MAX_US);
		rc = hw_reset(fpc1020);
		if (rc)
			goto undo_power;
		WRITE_ONCE(fpc1020->prepared, true);
		goto out;
	}

	rc = irq_setup(fpc1020, false);
	if (rc)
		goto out;
	rc = select_pin_ctl(fpc1020, "fpc1020_reset_reset");
	if (rc)
		goto restore_wake;
	usleep_range(PWR_ON_SLEEP_MIN_US, PWR_ON_SLEEP_MAX_US);
	if (fpc1020->supply_enabled) {
		rc = regulator_disable(fpc1020->vreg);
		if (!rc)
			fpc1020->supply_enabled = false;
	} else {
		rc = vreg_setup(fpc1020, "vdd_ana", false);
	}
	if (rc)
		goto restore_wake;
	WRITE_ONCE(fpc1020->prepared, false);
	goto out;
restore_wake:
	undo = irq_setup(fpc1020, true);
	if (undo)
		dev_err(fpc1020->dev, "IRQ wake rollback failed: %d\n", undo);
	goto out;
undo_power:
	if (fpc1020->supply_enabled) {
		undo = regulator_disable(fpc1020->vreg);
		if (!undo)
			fpc1020->supply_enabled = false;
	} else {
		undo = vreg_setup(fpc1020, "vdd_ana", false);
	}
	if (undo)
		dev_err(fpc1020->dev, "supply rollback failed: %d\n", undo);
undo_wake:
	undo = irq_setup(fpc1020, false);
	if (undo)
		dev_err(fpc1020->dev, "IRQ wake rollback failed: %d\n", undo);
out:
	mutex_unlock(&fpc1020->lock);
	return rc;
}

/*
 * sysfs node to enable/disable (power up/power down) the touch sensor
 *
 * @see device_prepare
 */
static ssize_t device_prepare_set(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	int rc;
	struct fpc1020_data *fpc1020 = dev_get_drvdata(dev);

	if (!strncmp(buf, "enable", strlen("enable")))
		rc = device_prepare(fpc1020, true);
	else if (!strncmp(buf, "disable", strlen("disable")))
		rc = device_prepare(fpc1020, false);
	else
		return -EINVAL;

	return rc ? rc : count;
}

static DEVICE_ATTR(device_prepare, S_IWUSR, NULL, device_prepare_set);

/*
 * sysfs node for controlling whether the driver is allowed
 * to wake up the platform on interrupt.
 */
static ssize_t wakeup_enable_set(struct device *dev,
				 struct device_attribute *attr, const char *buf,
				 size_t count)
{
	struct fpc1020_data *fpc1020 = dev_get_drvdata(dev);
	ssize_t ret = count;

	mutex_lock(&fpc1020->lock);
/*
	if (!strncmp(buf, "enable", strlen("enable")))
		atomic_set(&fpc1020->wakeup_enabled, 1);
	else if (!strncmp(buf, "disable", strlen("disable")))
		atomic_set(&fpc1020->wakeup_enabled, 0);
	else
		ret = -EINVAL;
*/
	mutex_unlock(&fpc1020->lock);

	return ret;
}

static DEVICE_ATTR(wakeup_enable, S_IWUSR, NULL, wakeup_enable_set);

/*
 * sysfs node for controlling the wakelock.
 */
static ssize_t handle_wakelock_cmd(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct fpc1020_data *fpc1020 = dev_get_drvdata(dev);
	ssize_t ret = count;

	mutex_lock(&fpc1020->lock);
	if (!strncmp(buf, RELEASE_WAKELOCK_W_V,
		     min(count, strlen(RELEASE_WAKELOCK_W_V)))) {
		if (fpc1020->nbr_irqs_received_counter_start ==
		    atomic_read(&fpc1020->nbr_irqs_received)) {
			__pm_relax(fpc1020->ttw_wl);
		} else {
			dev_dbg(dev, "Ignore releasing of wakelock %d != %d",
				fpc1020->nbr_irqs_received_counter_start,
				atomic_read(&fpc1020->nbr_irqs_received));
		}
	} else if (!strncmp(buf, RELEASE_WAKELOCK, min(count,
						       strlen
						       (RELEASE_WAKELOCK)))) {
		__pm_relax(fpc1020->ttw_wl);
	} else if (!strncmp(buf, START_IRQS_RECEIVED_CNT,
			    min(count, strlen(START_IRQS_RECEIVED_CNT)))) {
		fpc1020->nbr_irqs_received_counter_start =
		    atomic_read(&fpc1020->nbr_irqs_received);
	} else
		ret = -EINVAL;
	mutex_unlock(&fpc1020->lock);

	return ret;
}

static DEVICE_ATTR(handle_wakelock, S_IWUSR, NULL, handle_wakelock_cmd);

/*
 * sysf node to check the interrupt status of the sensor, the interrupt
 * handler should perform sysf_notify to allow userland to poll the node.
 */
static ssize_t irq_get(struct device *dev,
		       struct device_attribute *attr, char *buf)
{
	struct fpc1020_data *fpc1020 = dev_get_drvdata(dev);
	int irq = gpio_get_value(fpc1020->irq_gpio);

	return scnprintf(buf, PAGE_SIZE, "%i\n", irq);
}

/*
 * writing to the irq node will just drop a printk message
 * and return success, used for latency measurement.
 */
static ssize_t irq_ack(struct device *dev,
		       struct device_attribute *attr,
		       const char *buf, size_t count)
{
	struct fpc1020_data *fpc1020 = dev_get_drvdata(dev);

	dev_dbg(fpc1020->dev, "%s\n", __func__);

	return count;
}

static DEVICE_ATTR(irq, S_IRUSR | S_IWUSR, irq_get, irq_ack);

static ssize_t fingerdown_wait_set(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct fpc1020_data *fpc1020 = dev_get_drvdata(dev);

	dev_info(fpc1020->dev, "%s -> %s\n", __func__, buf);
	if (!strncmp(buf, "enable", strlen("enable")) && fpc1020->prepared)
		WRITE_ONCE(fpc1020->wait_finger_down, true);
	else if (!strncmp(buf, "disable", strlen("disable"))
		 && fpc1020->prepared)
		WRITE_ONCE(fpc1020->wait_finger_down, false);
	else
		return -EINVAL;

	return count;
}

static DEVICE_ATTR(fingerdown_wait, S_IWUSR, NULL, fingerdown_wait_set);

static ssize_t vendor_update(struct device *dev,
			     struct device_attribute *attr,
			     const char *buf, size_t count)
{
	/* Original compatibility attribute; no hardware operation is defined. */
	return count;
}

static DEVICE_ATTR(vendor, S_IWUSR, NULL, vendor_update);

static ssize_t irq_enable_set(struct device *dev,
			      struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct fpc1020_data *fpc1020 = dev_get_drvdata(dev);
	bool enable;
	int rc = 0;

	if (sysfs_streq(buf, "1"))
		enable = true;
	else if (sysfs_streq(buf, "0"))
		enable = false;
	else
		return -EINVAL;
	mutex_lock(&fpc1020->lock);
	if (!fpc1020->irq_requested) {
		rc = -ENODEV;
	} else if (enable != fpc1020->irq_enabled) {
		if (enable)
			enable_irq(gpio_to_irq(fpc1020->irq_gpio));
		else
			disable_irq(gpio_to_irq(fpc1020->irq_gpio));
		fpc1020->irq_enabled = enable;
	}
	mutex_unlock(&fpc1020->lock);
	return rc ? rc : count;
}

static DEVICE_ATTR(irq_enable, S_IWUSR | S_IRUSR | S_IRGRP | S_IWGRP, NULL,
		   irq_enable_set);

static ssize_t power_cfg_set(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	int rc = 0;
	struct fpc1020_data *fpc1020 = dev_get_drvdata(dev);

	mutex_lock(&fpc1020->lock);

	if (fpc1020->prepared || fpc1020->supply_enabled)
		rc = -EBUSY;
	else if (!strncmp(buf, "1V8", strlen("1V8")))
		fpc1020->power_cfg = 0;
	else if (!strncmp(buf, "3V3", strlen("3V3")))
		fpc1020->power_cfg = 1;
	else
		rc = -EINVAL;

	mutex_unlock(&fpc1020->lock);

	dev_info(fpc1020->dev, "fpc set power_cfg: %d, rc: %d\n", fpc1020->power_cfg, rc);

	return rc ? rc : count;
}

static DEVICE_ATTR(power_cfg, S_IWUSR, NULL, power_cfg_set);

static struct attribute *attributes[] = {
	&dev_attr_request_vreg.attr,
	&dev_attr_pinctl_set.attr,
	&dev_attr_device_prepare.attr,
	&dev_attr_regulator_enable.attr,
	&dev_attr_hw_reset.attr,
	&dev_attr_wakeup_enable.attr,
	&dev_attr_handle_wakelock.attr,
	&dev_attr_clk_enable.attr,
	&dev_attr_irq_enable.attr,
	&dev_attr_irq.attr,
	&dev_attr_vendor.attr,
	&dev_attr_fingerdown_wait.attr,
	&dev_attr_power_cfg.attr,
	NULL
};

static const struct attribute_group attribute_group = {
	.attrs = attributes,
};

#ifndef FPC_DRM_INTERFACE_WA
static void notification_work(struct work_struct *work)
{
	pr_info("%s: unblank\n", __func__);
	dsi_bridge_interface_enable(FP_UNLOCK_REJECTION_TIMEOUT);
}
#endif

static irqreturn_t fpc1020_irq_handler(int irq, void *handle)
{
	struct fpc1020_data *fpc1020 = handle;

	dev_dbg(fpc1020->dev, "%s\n", __func__);

	if (atomic_read(&fpc1020->wakeup_enabled)) {
		atomic_inc(&fpc1020->nbr_irqs_received);
		__pm_wakeup_event(fpc1020->ttw_wl, FPC_TTW_HOLD_TIME);
	}

	sysfs_notify(&fpc1020->dev->kobj, NULL, dev_attr_irq.attr.name);
	if (READ_ONCE(fpc1020->wait_finger_down) &&
	    READ_ONCE(fpc1020->fb_black) && READ_ONCE(fpc1020->prepared)) {
		pr_info("%s enter fingerdown & fb_black then schedule_work\n", __func__);
		WRITE_ONCE(fpc1020->wait_finger_down, false);
#ifndef FPC_DRM_INTERFACE_WA
		schedule_work(&fpc1020->work);
#endif
	}

	return IRQ_HANDLED;
}

static int fpc1020_request_named_gpio(struct fpc1020_data *fpc1020,
				      const char *label, int *gpio)
{
	int rc;
	struct device *dev = fpc1020->dev;
	struct device_node *np = dev->of_node;

	dev_dbg(dev, "fpc %s --->: enter!\n", __func__);

	rc = of_get_named_gpio(np, label, 0);

	if (rc < 0) {
		if (rc == -EPROBE_DEFER)
			return rc;
		dev_dbg(dev, "GPIO '%s' is absent: %d\n", label, rc);
		return FPC_GPIO_NO_DEFINED;
	}
	{
		int number = rc;

		rc = gpio_request(number, label);
		if (!rc)
			*gpio = number;
	}
	if (rc) {
		dev_err(dev, "failed to request gpio %d\n", *gpio);
		return rc;
	}

	dev_dbg(dev, "fpc %s <--- %s at %d\n", __func__, label, *gpio);

	return 0;
}

#ifndef FPC_DRM_INTERFACE_WA
static int fpc_fb_notif_callback(struct notifier_block *nb,
				 unsigned long val, void *data)
{
	struct fpc1020_data *fpc1020 = container_of(nb, struct fpc1020_data,
						    notifier);
	struct mi_disp_notifier *evdata = data;
	unsigned int blank;

	if (!fpc1020)
		return 0;

	if (val != MI_DISP_DPMS_EVENT || fpc1020->prepared == false)
		return 0;

	pr_debug("[info] %s value = %d\n", __func__, (int)val);

	if (evdata && evdata->data && val == MI_DISP_DPMS_EVENT) {
		blank = *(int *)(evdata->data);
		switch (blank) {
		case MI_DISP_DPMS_POWERDOWN:
			fpc1020->fb_black = true;
			break;
		case MI_DISP_DPMS_ON:
			fpc1020->fb_black = false;
			break;
		default:
			pr_debug("%s defalut\n", __func__);
			break;
		}
	}
	return NOTIFY_OK;
}

static struct notifier_block fpc_notif_block = {
	.notifier_call = fpc_fb_notif_callback,
};
#endif

static int fpc1020_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	int rc = 0;
	size_t i;

	struct device_node *np = dev->of_node;
	struct fpc1020_data *fpc1020 = devm_kzalloc(dev, sizeof(*fpc1020),
						    GFP_KERNEL);

	dev_info(dev, "fpc %s --->: enter! \n", __func__);

	if (!fpc1020) {
		dev_err(dev,
			"failed to allocate memory for struct fpc1020_data\n");
		rc = -ENOMEM;
		goto exit;
	}

	fpc1020->dev = dev;
	platform_set_drvdata(pdev, fpc1020);

	if (!np) {
		dev_err(dev, "no of node found\n");
		rc = -EINVAL;
		goto exit;
	}

	fpc1020->fingerprint_pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR(fpc1020->fingerprint_pinctrl)) {
		if (PTR_ERR(fpc1020->fingerprint_pinctrl) == -EPROBE_DEFER) {
			dev_info(dev, "pinctrl not ready\n");
			rc = -EPROBE_DEFER;
			goto exit;
		}
		dev_err(dev, "Target does not use pinctrl\n");
		fpc1020->fingerprint_pinctrl = NULL;
		rc = -EINVAL;
		goto exit;
	}

	for (i = 0; i < ARRAY_SIZE(fpc1020->pinctrl_state); i++) {
		const char *n = pctl_names[i];
		struct pinctrl_state *state =
		    pinctrl_lookup_state(fpc1020->fingerprint_pinctrl, n);
		if (IS_ERR(state)) {
			dev_err(dev, "cannot find '%s'\n", n);
			rc = -EINVAL;
			goto exit;
		}
		dev_info(dev, "found pin control %s\n", n);
		fpc1020->pinctrl_state[i] = state;
	}

	atomic_set(&fpc1020->wakeup_enabled, 1);

	fpc1020->irqf = IRQF_TRIGGER_RISING | IRQF_ONESHOT;
	fpc1020->irq_requested = false;
	fpc1020->gpios_requested = false;
	rc = device_init_wakeup(dev, true);
	if (rc)
		goto exit;
/*
	if (of_property_read_bool(dev->of_node, "fpc,enable-wakeup")) {
		irqf |= IRQF_NO_SUSPEND;
		device_init_wakeup(dev, 1);
	}
*/
	mutex_init(&fpc1020->lock);

	fpc1020->ttw_wl = wakeup_source_register(dev, "fpc_ttw_wl");
	if (!fpc1020->ttw_wl) {
		device_init_wakeup(dev, false);
		return -ENOMEM;
	}

	rc = reset_gpio_res(fpc1020);
	if (rc)
		goto err_wakeup;
	atomic_set(&fpc1020->nbr_irqs_received, 0);
	fpc1020->vreg = devm_regulator_get_optional(dev, "fp_vdd_vreg");
	if (IS_ERR(fpc1020->vreg)) {
		rc = PTR_ERR(fpc1020->vreg);
		fpc1020->vreg = NULL;
		if (rc != -ENODEV)
			goto err_wakeup;
	}

	if (of_property_read_bool(dev->of_node, "fpc,enable-on-boot")) {
		dev_info(dev, "Enabling hardware\n");
		rc = request_vreg_gpio(fpc1020, true);
		if (!rc)
			rc = device_prepare(fpc1020, true);
		if (rc)
			goto err_power;
	}

	fpc1020->fb_black = false;
	WRITE_ONCE(fpc1020->wait_finger_down, false);
#ifndef FPC_DRM_INTERFACE_WA
	INIT_WORK(&fpc1020->work, notification_work);
	fpc1020->notifier = fpc_notif_block;
	mi_disp_register_client(&fpc1020->notifier);
#endif

	rc = sysfs_create_group(&dev->kobj, &attribute_group);
	if (rc)
		goto err_power;
	dev_info(dev, "%s: ok\n", __func__);
	return 0;
err_power:
	device_prepare(fpc1020, false);
	request_vreg_gpio(fpc1020, false);
err_wakeup:
	wakeup_source_unregister(fpc1020->ttw_wl);
	device_init_wakeup(dev, false);
exit:
	return rc;
}

static void fpc1020_remove(struct platform_device *pdev)
{
	struct fpc1020_data *fpc1020 = platform_get_drvdata(pdev);
	int rc;

	sysfs_remove_group(&pdev->dev.kobj, &attribute_group);
	rc = device_prepare(fpc1020, false);
	if (rc)
		dev_err(&pdev->dev, "power-down failed: %d\n", rc);
	request_vreg_gpio(fpc1020, false);
	/* Free/synchronize the IRQ before releasing its wakeup-source state. */
	wakeup_source_unregister(fpc1020->ttw_wl);
	device_init_wakeup(&pdev->dev, false);
	mutex_destroy(&fpc1020->lock);
}

static struct of_device_id fpc1020_of_match[] = {
	{.compatible = "fpc,fpc1020",},
	{}
};

MODULE_DEVICE_TABLE(of, fpc1020_of_match);

static struct platform_driver fpc1020_driver = {
	.driver = {
		   .name = "fpc1020",
		   .suppress_bind_attrs = true,
		   .owner = THIS_MODULE,
		   .of_match_table = fpc1020_of_match,
		   },
	.probe = fpc1020_probe,
	.remove = fpc1020_remove,
};

static int __init fpc1020_init(void)
{
	int rc;

	rc = platform_driver_register(&fpc1020_driver);
	if (!rc)
		pr_info("%s OK\n", __func__);
	else
		pr_err("%s %d\n", __func__, rc);

	return rc;
}

static void __exit fpc1020_exit(void)
{
	pr_info("%s\n", __func__);
	platform_driver_unregister(&fpc1020_driver);
}

module_init(fpc1020_init);
module_exit(fpc1020_exit);

MODULE_LICENSE("GPL v2");
MODULE_AUTHOR("Aleksej Makarov");
MODULE_AUTHOR("Henrik Tillman <henrik.tillman@fingerprints.com>");
MODULE_DESCRIPTION("FPC1020 Fingerprint sensor device driver.");
