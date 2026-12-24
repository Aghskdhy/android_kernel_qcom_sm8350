// SPDX-License-Identifier: GPL-2.0-only
/*
 * WL2866D: four LDOs that supply the cameras of the POCO X3 NFC.
 *
 * Copyright (C) 2020 XiaoMi, Inc.
 *
 * The camera sensor drivers switch the outputs with the functions that this
 * driver exports.
 */

#include <linux/delay.h>
#include <linux/gpio.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of_gpio.h>
#include <linux/regulator/consumer.h>
#include <misc/wl2866d.h>

#define WL2866D_REG_DVDD1	0x03
#define WL2866D_REG_DVDD2	0x04
#define WL2866D_REG_AVDD1	0x05
#define WL2866D_REG_AVDD2	0x06
#define WL2866D_REG_ENABLE	0x0E

#define WL2866D_DVDD1		BIT(0)
#define WL2866D_DVDD2		BIT(1)
#define WL2866D_AVDD1		BIT(2)
#define WL2866D_AVDD2		BIT(3)
#define WL2866D_ALL		GENMASK(3, 0)

/* Value of the DVDD1 register after reset, and after the bootloader used it */
#define WL2866D_ID		0x64
#define WL2866D_ID1		0x55

#define WL2866D_RETRIES		2

#define VIN1_UV			1350000
#define VIN2_UV			3296000

struct wl2866d_chip {
	struct i2c_client *client;
	int en_gpio;
	struct regulator *vin1;
	struct regulator *vin2;
};

static const struct {
	u8 reg;
	u8 value;
} wl2866d_voltage[] = {
	{ WL2866D_REG_DVDD1, 0x55 },
	{ WL2866D_REG_DVDD2, 0x55 },
	{ WL2866D_REG_AVDD1, 0x80 },
	{ WL2866D_REG_AVDD2, 0x88 },
};

/* Outputs for each camera, the index is the camera ID */
static const u8 wl2866d_camera_outputs[] = {
	WL2866D_DVDD2 | WL2866D_AVDD2,	/* imx682 */
	WL2866D_AVDD1,			/* ov02b1b, gc02m1b */
	WL2866D_AVDD1,			/* s5k3t2 */
	WL2866D_DVDD1 | WL2866D_AVDD1,	/* hi1337 */
	WL2866D_AVDD1,			/* hi259 */
	WL2866D_DVDD1 | WL2866D_AVDD1,	/* hi847 */
};

/* Protects camera_chip and the enable register */
static DEFINE_MUTEX(wl2866d_lock);
static struct wl2866d_chip *camera_chip;

static int wl2866d_write(struct wl2866d_chip *chip, u8 reg, u8 value)
{
	int i, ret = -EIO;

	for (i = 0; i < WL2866D_RETRIES; i++) {
		if (i)
			msleep(2);
		ret = i2c_smbus_write_byte_data(chip->client, reg, value);
		if (ret >= 0)
			return 0;
	}
	dev_err(&chip->client->dev, "write 0x%02x failed: %d\n", reg, ret);
	return ret;
}

static int wl2866d_read(struct wl2866d_chip *chip, u8 reg)
{
	int i, ret = -EIO;

	for (i = 0; i < WL2866D_RETRIES; i++) {
		if (i)
			msleep(2);
		ret = i2c_smbus_read_byte_data(chip->client, reg);
		if (ret >= 0)
			return ret;
	}
	dev_err(&chip->client->dev, "read 0x%02x failed: %d\n", reg, ret);
	return ret;
}

/* Sets the voltage of the outputs in @on, then switches the outputs */
static int wl2866d_update(u8 off, u8 on)
{
	struct wl2866d_chip *chip;
	int i, ret;

	mutex_lock(&wl2866d_lock);
	chip = camera_chip;
	if (!chip) {
		ret = -ENODEV;
		goto unlock;
	}

	for (i = 0; i < ARRAY_SIZE(wl2866d_voltage); i++) {
		if (!(on & BIT(i)))
			continue;
		ret = wl2866d_write(chip, wl2866d_voltage[i].reg,
				    wl2866d_voltage[i].value);
		if (ret)
			goto unlock;
	}

	ret = wl2866d_read(chip, WL2866D_REG_ENABLE);
	if (ret >= 0)
		ret = wl2866d_write(chip, WL2866D_REG_ENABLE,
				    ((ret & ~off) | on) & WL2866D_ALL);
unlock:
	mutex_unlock(&wl2866d_lock);
	return ret;
}

int wl2866d_camera_power_up(uint16_t camera_id)
{
	if (camera_id >= ARRAY_SIZE(wl2866d_camera_outputs))
		return -EINVAL;
	return wl2866d_update(0, wl2866d_camera_outputs[camera_id]);
}
EXPORT_SYMBOL(wl2866d_camera_power_up);

int wl2866d_camera_power_down(uint16_t camera_id)
{
	if (camera_id >= ARRAY_SIZE(wl2866d_camera_outputs))
		return -EINVAL;
	return wl2866d_update(wl2866d_camera_outputs[camera_id], 0);
}
EXPORT_SYMBOL(wl2866d_camera_power_down);

int wl2866d_camera_power_up_all(void)
{
	return wl2866d_update(0, WL2866D_ALL);
}
EXPORT_SYMBOL(wl2866d_camera_power_up_all);

int wl2866d_camera_power_down_all(void)
{
	return wl2866d_update(WL2866D_ALL, 0);
}
EXPORT_SYMBOL(wl2866d_camera_power_down_all);

int wl2866d_camera_power_up_eeprom(void)
{
	return wl2866d_camera_power_up_all();
}
EXPORT_SYMBOL(wl2866d_camera_power_up_eeprom);

int wl2866d_camera_power_down_eeprom(void)
{
	return wl2866d_camera_power_down_all();
}
EXPORT_SYMBOL(wl2866d_camera_power_down_eeprom);

static int wl2866d_supply_on(struct regulator *reg, int uv)
{
	int ret;

	ret = regulator_set_voltage(reg, uv, uv);
	if (ret)
		return ret;
	ret = regulator_enable(reg);
	if (ret)
		regulator_set_voltage(reg, 0, uv);
	return ret;
}

static void wl2866d_supply_off(struct regulator *reg, int uv)
{
	regulator_disable(reg);
	regulator_set_voltage(reg, 0, uv);
}

static int wl2866d_power_on(struct wl2866d_chip *chip)
{
	struct device *dev = &chip->client->dev;
	int ret;

	ret = wl2866d_supply_on(chip->vin1, VIN1_UV);
	if (ret) {
		dev_err(dev, "vin1 failed: %d\n", ret);
		return ret;
	}
	ret = wl2866d_supply_on(chip->vin2, VIN2_UV);
	if (ret) {
		dev_err(dev, "vin2 failed: %d\n", ret);
		wl2866d_supply_off(chip->vin1, VIN1_UV);
		return ret;
	}

	/* The vendor kernel holds this pin low while the chip is in use */
	gpio_direction_output(chip->en_gpio, 0);
	return 0;
}

static void wl2866d_power_off(struct wl2866d_chip *chip)
{
	wl2866d_supply_off(chip->vin2, VIN2_UV);
	wl2866d_supply_off(chip->vin1, VIN1_UV);
}

static int wl2866d_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct wl2866d_chip *chip;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_BYTE_DATA))
		return -EIO;

	chip = devm_kzalloc(dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;
	chip->client = client;
	i2c_set_clientdata(client, chip);

	chip->vin1 = devm_regulator_get(dev, "vin1");
	if (IS_ERR(chip->vin1))
		return PTR_ERR(chip->vin1);
	chip->vin2 = devm_regulator_get(dev, "vin2");
	if (IS_ERR(chip->vin2))
		return PTR_ERR(chip->vin2);

	chip->en_gpio = of_get_named_gpio(dev->of_node, "en-gpio", 0);
	if (chip->en_gpio < 0)
		return chip->en_gpio;
	ret = devm_gpio_request(dev, chip->en_gpio, "wl2866d_en");
	if (ret)
		return ret;

	ret = wl2866d_power_on(chip);
	if (ret)
		return ret;
	msleep(20);

	ret = wl2866d_read(chip, WL2866D_REG_DVDD1);
	if (ret != WL2866D_ID && ret != WL2866D_ID1) {
		dev_err(dev, "chip not found, ID %d\n", ret);
		ret = -ENODEV;
		goto power_off;
	}
	dev_info(dev, "found, ID 0x%02x\n", ret);

	/* All outputs stay off until a camera needs them */
	ret = wl2866d_write(chip, WL2866D_REG_ENABLE, 0);
	if (ret)
		goto power_off;

	mutex_lock(&wl2866d_lock);
	camera_chip = chip;
	mutex_unlock(&wl2866d_lock);
	return 0;

power_off:
	wl2866d_power_off(chip);
	return ret;
}

static int wl2866d_remove(struct i2c_client *client)
{
	struct wl2866d_chip *chip = i2c_get_clientdata(client);

	mutex_lock(&wl2866d_lock);
	camera_chip = NULL;
	mutex_unlock(&wl2866d_lock);
	wl2866d_write(chip, WL2866D_REG_ENABLE, 0);
	wl2866d_power_off(chip);
	return 0;
}

static int __maybe_unused wl2866d_suspend(struct device *dev)
{
	struct wl2866d_chip *chip = dev_get_drvdata(dev);

	wl2866d_write(chip, WL2866D_REG_ENABLE, 0);
	wl2866d_power_off(chip);
	return 0;
}

static int __maybe_unused wl2866d_resume(struct device *dev)
{
	return wl2866d_power_on(dev_get_drvdata(dev));
}

static SIMPLE_DEV_PM_OPS(wl2866d_pm_ops, wl2866d_suspend, wl2866d_resume);

static const struct of_device_id wl2866d_of_match[] = {
	{ .compatible = "longcheer,wl2866d" },
	{ }
};
MODULE_DEVICE_TABLE(of, wl2866d_of_match);

static struct i2c_driver wl2866d_driver = {
	.driver = {
		.name = "wl2866d",
		.pm = &wl2866d_pm_ops,
		.of_match_table = wl2866d_of_match,
		.suppress_bind_attrs = true,
	},
	.probe_new = wl2866d_probe,
	.remove = wl2866d_remove,
};
module_i2c_driver(wl2866d_driver);

MODULE_DESCRIPTION("WL2866D camera regulator");
MODULE_AUTHOR("Li Wei <liwei6@longcheer.com>");
MODULE_LICENSE("GPL v2");
