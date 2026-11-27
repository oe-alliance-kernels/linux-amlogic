// SPDX-License-Identifier: GPL-2.0-only
/* Two-wire GTX fan. Use both SM1 sensors without replacing their governors. */
#include <linux/gpio/consumer.h>
#include <linux/hwmon.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/thermal.h>
#include <linux/workqueue.h>

struct gtx_fan {
	struct gpio_desc *power;
	struct delayed_work poll;
	struct mutex lock;
	long start_temp, stop_temp;
	bool running;
};

static int gtx_fan_temperature(long *hottest)
{
	static const char * const sensors[] = { "soc_thermal", "ddr_thermal" };
	struct thermal_zone_device *zone;
	unsigned int i;
	int temp, ret;

	*hottest = THERMAL_TEMP_INVALID;
	for (i = 0; i < ARRAY_SIZE(sensors); i++) {
		zone = thermal_zone_get_zone_by_name(sensors[i]);
		if (IS_ERR(zone))
			return PTR_ERR(zone);
		ret = thermal_zone_get_temp(zone, &temp);
		if (ret || temp == THERMAL_TEMP_INVALID)
			return ret ? ret : -ENODATA;
		*hottest = max(*hottest, (long)temp);
	}
	return 0;
}

static void gtx_fan_power(struct gtx_fan *fan, bool on)
{
	gpiod_set_value_cansleep(fan->power, on);
	fan->running = on;
}

static void gtx_fan_poll(struct work_struct *work)
{
	struct gtx_fan *fan = container_of(to_delayed_work(work), struct gtx_fan, poll);
	long temp;
	int ret = gtx_fan_temperature(&temp);

	mutex_lock(&fan->lock);
	if (ret || temp >= fan->start_temp)
		gtx_fan_power(fan, true);
	else if (temp < fan->stop_temp)
		gtx_fan_power(fan, false);
	mutex_unlock(&fan->lock);
	schedule_delayed_work(&fan->poll, msecs_to_jiffies(2000));
}

static umode_t gtx_fan_visible(const void *data, enum hwmon_sensor_types type,
			       u32 attr, int channel)
{
	if (type == hwmon_temp && (attr == hwmon_temp_max || attr == hwmon_temp_max_hyst))
		return 0644;
	return 0444;
}

static int gtx_fan_read(struct device *dev, enum hwmon_sensor_types type,
			u32 attr, int channel, long *value)
{
	struct gtx_fan *fan = dev_get_drvdata(dev);

	if (type == hwmon_temp && attr == hwmon_temp_input)
		return gtx_fan_temperature(value);
	mutex_lock(&fan->lock);
	if (type == hwmon_pwm)
		*value = attr == hwmon_pwm_enable ? 2 : (fan->running ? 255 : 0);
	else
		*value = attr == hwmon_temp_max ? fan->start_temp : fan->stop_temp;
	mutex_unlock(&fan->lock);
	return 0;
}

static int gtx_fan_write(struct device *dev, enum hwmon_sensor_types type,
			 u32 attr, int channel, long value)
{
	struct gtx_fan *fan = dev_get_drvdata(dev);
	int ret = 0;

	mutex_lock(&fan->lock);
	if (type == hwmon_temp && attr == hwmon_temp_max && value > fan->stop_temp)
		fan->start_temp = value;
	else if (type == hwmon_temp && attr == hwmon_temp_max_hyst && value < fan->start_temp)
		fan->stop_temp = value;
	else
		ret = -EINVAL;
	mutex_unlock(&fan->lock);
	return ret;
}

static const struct hwmon_ops gtx_fan_ops = {
	.is_visible = gtx_fan_visible,
	.read = gtx_fan_read,
	.write = gtx_fan_write,
};

static const struct hwmon_channel_info *gtx_fan_channels[] = {
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT | HWMON_T_MAX | HWMON_T_MAX_HYST),
	HWMON_CHANNEL_INFO(pwm, HWMON_PWM_INPUT | HWMON_PWM_ENABLE),
	NULL
};

static const struct hwmon_chip_info gtx_fan_chip = {
	.ops = &gtx_fan_ops,
	.info = gtx_fan_channels,
};

static void gtx_fan_quiesce(struct gtx_fan *fan, bool on)
{
	cancel_delayed_work_sync(&fan->poll);
	mutex_lock(&fan->lock);
	gtx_fan_power(fan, on);
	mutex_unlock(&fan->lock);
}

static int gtx_fan_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev, *hwmon;
	struct gtx_fan *fan = devm_kzalloc(dev, sizeof(*fan), GFP_KERNEL);

	if (!fan)
		return -ENOMEM;
	fan->power = devm_gpiod_get(dev, "power", GPIOD_OUT_HIGH);
	if (IS_ERR(fan->power))
		return dev_err_probe(dev, PTR_ERR(fan->power), "fan GPIO\n");
	fan->running = true;
	fan->start_temp = 50000;
	fan->stop_temp = 45000;
	mutex_init(&fan->lock);
	INIT_DELAYED_WORK(&fan->poll, gtx_fan_poll);
	platform_set_drvdata(pdev, fan);
	hwmon = devm_hwmon_device_register_with_info(dev, "gtx_fan", fan, &gtx_fan_chip, NULL);
	if (IS_ERR(hwmon))
		return PTR_ERR(hwmon);
	schedule_delayed_work(&fan->poll, 0);
	return 0;
}

static int gtx_fan_remove(struct platform_device *pdev)
{
	gtx_fan_quiesce(platform_get_drvdata(pdev), true);
	return 0;
}

static void gtx_fan_shutdown(struct platform_device *pdev)
{
	gtx_fan_quiesce(platform_get_drvdata(pdev), false);
}

static int __maybe_unused gtx_fan_suspend(struct device *dev)
{
	gtx_fan_quiesce(dev_get_drvdata(dev), false);
	return 0;
}

static int __maybe_unused gtx_fan_resume(struct device *dev)
{
	struct gtx_fan *fan = dev_get_drvdata(dev);

	schedule_delayed_work(&fan->poll, 0);
	return 0;
}

static SIMPLE_DEV_PM_OPS(gtx_fan_pm, gtx_fan_suspend, gtx_fan_resume);
static const struct of_device_id gtx_fan_ids[] = {
	{ .compatible = "gtmedia,gtx-combo-fan" },
	{}
};
MODULE_DEVICE_TABLE(of, gtx_fan_ids);

static struct platform_driver gtx_fan_driver = {
	.probe = gtx_fan_probe,
	.remove = gtx_fan_remove,
	.shutdown = gtx_fan_shutdown,
	.driver = { .name = "gtx-fan", .of_match_table = gtx_fan_ids, .pm = &gtx_fan_pm },
};
module_platform_driver(gtx_fan_driver);
MODULE_LICENSE("GPL");
