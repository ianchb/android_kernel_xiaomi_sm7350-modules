/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef RENOIR_TOUCH_PANEL_H
#define RENOIR_TOUCH_PANEL_H

#include <linux/gpio/consumer.h>

static inline int renoir_touch_panel_matches(struct device *dev, bool goodix)
{
	struct gpio_desc *id;
	int value;

	id = gpiod_get(dev, "panel-id", GPIOD_IN);
	if (IS_ERR(id))
		return dev_err_probe(dev, PTR_ERR(id), "panel ID GPIO unavailable\n");
	value = gpiod_get_value_cansleep(id);
	gpiod_put(id);
	if (value < 0)
		return value;

	return !!value == goodix ? 0 : -ENODEV;
}

#endif
