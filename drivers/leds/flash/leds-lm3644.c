// SPDX-License-Identifier: GPL-2.0
/*
 * Flash and torch driver for the Texas Instruments LM3644 dual LED flash
 * driver. Both LED outputs drive one emitter and are always used together,
 * LED2 following the LED1 current.
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/led-class-flash.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/regmap.h>

#define LM3644_REG_ENABLE		0x01
#define LM3644_REG_LED1_FLASH		0x03
#define LM3644_REG_LED2_FLASH		0x04
#define LM3644_REG_LED1_TORCH		0x05
#define LM3644_REG_LED2_TORCH		0x06
#define LM3644_REG_TIMING		0x08
#define LM3644_REG_FLAGS1		0x0a
#define LM3644_REG_FLAGS2		0x0b
#define LM3644_REG_DEVICE_ID		0x0c

#define LM3644_DEVICE_ID		0x02
#define LM3644TT_DEVICE_ID		0x04

/* REG_ENABLE */
#define LM3644_LED1_EN			BIT(0)
#define LM3644_LED2_EN			BIT(1)
#define LM3644_MODE_MASK		GENMASK(3, 2)
#define LM3644_MODE_STANDBY		0
#define LM3644_MODE_TORCH		2
#define LM3644_MODE_FLASH		3
#define LM3644_ENABLE_MASK		(LM3644_MODE_MASK | LM3644_LED1_EN | \
					 LM3644_LED2_EN)

/* LED1 brightness registers: make LED2 follow LED1 */
#define LM3644_LED2_OVERRIDE		BIT(7)
#define LM3644_CURRENT_MASK		GENMASK(6, 0)

/* REG_TIMING */
#define LM3644_FLASH_TIMEOUT_MASK	GENMASK(3, 0)

/* REG_FLAGS1 */
#define LM3644_FLAG_UVLO		BIT(1)
#define LM3644_FLAG_THERMAL		BIT(2)
#define LM3644_FLAG_CURRENT_LIMIT	BIT(3)
#define LM3644_FLAG_SHORT		GENMASK(6, 4)

/* Per LED output, in microamperes */
#define LM3644_TORCH_MIN_UA		977
#define LM3644_TORCH_STEP_UA		1400
#define LM3644_TORCH_MAX_UA		(LM3644_TORCH_MIN_UA + 127 * LM3644_TORCH_STEP_UA)
#define LM3644_FLASH_MIN_UA		10900
#define LM3644_FLASH_STEP_UA		11725
#define LM3644_FLASH_MAX_UA		(LM3644_FLASH_MIN_UA + 127 * LM3644_FLASH_STEP_UA)

/* Flash timeout: 10 ms steps up to 80 ms, then 50 ms steps */
#define LM3644_TIMEOUT_MIN_US		10000
#define LM3644_TIMEOUT_XOVER_US		100000
#define LM3644_TIMEOUT_MAX_US		400000

struct lm3644 {
	struct led_classdev_flash fled_cdev;
	struct i2c_client *client;
	struct regmap *regmap;
	struct gpio_desc *enable_gpio;
	/* serialises register sequences */
	struct mutex lock;

	u32 torch_current_max;
	u32 flash_current_max;
	u32 flash_timeout_max;
	u32 flash_timeout;
};

static const struct regmap_config lm3644_regmap = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = LM3644_REG_DEVICE_ID,
};

static struct lm3644 *fled_cdev_to_lm3644(struct led_classdev_flash *fled_cdev)
{
	return container_of(fled_cdev, struct lm3644, fled_cdev);
}

static int lm3644_set_mode(struct lm3644 *lm, unsigned int mode)
{
	unsigned int val = 0;

	if (mode != LM3644_MODE_STANDBY)
		val = FIELD_PREP(LM3644_MODE_MASK, mode) | LM3644_LED1_EN |
		      LM3644_LED2_EN;

	return regmap_update_bits(lm->regmap, LM3644_REG_ENABLE,
				  LM3644_ENABLE_MASK, val);
}

static int lm3644_brightness_set(struct led_classdev *cdev,
				 enum led_brightness brightness)
{
	struct led_classdev_flash *fled_cdev = lcdev_to_flcdev(cdev);
	struct lm3644 *lm = fled_cdev_to_lm3644(fled_cdev);
	unsigned int code;
	int ret;

	guard(mutex)(&lm->lock);

	if (brightness == LED_OFF)
		return lm3644_set_mode(lm, LM3644_MODE_STANDBY);

	code = brightness - 1;

	ret = regmap_write(lm->regmap, LM3644_REG_LED1_TORCH,
			   code | LM3644_LED2_OVERRIDE);
	if (ret)
		return ret;

	ret = regmap_write(lm->regmap, LM3644_REG_LED2_TORCH, code);
	if (ret)
		return ret;

	return lm3644_set_mode(lm, LM3644_MODE_TORCH);
}

static int lm3644_flash_brightness_set(struct led_classdev_flash *fled_cdev,
				       u32 brightness)
{
	struct lm3644 *lm = fled_cdev_to_lm3644(fled_cdev);
	unsigned int code;
	int ret;

	code = (brightness - LM3644_FLASH_MIN_UA) / LM3644_FLASH_STEP_UA;

	guard(mutex)(&lm->lock);

	ret = regmap_write(lm->regmap, LM3644_REG_LED1_FLASH,
			   code | LM3644_LED2_OVERRIDE);
	if (ret)
		return ret;

	return regmap_write(lm->regmap, LM3644_REG_LED2_FLASH, code);
}

static int lm3644_timeout_set(struct led_classdev_flash *fled_cdev,
			      u32 timeout)
{
	struct lm3644 *lm = fled_cdev_to_lm3644(fled_cdev);
	unsigned int code;

	if (timeout < LM3644_TIMEOUT_XOVER_US)
		code = timeout / 10000 - 1;
	else
		code = (timeout - LM3644_TIMEOUT_XOVER_US) / 50000 + 8;

	guard(mutex)(&lm->lock);

	lm->flash_timeout = timeout;

	return regmap_update_bits(lm->regmap, LM3644_REG_TIMING,
				  LM3644_FLASH_TIMEOUT_MASK, code);
}

static int lm3644_strobe_set(struct led_classdev_flash *fled_cdev, bool state)
{
	struct lm3644 *lm = fled_cdev_to_lm3644(fled_cdev);

	guard(mutex)(&lm->lock);

	return lm3644_set_mode(lm, state ? LM3644_MODE_FLASH :
					   LM3644_MODE_STANDBY);
}

static int lm3644_strobe_get(struct led_classdev_flash *fled_cdev, bool *state)
{
	struct lm3644 *lm = fled_cdev_to_lm3644(fled_cdev);
	unsigned int val;
	int ret;

	guard(mutex)(&lm->lock);

	ret = regmap_read(lm->regmap, LM3644_REG_ENABLE, &val);
	if (ret)
		return ret;

	*state = FIELD_GET(LM3644_MODE_MASK, val) == LM3644_MODE_FLASH;

	return 0;
}

static int lm3644_fault_get(struct led_classdev_flash *fled_cdev, u32 *fault)
{
	struct lm3644 *lm = fled_cdev_to_lm3644(fled_cdev);
	unsigned int flags;
	int ret;

	guard(mutex)(&lm->lock);

	ret = regmap_read(lm->regmap, LM3644_REG_FLAGS1, &flags);
	if (ret)
		return ret;

	*fault = 0;
	if (flags & LM3644_FLAG_UVLO)
		*fault |= LED_FAULT_UNDER_VOLTAGE;
	if (flags & LM3644_FLAG_THERMAL)
		*fault |= LED_FAULT_OVER_TEMPERATURE;
	if (flags & LM3644_FLAG_CURRENT_LIMIT)
		*fault |= LED_FAULT_OVER_CURRENT;
	if (flags & LM3644_FLAG_SHORT)
		*fault |= LED_FAULT_SHORT_CIRCUIT;

	/* Reading the second flags register clears the remaining flags */
	return regmap_read(lm->regmap, LM3644_REG_FLAGS2, &flags);
}

static const struct led_flash_ops lm3644_flash_ops = {
	.flash_brightness_set	= lm3644_flash_brightness_set,
	.strobe_set		= lm3644_strobe_set,
	.strobe_get		= lm3644_strobe_get,
	.timeout_set		= lm3644_timeout_set,
	.fault_get		= lm3644_fault_get,
};

static int lm3644_parse_dt(struct lm3644 *lm, struct fwnode_handle **child)
{
	struct device *dev = &lm->client->dev;
	struct fwnode_handle *node;
	int ret;

	node = device_get_next_child_node(dev, NULL);
	if (!node)
		return dev_err_probe(dev, -ENODEV, "no LED child node\n");

	ret = fwnode_property_read_u32(node, "led-max-microamp",
				       &lm->torch_current_max);
	if (ret)
		goto err_put;
	lm->torch_current_max = clamp(lm->torch_current_max,
				      LM3644_TORCH_MIN_UA, LM3644_TORCH_MAX_UA);

	ret = fwnode_property_read_u32(node, "flash-max-microamp",
				       &lm->flash_current_max);
	if (ret)
		goto err_put;
	lm->flash_current_max = clamp(lm->flash_current_max,
				      LM3644_FLASH_MIN_UA, LM3644_FLASH_MAX_UA);

	ret = fwnode_property_read_u32(node, "flash-max-timeout-us",
				       &lm->flash_timeout_max);
	if (ret)
		goto err_put;
	lm->flash_timeout_max = clamp(lm->flash_timeout_max,
				      LM3644_TIMEOUT_MIN_US,
				      LM3644_TIMEOUT_MAX_US);

	*child = node;
	return 0;

err_put:
	fwnode_handle_put(node);
	return dev_err_probe(dev, ret, "missing LED current or timeout limit\n");
}

static int lm3644_register_led(struct lm3644 *lm, struct fwnode_handle *child)
{
	struct led_classdev_flash *fled_cdev = &lm->fled_cdev;
	struct led_classdev *led_cdev = &fled_cdev->led_cdev;
	struct led_init_data init_data = {
		.fwnode = child,
		.devicename = lm->client->name,
		.default_label = "flash",
	};
	struct led_flash_setting *s;

	fled_cdev->ops = &lm3644_flash_ops;

	s = &fled_cdev->timeout;
	s->min = LM3644_TIMEOUT_MIN_US;
	s->max = lm->flash_timeout_max;
	s->step = 10000;
	s->val = lm->flash_timeout_max;

	s = &fled_cdev->brightness;
	s->min = LM3644_FLASH_MIN_UA;
	s->max = lm->flash_current_max;
	s->step = LM3644_FLASH_STEP_UA;
	s->val = LM3644_FLASH_MIN_UA;

	led_cdev->brightness_set_blocking = lm3644_brightness_set;
	led_cdev->max_brightness = (lm->torch_current_max - LM3644_TORCH_MIN_UA) /
				   LM3644_TORCH_STEP_UA + 1;
	led_cdev->flags |= LED_DEV_CAP_FLASH;

	return devm_led_classdev_flash_register_ext(&lm->client->dev, fled_cdev,
						    &init_data);
}

static void lm3644_power_off(void *data)
{
	struct lm3644 *lm = data;

	lm3644_set_mode(lm, LM3644_MODE_STANDBY);
	gpiod_set_value_cansleep(lm->enable_gpio, 0);
}

static int lm3644_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct fwnode_handle *child;
	struct lm3644 *lm;
	unsigned int id;
	int ret;

	lm = devm_kzalloc(dev, sizeof(*lm), GFP_KERNEL);
	if (!lm)
		return -ENOMEM;

	lm->client = client;
	i2c_set_clientdata(client, lm);

	ret = devm_mutex_init(dev, &lm->lock);
	if (ret)
		return ret;

	lm->enable_gpio = devm_gpiod_get_optional(dev, "enable", GPIOD_OUT_HIGH);
	if (IS_ERR(lm->enable_gpio))
		return dev_err_probe(dev, PTR_ERR(lm->enable_gpio),
				     "failed to get enable GPIO\n");
	if (lm->enable_gpio)
		usleep_range(10000, 11000);

	lm->regmap = devm_regmap_init_i2c(client, &lm3644_regmap);
	if (IS_ERR(lm->regmap))
		return dev_err_probe(dev, PTR_ERR(lm->regmap),
				     "failed to init regmap\n");

	ret = regmap_read(lm->regmap, LM3644_REG_DEVICE_ID, &id);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read device ID\n");
	if (id != LM3644_DEVICE_ID && id != LM3644TT_DEVICE_ID)
		return dev_err_probe(dev, -ENODEV, "unknown device ID 0x%02x\n",
				     id);

	ret = lm3644_set_mode(lm, LM3644_MODE_STANDBY);
	if (ret)
		return ret;

	/* Runs after the LED class device has been unregistered */
	ret = devm_add_action_or_reset(dev, lm3644_power_off, lm);
	if (ret)
		return ret;

	ret = lm3644_parse_dt(lm, &child);
	if (ret)
		return ret;

	ret = lm3644_register_led(lm, child);
	fwnode_handle_put(child);

	return ret;
}

static const struct i2c_device_id lm3644_id[] = {
	{ "lm3644" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, lm3644_id);

static const struct of_device_id lm3644_of_match[] = {
	{ .compatible = "ti,lm3644" },
	{ }
};
MODULE_DEVICE_TABLE(of, lm3644_of_match);

static struct i2c_driver lm3644_driver = {
	.driver = {
		.name = "lm3644",
		.of_match_table = lm3644_of_match,
	},
	.probe = lm3644_probe,
	.id_table = lm3644_id,
};
module_i2c_driver(lm3644_driver);

MODULE_DESCRIPTION("Texas Instruments LM3644 flash LED driver");
MODULE_LICENSE("GPL");
