// SPDX-License-Identifier: GPL-2.0-only
/* GTMedia Combo four-character panels and their dedicated indicator segments. */
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/kref.h>
#include <linux/leds.h>
#include <linux/map_to_7segment.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_device.h>
#include <linux/platform_device.h>
#include <linux/proc_fs.h>
#include <linux/reboot.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#define GTX_DIGITS 4
#define TM1637_REGISTERS 6
#define GTX_ETHERNET_ICON 6
#define GTX_RECORD_ICON 8
#define GTX_USB_ICON 9
#define GTX_SPINNER_MS 200

/* One bar per digit moving top, middle, bottom, middle: a, g, d, g. */
static const u8 gtx_wave[] = { 0x01, 0x20, 0x04, 0x20 };

static SEG7_DEFAULT_MAP(gtx_char_map);

static const struct gtx_icon_desc {
	const char *name;
	u8 reg, mask;
} gtx_icons[] = {
	{ "gtx::atsc",     0, 0x01 },
	{ "gtx::cable",    0, 0x02 },
	{ "gtx::dvbt2",    0, 0x04 },
	{ "gtx::isdb",     0, 0x08 },
	{ "gtx::dot",      0, 0x40 },
	{ "gtx::dvbs2",    0, 0x80 },
	[GTX_ETHERNET_ICON] = { "gtx::ethernet", 1, 0x40 },
	{ "gtx::wifi",     2, 0x40 },
	[GTX_RECORD_ICON] = { "gtx::rec", 3, 0x40 },
	[GTX_USB_ICON] = { "gtx::usb", 4, 0x40 },
};

/* C20 front-panel legends; unused positions have no segment on this glass. */
static const struct gtx_icon_desc gtcombo_icons[ARRAY_SIZE(gtx_icons)] = {
	{ "gtcombo::iptv",    0, 0x01 },
	{ "gtcombo::dvbs2",   0, 0x80 },
	{ "gtcombo::wifi",    2, 0x40 },
	{ "gtcombo::sd",      3, 0x40 },
	[GTX_ETHERNET_ICON] = { "gtcombo::ethernet", 1, 0x40 },
	[GTX_USB_ICON] = { "gtcombo::usb", 4, 0x40 },
};

struct gtx_panel;

enum gtx_setting {
	GTX_POWER, GTX_SYMBOLS, GTX_BRIGHTNESS, GTX_NETWORK, GTX_USB, GTX_RECORD,
	GTX_KEEP_ON_POWEROFF, GTX_SETTINGS
};

static const char * const gtx_proc_names[GTX_SETTINGS] = {
	[GTX_POWER] = "vfd",
	[GTX_SYMBOLS] = "show_symbols",
	[GTX_BRIGHTNESS] = "oled_brightness",
	[GTX_NETWORK] = "symbol_network",
	[GTX_USB] = "symbol_usb",
	[GTX_RECORD] = "symbol_recording",
	[GTX_KEEP_ON_POWEROFF] = "stb/fp/power4x7suspend",
};

struct gtx_control {
	struct gtx_panel *panel;
	enum gtx_setting id;
};

struct gtx_icon {
	struct led_classdev led;
	struct gtx_panel *panel;
	const struct gtx_icon_desc *desc;
};

struct gtx_panel {
	struct kref ref;
	struct mutex lock;
	struct gpio_desc *clk, *dio;
	struct miscdevice misc;
	struct gtx_icon icons[ARRAY_SIZE(gtx_icons)];
	u8 text[TM1637_REGISTERS];
	u8 symbols[TM1637_REGISTERS];
	struct gtx_control controls[GTX_SETTINGS];
	unsigned int brightness;
	bool powered, show_symbols, keep_on_poweroff;
	bool online;
	/* Boot spinner until the first text arrives on /dev/dbox/lcd0. */
	struct delayed_work spinner;
	unsigned int spin_step;
	bool spinning;
};

static void gtx_format(const u8 *input, size_t count, u8 *text)
{
	unsigned int pos = 0;
	size_t i;

	memset(text, 0, TM1637_REGISTERS);
	for (i = 0; i < count && pos < GTX_DIGITS; i++) {
		int segments;

		if (input[i] == '\n' || input[i] == '\r')
			break;
		if (i == 2 && input[i] == ':') {
			text[0] = 0x30;
			continue;
		}
		segments = map_to_seg7(&gtx_char_map, input[i]);
		if (segments >= 0) {
			/* Panel wiring: a=bit 0, b=bit 7, c..g=bits 1..5. */
			text[GTX_DIGITS - pos] = (segments & BIT(0)) |
				((segments & BIT(1)) << 6) | ((segments & 0x7c) >> 1);
		}
		pos++;
	}
}

static void gtx_delay(void)
{
	usleep_range(5, 15);
}

static int gtx_send_byte(struct gtx_panel *p, u8 byte)
{
	int i, ack;

	for (i = 0; i < 8; i++) {
		gpiod_set_value_cansleep(p->dio, !!(byte & BIT(i)));
		gtx_delay();
		gpiod_set_value_cansleep(p->clk, 1);
		gtx_delay();
		gpiod_set_value_cansleep(p->clk, 0);
	}
	/* Release DIO for the chip's active-low ninth-clock acknowledgement. */
	gpiod_set_value_cansleep(p->dio, 1);
	gtx_delay();
	gpiod_set_value_cansleep(p->clk, 1);
	gtx_delay();
	ack = gpiod_get_value_cansleep(p->dio);
	gpiod_set_value_cansleep(p->clk, 0);
	return ack < 0 ? ack : (ack ? -ENXIO : 0);
}

static int gtx_transfer(struct gtx_panel *p, const u8 *bytes, size_t count)
{
	size_t i;
	int ret = 0;

	/* Idle and STOP both leave the open-drain pair released. */
	ret = gpiod_get_value_cansleep(p->clk);
	if (ret <= 0)
		return ret < 0 ? ret : -EBUSY;
	ret = gpiod_get_value_cansleep(p->dio);
	if (ret <= 0)
		return ret < 0 ? ret : -EBUSY;
	gpiod_set_value_cansleep(p->dio, 0);
	gtx_delay();
	gpiod_set_value_cansleep(p->clk, 0);
	for (i = 0; i < count; i++) {
		ret = gtx_send_byte(p, bytes[i]);
		if (ret)
			break;
	}
	gpiod_set_value_cansleep(p->dio, 0);
	gtx_delay();
	gpiod_set_value_cansleep(p->clk, 1);
	gtx_delay();
	gpiod_set_value_cansleep(p->dio, 1);
	gtx_delay();
	return ret;
}

static int gtx_update(struct gtx_panel *p, const u8 *text, const u8 *symbols)
{
	const u8 auto_increment = 0x40;
	u8 display = 0x80;
	u8 packet[1 + TM1637_REGISTERS] = { 0xc0 };
	unsigned int i;
	int ret;

	if (!p->powered || !p->brightness)
		return gtx_transfer(p, &display, 1);
	/* E2 uses 0..255. The TM1637 has eight enabled PWM settings. */
	display = 0x88 | ((p->brightness - 1) >> 5);
	for (i = 0; i < TM1637_REGISTERS; i++)
		packet[1 + i] = text[i] | (p->show_symbols ? symbols[i] : 0);
	ret = gtx_transfer(p, &auto_increment, 1);
	if (!ret)
		ret = gtx_transfer(p, packet, sizeof(packet));
	if (!ret)
		ret = gtx_transfer(p, &display, 1);
	return ret;
}

static void gtx_spin(struct work_struct *work)
{
	struct gtx_panel *p = container_of(to_delayed_work(work), struct gtx_panel, spinner);
	u8 text[TM1637_REGISTERS] = {};
	unsigned int i;

	mutex_lock(&p->lock);
	if (p->spinning) {
		/* Each digit lags one step behind its left neighbour, so the wave runs left to right. */
		for (i = 0; i < GTX_DIGITS; i++)
			text[GTX_DIGITS - i] = gtx_wave[(p->spin_step + ARRAY_SIZE(gtx_wave) - i % ARRAY_SIZE(gtx_wave)) % ARRAY_SIZE(gtx_wave)];
		p->spin_step = (p->spin_step + 1) % ARRAY_SIZE(gtx_wave);
		gtx_update(p, text, p->symbols);
		schedule_delayed_work(&p->spinner, msecs_to_jiffies(GTX_SPINNER_MS));
	}
	mutex_unlock(&p->lock);
}

static void gtx_stop_spinner(struct gtx_panel *p)
{
	mutex_lock(&p->lock);
	p->spinning = false;
	mutex_unlock(&p->lock);
	cancel_delayed_work_sync(&p->spinner);
}

static void gtx_panel_free(struct kref *ref)
{
	kfree(container_of(ref, struct gtx_panel, ref));
}

static void gtx_panel_put(void *data)
{
	struct gtx_panel *p = data;

	kref_put(&p->ref, gtx_panel_free);
}

static int gtx_open(struct inode *inode, struct file *file)
{
	struct gtx_panel *p = container_of(file->private_data, struct gtx_panel, misc);

	/* misc_open serializes this callback against misc_deregister. */
	kref_get(&p->ref);
	file->private_data = p;
	return nonseekable_open(inode, file);
}

static int gtx_release(struct inode *inode, struct file *file)
{
	gtx_panel_put(file->private_data);
	return 0;
}

static ssize_t gtx_write(struct file *file, const char __user *buf, size_t count,
			 loff_t *offset)
{
	struct gtx_panel *p = file->private_data;
	u8 input[GTX_DIGITS + 1], text[TM1637_REGISTERS];
	size_t length = min(count, sizeof(input));
	int ret;

	if (!length)
		return 0;
	if (copy_from_user(input, buf, length))
		return -EFAULT;
	gtx_format(input, length, text);
	mutex_lock(&p->lock);
	p->spinning = false;
	ret = p->online ? gtx_update(p, text, p->symbols) : -ENODEV;
	if (!ret)
		memcpy(p->text, text, sizeof(text));
	mutex_unlock(&p->lock);
	return ret ? ret : (ssize_t)count;
}

static const struct file_operations gtx_fops = {
	.owner = THIS_MODULE,
	.open = gtx_open,
	.release = gtx_release,
	.write = gtx_write,
	.llseek = no_llseek,
};

static int gtx_icon_set(struct led_classdev *led, enum led_brightness value)
{
	struct gtx_icon *icon = container_of(led, struct gtx_icon, led);
	struct gtx_panel *p = icon->panel;
	const struct gtx_icon_desc *desc = icon->desc;
	u8 symbols[TM1637_REGISTERS];
	int ret;

	mutex_lock(&p->lock);
	memcpy(symbols, p->symbols, sizeof(symbols));
	if (value)
		symbols[desc->reg] |= desc->mask;
	else
		symbols[desc->reg] &= ~desc->mask;
	if (p->online)
		ret = gtx_update(p, p->text, symbols);
	else
		ret = value == LED_OFF ? 0 : -ENODEV;
	if (!ret)
		memcpy(p->symbols, symbols, sizeof(symbols));
	mutex_unlock(&p->lock);
	return ret;
}

static int gtx_icon_index(enum gtx_setting id)
{
	switch (id) {
	case GTX_NETWORK: return GTX_ETHERNET_ICON;
	case GTX_USB: return GTX_USB_ICON;
	case GTX_RECORD: return GTX_RECORD_ICON;
	default: return -1;
	}
}

/* Accessed with panel lock held. */
static unsigned int gtx_setting_value(struct gtx_control *ctl)
{
	struct gtx_panel *p = ctl->panel;
	const struct gtx_icon_desc *icon;

	switch (ctl->id) {
	case GTX_POWER: return p->powered;
	case GTX_SYMBOLS: return p->show_symbols;
	case GTX_BRIGHTNESS: return p->brightness;
	case GTX_KEEP_ON_POWEROFF: return p->keep_on_poweroff;
	default:
		icon = p->icons[gtx_icon_index(ctl->id)].desc;
		return !!(p->symbols[icon->reg] & icon->mask);
	}
}

static ssize_t gtx_proc_read(struct file *file, char __user *buf, size_t count,
			     loff_t *offset)
{
	struct gtx_control *ctl = PDE_DATA(file_inode(file));
	char text[8];
	int len;

	mutex_lock(&ctl->panel->lock);
	if (ctl->id == GTX_KEEP_ON_POWEROFF)
		len = scnprintf(text, sizeof(text), "%s\n", ctl->panel->keep_on_poweroff ? "on" : "off");
	else
		len = scnprintf(text, sizeof(text), "%u\n", gtx_setting_value(ctl));
	mutex_unlock(&ctl->panel->lock);
	return simple_read_from_buffer(buf, count, offset, text, len);
}

static void gtx_set_display(struct gtx_control *ctl, unsigned int value)
{
	switch (ctl->id) {
	case GTX_POWER: ctl->panel->powered = value; break;
	case GTX_SYMBOLS: ctl->panel->show_symbols = value; break;
	case GTX_BRIGHTNESS: ctl->panel->brightness = value; break;
	default: break;
	}
}

static ssize_t gtx_proc_write(struct file *file, const char __user *buf, size_t count,
			      loff_t *offset)
{
	struct gtx_control *ctl = PDE_DATA(file_inode(file));
	struct gtx_panel *p = ctl->panel;
	unsigned int value, previous;
	char input[16];
	int index = gtx_icon_index(ctl->id), ret;

	if (!count || count >= sizeof(input))
		return -EINVAL;
	if (copy_from_user(input, buf, count))
		return -EFAULT;
	input[count] = 0;
	if (ctl->id == GTX_KEEP_ON_POWEROFF) {
		bool keep;

		if (kstrtobool(input, &keep))
			return -EINVAL;
		mutex_lock(&p->lock);
		p->keep_on_poweroff = keep;
		mutex_unlock(&p->lock);
		return count;
	}
	if (ctl->id == GTX_NETWORK && sysfs_streq(input, "down"))
		value = 0;
	else if (kstrtouint(input, 10, &value) ||
		 value > (ctl->id == GTX_BRIGHTNESS ? 255 : 1))
		return -EINVAL;
	if (index >= 0) {
		ret = led_set_brightness_sync(&p->icons[index].led, value);
		return ret ? ret : (ssize_t)count;
	}
	mutex_lock(&p->lock);
	previous = gtx_setting_value(ctl);
	gtx_set_display(ctl, value);
	ret = p->online ? gtx_update(p, p->text, p->symbols) : -ENODEV;
	if (ret)
		gtx_set_display(ctl, previous);
	mutex_unlock(&p->lock);
	return ret ? ret : (ssize_t)count;
}

static const struct proc_ops gtx_display_ops = {
	.proc_read = gtx_proc_read,
	.proc_write = gtx_proc_write,
	.proc_lseek = default_llseek,
};

static void gtx_remove_proc(void *dir)
{
	proc_remove(dir);
}

static int gtx_panel_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	const struct gtx_icon_desc *icons = of_device_get_match_data(dev);
	struct gtx_panel *p;
	struct proc_dir_entry *lcd, *entry;
	unsigned int i;
	int ret;

	if (!icons)
		return -ENODEV;
	p = kzalloc(sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	kref_init(&p->ref);
	ret = devm_add_action_or_reset(dev, gtx_panel_put, p);
	if (ret)
		return ret;
	mutex_init(&p->lock);
	p->clk = devm_gpiod_get(dev, "clk", GPIOD_OUT_HIGH_OPEN_DRAIN);
	if (IS_ERR(p->clk))
		return dev_err_probe(dev, PTR_ERR(p->clk), "clock GPIO\n");
	p->dio = devm_gpiod_get(dev, "dio", GPIOD_OUT_HIGH_OPEN_DRAIN);
	if (IS_ERR(p->dio))
		return dev_err_probe(dev, PTR_ERR(p->dio), "data GPIO\n");
	gtx_delay();
	p->brightness = 128;
	p->show_symbols = true;
	p->powered = true;
	ret = gtx_update(p, p->text, p->symbols);
	if (ret)
		return dev_err_probe(dev, ret, "panel initialization\n");
	p->online = true;

	for (i = 0; i < ARRAY_SIZE(gtx_icons); i++) {
		struct gtx_icon *icon = &p->icons[i];

		if (!icons[i].name)
			continue;
		icon->panel = p;
		icon->desc = &icons[i];
		icon->led.name = icons[i].name;
		icon->led.max_brightness = 1;
		icon->led.brightness_set_blocking = gtx_icon_set;
		ret = devm_led_classdev_register(dev, &icon->led);
		if (ret)
			return ret;
	}

	lcd = proc_mkdir("stb/lcd", NULL);
	if (!lcd)
		return -ENOMEM;
	ret = devm_add_action_or_reset(dev, gtx_remove_proc, lcd);
	if (ret)
		return ret;
	for (i = 0; i < GTX_SETTINGS; i++) {
		int index = gtx_icon_index(i);

		if (index >= 0 && !p->icons[index].desc)
			continue;
		p->controls[i].id = i;
		p->controls[i].panel = p;
		entry = proc_create_data(gtx_proc_names[i], 0644,
					 i == GTX_KEEP_ON_POWEROFF ? NULL : lcd,
					 &gtx_display_ops, &p->controls[i]);
		if (!entry)
			return -ENOMEM;
		if (i == GTX_KEEP_ON_POWEROFF) {
			ret = devm_add_action_or_reset(dev, gtx_remove_proc, entry);
			if (ret)
				return ret;
		}
	}
	p->misc.minor = MISC_DYNAMIC_MINOR;
	p->misc.name = "gtx-lcd0";
	p->misc.nodename = "dbox/lcd0";
	p->misc.parent = dev;
	p->misc.fops = &gtx_fops;
	ret = misc_register(&p->misc);
	if (ret)
		return ret;
	platform_set_drvdata(pdev, p);
	INIT_DELAYED_WORK(&p->spinner, gtx_spin);
	p->spinning = true;
	schedule_delayed_work(&p->spinner, 0);
	return 0;
}

static int gtx_panel_remove(struct platform_device *pdev)
{
	struct gtx_panel *p = platform_get_drvdata(pdev);
	const u8 display_off = 0x80;

	gtx_stop_spinner(p);
	misc_deregister(&p->misc);
	mutex_lock(&p->lock);
	p->online = false;
	gtx_transfer(p, &display_off, 1);
	mutex_unlock(&p->lock);
	return 0;
}

static void gtx_panel_shutdown(struct platform_device *pdev)
{
	struct gtx_panel *p = platform_get_drvdata(pdev);
	const u8 display_off = 0x80;

	gtx_stop_spinner(p);
	mutex_lock(&p->lock);
	if (system_state == SYSTEM_POWER_OFF && !p->keep_on_poweroff &&
	    gtx_transfer(p, &display_off, 1))
		dev_warn(&pdev->dev, "panel did not acknowledge power-off\n");
	mutex_unlock(&p->lock);
}

static const struct of_device_id gtx_panel_ids[] = {
	{ .compatible = "gtmedia,gtx-combo-tm1637", .data = gtx_icons },
	{ .compatible = "gtmedia,gt-combo-tm1637", .data = gtcombo_icons },
	{}
};
MODULE_DEVICE_TABLE(of, gtx_panel_ids);

static struct platform_driver gtx_panel_driver = {
	.probe = gtx_panel_probe,
	.remove = gtx_panel_remove,
	.shutdown = gtx_panel_shutdown,
	.driver = {
		.name = "gtx-tm1637",
		.of_match_table = gtx_panel_ids,
	},
};
module_platform_driver(gtx_panel_driver);
MODULE_LICENSE("GPL");
