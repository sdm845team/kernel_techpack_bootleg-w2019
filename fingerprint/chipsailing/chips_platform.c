// SPDX-License-Identifier: GPL-2.0
/*
 * GPIO handling of the QCOM flavour, matching the stock 8917 kernel:
 * cs,gpio-reset (output, high), cs,gpio-irq (input), cs,gpio-pwr (output,
 * high). The sensor stays powered.
 */
#include <linux/delay.h>
#include <linux/gpio.h>
#include <linux/of_gpio.h>
#include <linux/spi/spi.h>

#include "chips.h"

int chips_parse_dts(struct chips_data *chips_data)
{
	struct device_node *np = chips_data->spi->dev.of_node;
	int ret;

	chips_data->reset_gpio = of_get_named_gpio(np, "cs,gpio-reset", 0);
	chips_data->irq_gpio = of_get_named_gpio(np, "cs,gpio-irq", 0);
	chips_data->pwr_gpio = of_get_named_gpio(np, "cs,gpio-pwr", 0);
	if (!gpio_is_valid(chips_data->reset_gpio) ||
	    !gpio_is_valid(chips_data->irq_gpio))
		return -EINVAL;

	ret = gpio_request_one(chips_data->reset_gpio, GPIOF_OUT_INIT_HIGH,
			       "chips_data->reset");
	if (ret)
		goto err;

	ret = gpio_request_one(chips_data->irq_gpio, GPIOF_IN, "chips_data->irq");
	if (ret)
		goto err_irq;

	if (gpio_is_valid(chips_data->pwr_gpio)) {
		ret = gpio_request_one(chips_data->pwr_gpio, GPIOF_OUT_INIT_HIGH,
				       "chips_data->pwr");
		if (ret)
			goto err_pwr;
	}

	chips_data->irq = gpio_to_irq(chips_data->irq_gpio);
	if (chips_data->irq < 0) {
		ret = chips_data->irq;
		goto err_to_irq;
	}

	return 0;

err_to_irq:
	if (gpio_is_valid(chips_data->pwr_gpio))
		gpio_free(chips_data->pwr_gpio);
err_pwr:
	gpio_free(chips_data->irq_gpio);
err_irq:
	gpio_free(chips_data->reset_gpio);
err:
	chips_data->reset_gpio = chips_data->irq_gpio = chips_data->pwr_gpio = -EINVAL;
	return ret;
}

void chips_release_gpio(struct chips_data *chips_data)
{
	if (gpio_is_valid(chips_data->pwr_gpio))
		gpio_free(chips_data->pwr_gpio);
	if (gpio_is_valid(chips_data->irq_gpio))
		gpio_free(chips_data->irq_gpio);
	if (gpio_is_valid(chips_data->reset_gpio))
		gpio_free(chips_data->reset_gpio);
}

int chips_hw_reset(struct chips_data *chips_data, unsigned int delay_ms)
{
	unsigned int d = max(delay_ms, 1U);

	gpio_set_value(chips_data->reset_gpio, 1);
	mdelay(d);
	gpio_set_value(chips_data->reset_gpio, 0);
	mdelay(d);
	gpio_set_value(chips_data->reset_gpio, 1);
	mdelay(1);

	return 0;
}

int chips_set_reset_gpio(struct chips_data *chips_data, unsigned int level)
{
	gpio_set_value(chips_data->reset_gpio, !!level);
	return 0;
}
