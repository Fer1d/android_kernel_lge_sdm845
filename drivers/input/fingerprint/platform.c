#include <linux/delay.h>
#include <linux/of_gpio.h>
#include <linux/gpio.h>
#include <linux/platform_device.h>
#include <linux/spi/spi.h>

#include "gf_spi.h"

int gf_parse_dts(struct gf_dev *gf_dev)
{
	struct device *dev = &gf_dev->spi->dev;
	int rc;

	gf_dev->reset_gpio = of_get_named_gpio(dev->of_node, "goodix,gpio_reset", 0);
	if (gf_dev->reset_gpio < 0)
		return gf_dev->reset_gpio;
	rc = devm_gpio_request_one(dev, gf_dev->reset_gpio, GPIOF_OUT_INIT_HIGH,
				   "goodix_reset");
	if (rc)
		return rc;

	gf_dev->irq_gpio = of_get_named_gpio(dev->of_node, "goodix,gpio_irq", 0);
	if (gf_dev->irq_gpio < 0)
		return gf_dev->irq_gpio;
	rc = devm_gpio_request_one(dev, gf_dev->irq_gpio, GPIOF_IN, "goodix_irq");
	if (rc)
		return rc;

	return of_property_read_u32(dev->of_node, "gf,vddio-uV", &gf_dev->vddio_uV);
}

int gf_hw_reset(struct gf_dev *gf_dev, unsigned int delay_ms)
{
	int rc;

	rc = gpio_direction_output(gf_dev->reset_gpio, 1);
	if (rc)
		return rc;

	gpio_set_value(gf_dev->reset_gpio, 0);
	mdelay(3);
	gpio_set_value(gf_dev->reset_gpio, 1);
	mdelay(delay_ms);
	return 0;
}

int gf_irq_num(struct gf_dev *gf_dev)
{
	return gpio_to_irq(gf_dev->irq_gpio);
}
