// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm QPNP PMIC MPP current-sink LED (manual mode only)
 *
 * Minimal port of the MPP / manual-mode path of the OnePlus 4.4
 * drivers/leds/leds-qpnp.c (qpnp_get_config_mpp, qpnp_mpp_init,
 * qpnp_mpp_set). It drives the capacitive key backlight, a current sink
 * on PMI8994 MPP4. The register offsets, masks and values are the 4.4 ones;
 * the maximum current is the DT qcom,max-current (40 mA at most, the 4.4
 * limit) and brightness is the sink current in mA, rounded down to 5 mA.
 *
 * Copyright (c) 2012-2016, The Linux Foundation. All rights reserved.
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/of.h>
#include <linux/leds.h>
#include <linux/mutex.h>

#define LED_MPP_MODE_CTRL(base)		((base) + 0x40)
#define LED_MPP_VIN_CTRL(base)		((base) + 0x41)
#define LED_MPP_EN_CTRL(base)		((base) + 0x46)
#define LED_MPP_SINK_CTRL(base)		((base) + 0x4C)

#define LED_MPP_CURRENT_MIN		5
#define LED_MPP_CURRENT_MAX		40
#define LED_MPP_VIN_CTRL_DEFAULT	0
#define LED_MPP_CURRENT_PER_SETTING	5
#define LED_MPP_SOURCE_SEL_DEFAULT	0x01	/* LED_MPP_MODE_ENABLE */

#define LED_MPP_SINK_MASK		0x07
#define LED_MPP_MODE_MASK		0x7F
#define LED_MPP_VIN_MASK		0x03
#define LED_MPP_EN_MASK			0x80
#define LED_MPP_SRC_MASK		0x0F
#define LED_MPP_MODE_CTRL_MASK		0x70

#define LED_MPP_MODE_SINK		(0x06 << 4)
#define LED_MPP_MODE_DISABLE		0x00
#define LED_MPP_EN_ENABLE		0x80
#define LED_MPP_EN_DISABLE		0x00

struct qpnp_mpp_led {
	struct platform_device *pdev;
	struct regmap *regmap;
	struct led_classdev cdev;
	struct mutex lock;
	u16 base;
	u32 max_current;
	u8 current_setting;
	u8 source_sel;
	u8 mode_ctrl;
	u8 vin_ctrl;
	u8 min_brightness;
};

static int qpnp_mpp_led_write(struct qpnp_mpp_led *led, u16 addr, u8 mask,
			      u8 val)
{
	int rc = regmap_update_bits(led->regmap, addr, mask, val);

	if (rc)
		dev_err(&led->pdev->dev,
			"Unable to regmap_update_bits to addr=%x, rc(%d)\n",
			addr, rc);
	return rc;
}

static int qpnp_mpp_led_set(struct led_classdev *cdev,
			    enum led_brightness value)
{
	struct qpnp_mpp_led *led = container_of(cdev, struct qpnp_mpp_led,
						cdev);
	u8 val;
	int rc;

	if (value > led->cdev.max_brightness)
		value = led->cdev.max_brightness;

	mutex_lock(&led->lock);

	if (value) {
		if (value < led->min_brightness)
			value = led->min_brightness;

		/*
		 * The PMIC sinks 5 mA - 40 mA in steps of 5 mA; round down to
		 * a supported value (never above max_brightness).
		 */
		if (value < LED_MPP_CURRENT_MIN)
			value = LED_MPP_CURRENT_MIN;
		else
			value = (value / LED_MPP_CURRENT_MIN) *
				LED_MPP_CURRENT_MIN;

		val = (value / LED_MPP_CURRENT_MIN) - 1;
		rc = qpnp_mpp_led_write(led, LED_MPP_SINK_CTRL(led->base),
					LED_MPP_SINK_MASK, val);
		if (rc)
			goto out;

		val = (led->source_sel & LED_MPP_SRC_MASK) |
		      (led->mode_ctrl & LED_MPP_MODE_CTRL_MASK);
		rc = qpnp_mpp_led_write(led, LED_MPP_MODE_CTRL(led->base),
					LED_MPP_MODE_MASK, val);
		if (rc)
			goto out;

		rc = qpnp_mpp_led_write(led, LED_MPP_EN_CTRL(led->base),
					LED_MPP_EN_MASK, LED_MPP_EN_ENABLE);
	} else {
		rc = qpnp_mpp_led_write(led, LED_MPP_MODE_CTRL(led->base),
					LED_MPP_MODE_MASK,
					LED_MPP_MODE_DISABLE);
		if (rc)
			goto out;

		rc = qpnp_mpp_led_write(led, LED_MPP_EN_CTRL(led->base),
					LED_MPP_EN_MASK, LED_MPP_EN_DISABLE);
	}
out:
	mutex_unlock(&led->lock);
	return rc;
}

static int qpnp_mpp_led_parse(struct qpnp_mpp_led *led,
			      struct device_node *node)
{
	struct device *dev = &led->pdev->dev;
	const char *str;
	u32 val;
	int rc;

	rc = of_property_read_string(node, "linux,name", &led->cdev.name);
	if (rc < 0) {
		dev_err(dev, "Failure reading led name, rc = %d\n", rc);
		return rc;
	}

	rc = of_property_read_u32(node, "qcom,max-current", &led->max_current);
	if (rc < 0) {
		dev_err(dev, "Failure reading max_current, rc = %d\n", rc);
		return rc;
	}
	if (led->max_current < LED_MPP_CURRENT_MIN ||
	    led->max_current > LED_MPP_CURRENT_MAX) {
		dev_err(dev, "max current for mpp is not valid\n");
		return -EINVAL;
	}

	/* Only the manual (constant current) mode is supported. */
	rc = of_property_read_string(node, "qcom,mode", &str);
	if (rc < 0 || strcmp(str, "manual")) {
		dev_err(dev, "Only qcom,mode = \"manual\" is supported\n");
		return -EINVAL;
	}

	led->cdev.default_trigger = "none";
	if (!of_property_read_string(node, "linux,default-trigger", &str))
		led->cdev.default_trigger = str;

	led->current_setting = LED_MPP_CURRENT_MIN;
	rc = of_property_read_u32(node, "qcom,current-setting", &val);
	if (!rc) {
		/* same clamping result as 4.4: never above the maximum */
		if (val < LED_MPP_CURRENT_MIN)
			val = LED_MPP_CURRENT_MIN;
		else if (val > LED_MPP_CURRENT_MAX)
			val = LED_MPP_CURRENT_MAX;
		if (val > led->max_current)
			val = led->max_current;
		led->current_setting = val;
	} else if (rc != -EINVAL) {
		return rc;
	}

	led->source_sel = LED_MPP_SOURCE_SEL_DEFAULT;
	rc = of_property_read_u32(node, "qcom,source-sel", &val);
	if (!rc)
		led->source_sel = val;
	else if (rc != -EINVAL)
		return rc;

	led->mode_ctrl = LED_MPP_MODE_SINK;
	rc = of_property_read_u32(node, "qcom,mode-ctrl", &val);
	if (!rc)
		led->mode_ctrl = val;
	else if (rc != -EINVAL)
		return rc;

	led->vin_ctrl = LED_MPP_VIN_CTRL_DEFAULT;
	rc = of_property_read_u32(node, "qcom,vin-ctrl", &val);
	if (!rc)
		led->vin_ctrl = val;
	else if (rc != -EINVAL)
		return rc;

	led->min_brightness = 0;
	rc = of_property_read_u32(node, "qcom,min-brightness", &val);
	if (!rc)
		led->min_brightness = val;
	else if (rc != -EINVAL)
		return rc;

	return 0;
}

static int qpnp_mpp_led_probe(struct platform_device *pdev)
{
	struct device_node *node = pdev->dev.of_node, *child;
	struct qpnp_mpp_led *led;
	u32 base;
	u8 val;
	int rc;

	child = of_get_next_available_child(node, NULL);
	if (!child) {
		dev_err(&pdev->dev, "No led child node\n");
		return -ENODEV;
	}

	led = devm_kzalloc(&pdev->dev, sizeof(*led), GFP_KERNEL);
	if (!led) {
		of_node_put(child);
		return -ENOMEM;
	}

	led->pdev = pdev;
	led->regmap = dev_get_regmap(pdev->dev.parent, NULL);
	if (!led->regmap) {
		dev_err(&pdev->dev, "Couldn't get parent's regmap\n");
		of_node_put(child);
		return -EINVAL;
	}

	rc = of_property_read_u32(node, "reg", &base);
	if (rc < 0) {
		dev_err(&pdev->dev, "Couldn't find reg, rc = %d\n", rc);
		of_node_put(child);
		return rc;
	}
	led->base = base;

	rc = qpnp_mpp_led_parse(led, child);
	of_node_put(child);
	if (rc)
		return rc;

	mutex_init(&led->lock);

	/* qpnp_mpp_init() of 4.4 */
	rc = qpnp_mpp_led_write(led, LED_MPP_VIN_CTRL(led->base),
				LED_MPP_VIN_MASK, led->vin_ctrl);
	if (rc)
		return rc;

	val = (led->current_setting / LED_MPP_CURRENT_PER_SETTING) - 1;
	rc = qpnp_mpp_led_write(led, LED_MPP_SINK_CTRL(led->base),
				LED_MPP_SINK_MASK, val);
	if (rc)
		return rc;

	led->cdev.max_brightness = led->max_current;
	led->cdev.brightness_set_blocking = qpnp_mpp_led_set;

	platform_set_drvdata(pdev, led);

	rc = devm_led_classdev_register(&pdev->dev, &led->cdev);
	if (rc)
		dev_err(&pdev->dev, "unable to register led, rc=%d\n", rc);
	return rc;
}

static int qpnp_mpp_led_remove(struct platform_device *pdev)
{
	struct qpnp_mpp_led *led = platform_get_drvdata(pdev);

	/* the class device is unregistered by devm; switch the sink off */
	qpnp_mpp_led_set(&led->cdev, LED_OFF);
	return 0;
}

static const struct of_device_id qpnp_mpp_led_match[] = {
	{ .compatible = "qcom,leds-qpnp-mpp", },
	{ },
};
MODULE_DEVICE_TABLE(of, qpnp_mpp_led_match);

static struct platform_driver qpnp_mpp_led_driver = {
	.driver = {
		.name = "qcom,leds-qpnp-mpp",
		.of_match_table = qpnp_mpp_led_match,
	},
	.probe = qpnp_mpp_led_probe,
	.remove = qpnp_mpp_led_remove,
};
module_platform_driver(qpnp_mpp_led_driver);

MODULE_DESCRIPTION("QPNP PMIC MPP current sink LED (manual mode)");
MODULE_LICENSE("GPL v2");
