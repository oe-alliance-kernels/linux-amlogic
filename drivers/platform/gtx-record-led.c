// SPDX-License-Identifier: GPL-2.0-only
/* Enigma2 LED0 patterns and the independent power-off preference. */
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/proc_fs.h>
#include <linux/reboot.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

struct gtx_record_led {
	struct led_classdev *red;
	struct delayed_work work;
	struct mutex lock;
	u32 pattern;
	unsigned int speed, phase;
	bool suspend_led, stopped;
};

static void gtx_led_step(struct work_struct *work)
{
	struct gtx_record_led *p = container_of(to_delayed_work(work),
						struct gtx_record_led, work);

	mutex_lock(&p->lock);
	if (!p->stopped) {
		led_set_brightness(p->red, p->pattern & BIT(p->phase) ? LED_FULL : LED_OFF);
		p->phase = (p->phase + 1) % 32;
		if (p->pattern && p->pattern != U32_MAX)
			schedule_delayed_work(&p->work, msecs_to_jiffies(p->speed * 25));
	}
	mutex_unlock(&p->lock);
}

enum gtx_led_control { PATTERN, SPEED, SUSPEND_LED };

struct gtx_led_control_data {
	struct gtx_record_led *panel;
	enum gtx_led_control kind;
};

static ssize_t gtx_led_read(struct file *file, char __user *buf, size_t count,
			    loff_t *offset)
{
	struct gtx_led_control_data *ctl = PDE_DATA(file_inode(file));
	struct gtx_record_led *p = ctl->panel;
	char text[16];
	int len;

	mutex_lock(&p->lock);
	if (ctl->kind == PATTERN)
		len = scnprintf(text, sizeof(text), "%08x\n", p->pattern);
	else if (ctl->kind == SPEED)
		len = scnprintf(text, sizeof(text), "%u\n", p->speed);
	else
		len = scnprintf(text, sizeof(text), "%s\n", p->suspend_led ? "on" : "off");
	mutex_unlock(&p->lock);
	return simple_read_from_buffer(buf, count, offset, text, len);
}

static ssize_t gtx_led_write(struct file *file, const char __user *buf, size_t count,
			     loff_t *offset)
{
	struct gtx_led_control_data *ctl = PDE_DATA(file_inode(file));
	struct gtx_record_led *p = ctl->panel;
	u32 value = 0;
	bool enabled = false;
	char text[16];

	if (!count || count >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, count))
		return -EFAULT;
	text[count] = 0;
	if (ctl->kind == SUSPEND_LED) {
		if (kstrtobool(text, &enabled))
			return -EINVAL;
	} else if (kstrtou32(text, ctl->kind == PATTERN ? 16 : 10, &value) ||
		   (ctl->kind == SPEED && (!value || value > 255))) {
		return -EINVAL;
	}
	mutex_lock(&p->lock);
	if (ctl->kind == SUSPEND_LED) {
		p->suspend_led = enabled;
	} else {
		if (ctl->kind == PATTERN)
			p->pattern = value;
		else
			p->speed = value;
		p->phase = 0;
		if (!p->stopped)
			mod_delayed_work(system_wq, &p->work, 0);
	}
	mutex_unlock(&p->lock);
	return count;
}

static const struct proc_ops gtx_led_ops = {
	.proc_read = gtx_led_read,
	.proc_write = gtx_led_write,
	.proc_lseek = default_llseek,
};

static void gtx_led_remove_proc(void *dir)
{
	proc_remove(dir);
}

static void gtx_led_stop(void *data)
{
	struct gtx_record_led *p = data;

	mutex_lock(&p->lock);
	p->stopped = true;
	mutex_unlock(&p->lock);
	cancel_delayed_work_sync(&p->work);
}

static int gtx_led_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	static const char * const names[] = {
		"stb/fp/led0_pattern", "stb/fp/led_pattern_speed", "stb/power/suspendled"
	};
	struct proc_dir_entry *entry;
	struct gtx_led_control_data *ctl;
	struct gtx_record_led *p;
	unsigned int i;
	int ret;

	p = devm_kzalloc(dev, sizeof(*p), GFP_KERNEL);
	ctl = devm_kcalloc(dev, ARRAY_SIZE(names), sizeof(*ctl), GFP_KERNEL);
	if (!p || !ctl)
		return -ENOMEM;
	p->red = devm_of_led_get(dev, 0);
	if (IS_ERR(p->red))
		return dev_err_probe(dev, PTR_ERR(p->red), "red LED\n");
	p->speed = 20;
	mutex_init(&p->lock);
	INIT_DELAYED_WORK(&p->work, gtx_led_step);
	ret = devm_add_action_or_reset(dev, gtx_led_stop, p);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		ctl[i].panel = p;
		ctl[i].kind = i;
		entry = proc_create_data(names[i], 0644, NULL, &gtx_led_ops, &ctl[i]);
		if (!entry)
			return -ENOMEM;
		ret = devm_add_action_or_reset(dev, gtx_led_remove_proc, entry);
		if (ret)
			return ret;
	}
	platform_set_drvdata(pdev, p);
	return 0;
}

static void gtx_led_shutdown(struct platform_device *pdev)
{
	struct gtx_record_led *p = platform_get_drvdata(pdev);

	gtx_led_stop(p);
	led_set_brightness(p->red, system_state == SYSTEM_POWER_OFF &&
			   p->suspend_led ? LED_FULL : LED_OFF);
}

static const struct of_device_id gtx_led_ids[] = {
	{ .compatible = "gtmedia,gtx-record-led" },
	{}
};
MODULE_DEVICE_TABLE(of, gtx_led_ids);

static struct platform_driver gtx_led_driver = {
	.probe = gtx_led_probe,
	.shutdown = gtx_led_shutdown,
	.driver = { .name = "gtx-record-led", .of_match_table = gtx_led_ids },
};
module_platform_driver(gtx_led_driver);
MODULE_LICENSE("GPL");
