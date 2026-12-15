// SPDX-License-Identifier: GPL-2.0
/*
 * ChipSailing fingerprint sensor, /dev/cs_spi.
 *
 * Port of the ChipSailing vendor driver (v3.0, from the Neffos TP707A
 * kernel) in the QCOM flavour the stock bootleg SM-W2019 kernel was built
 * with. The REE HAL (libfp_hal.so) drives the sensor over the ioctls below
 * and gets the sensor IRQ as SIGIO. The ABI is kept as the stock kernel had
 * it, see hardware/chipsailing/fingerprint/README.md.
 */
#include <linux/compat.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fb.h>
#include <linux/fs.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/pm_wakeup.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/uaccess.h>

#include "chips.h"
#include "chips_common.h"

#define N_SPI_MINORS		33
#define CHIPS_FP_MAJOR		155
#define CHIPS_DEV_NAME		"cs_spi"
#define CHIPS_CLASS_NAME	"chips_fp"
#define CHIPS_CHRD_NAME		"chips_fp"

#define CHIPS_IOC_MAGIC			'k'
#define CHIPS_IOC_INPUT_KEY_EVENT	_IOW(CHIPS_IOC_MAGIC, 7, struct chips_key_event)
#define CHIPS_IOC_SET_RESET_GPIO	_IOW(CHIPS_IOC_MAGIC, 8, unsigned char)
#define CHIPS_IOC_SPI_MESSAGE		_IOWR(CHIPS_IOC_MAGIC, 9, struct chips_ioc_transfer)
#define CHIPS_IOC_SPI_SEND_CMD		_IOW(CHIPS_IOC_MAGIC, 10, unsigned char)
#define CHIPS_IOC_ENABLE_IRQ		_IO(CHIPS_IOC_MAGIC, 11)
#define CHIPS_IOC_DISABLE_IRQ		_IO(CHIPS_IOC_MAGIC, 12)
#define CHIPS_IOC_SENSOR_CONFIG		_IOW(CHIPS_IOC_MAGIC, 13, void *)
#define CHIPS_FP_IOC_GET_IRQ_STATE	_IOR(CHIPS_IOC_MAGIC, 16, unsigned int)
#define CHIPS_IOC_GET_DRIVER_VERSION	_IOR(CHIPS_IOC_MAGIC, 17, void *)
#define CHIPS_IOC_GET_USB_STATUS	_IOR(CHIPS_IOC_MAGIC, 18, unsigned int)

#define CHIPS_BUFSIZ		(10240 * 10)
#define CHIPS_WAKE_MS		2500

struct chips_key_event {
	int code;
	int value;	/* 0 up, 1 down, 2 down+up */
};

struct chips_ioc_transfer {
	unsigned char cmd;
	unsigned short addr;
	unsigned char __user *buf;
	unsigned short actual_len;
};

static int display_blank_flag = -1;
struct chips_data *chips_spidev;
static int g_irq_happend = -1;
static DECLARE_BITMAP(minors, N_SPI_MINORS);
static LIST_HEAD(device_list);
static DEFINE_MUTEX(device_list_lock);
static char DRIVER_VERSION[20] = "DRIVER_1.1";

/* cs3716/cs3711/cs2511/cs2516, cs3511, cs336/cs358 */
static const uint16_t chipsailing_chips_id[] = { 0xa062, 0x0631, 0x0131 };

static void chips_enable_irq(struct chips_data *chips_data)
{
	if (!chips_data->irq_enabled) {
		enable_irq(chips_data->irq);
		chips_data->irq_enabled = true;
	}
}

static void chips_disable_irq(struct chips_data *chips_data)
{
	if (chips_data->irq_enabled) {
		disable_irq_nosync(chips_data->irq);
		chips_data->irq_enabled = false;
	}
}

static int chips_register_input(struct chips_data *chips_data)
{
	static const unsigned int keys[] = {
		KEY_F5, KEY_F6, KEY_F7, KEY_F8, KEY_F9, KEY_F10, KEY_F11,
		KEY_F12, KEY_F19, KEY_POWER,
	};
	struct input_dev *input;
	int i, ret;

	input = input_allocate_device();
	if (!input)
		return -ENOMEM;

	for (i = 0; i < ARRAY_SIZE(keys); i++)
		input_set_capability(input, EV_KEY, keys[i]);
	input->id.bustype = BUS_HOST;
	input->id.version = 1;
	input->name = "fingerprint_key";

	ret = input_register_device(input);
	if (ret) {
		input_free_device(input);
		return ret;
	}
	chips_data->input = input;
	return 0;
}

static void chips_notify(struct chips_data *chips_data)
{
	if (chips_data && chips_data->async)
		kill_fasync(&chips_data->async, SIGIO, POLL_IN);
}

static irqreturn_t chips_irq_handler(int irq, void *dev)
{
	struct chips_data *chips_data = dev;

	__pm_wakeup_event(chips_data->ws, CHIPS_WAKE_MS);
	g_irq_happend = 1;
	chips_notify(chips_data);

	return IRQ_HANDLED;
}

static int chips_spi_setup(struct spi_device *spi)
{
	spi->mode = SPI_MODE_0;
	spi->bits_per_word = 8;
	spi->max_speed_hz = CHIPS_SPI_SPEED_HZ;
	return spi_setup(spi);
}

/* The HAL reads the screen state (0 on, 1 off, -1 unknown). */
static ssize_t chips_read(struct file *fp, char __user *buf, size_t count,
			  loff_t *offset)
{
	struct chips_data *chips_data = fp->private_data;
	int val = READ_ONCE(display_blank_flag);

	if (!buf)
		return -EINVAL;
	count = min(count, sizeof(val));

	mutex_lock(&chips_data->buf_lock);
	if (copy_to_user(buf, &val, count))
		count = -EFAULT;
	mutex_unlock(&chips_data->buf_lock);

	return count;
}

/* Debug commands, as in the vendor driver. */
static ssize_t chips_write(struct file *fp, const char __user *buf,
			   size_t count, loff_t *offset)
{
	struct chips_data *chips_data = fp->private_data;
	char cmd[16] = { 0 };
	uint16_t sensorid = 0;
	int ret = 0;

	if (copy_from_user(cmd, buf, min(count, sizeof(cmd) - 1)))
		return -EFAULT;

	mutex_lock(&chips_data->buf_lock);
	if (!strncmp(cmd, "config", 6)) {
		chips_sensor_config();
	} else if (!strncmp(cmd, "id", 2)) {
		ret = chips_probe_sensorID(&sensorid);
		pr_info("chipsailing: sensor id 0x%04x (%d)\n", sensorid, ret);
	} else if (!strncmp(cmd, "reset", 5)) {
		ret = chips_hw_reset(chips_data, 5);
	} else if (!strncmp(cmd, "mode:", 5)) {
		switch (cmd[5]) {
		case '0':
			ret = chips_set_sensor_mode(IDLE);
			break;
		case '1':
			ret = chips_set_sensor_mode(NORMAL);
			break;
		case '2':
			ret = chips_set_sensor_mode(SLEEP);
			break;
		case '6':
			ret = chips_set_sensor_mode(DEEP_SLEEP);
			break;
		default:
			ret = -EINVAL;
		}
	}
	mutex_unlock(&chips_data->buf_lock);

	return ret < 0 ? ret : count;
}

static int chips_open(struct inode *inode, struct file *fp)
{
	struct chips_data *chips_data;
	int status = -ENXIO;

	mutex_lock(&device_list_lock);
	list_for_each_entry(chips_data, &device_list, device_entry) {
		if (chips_data->devt == inode->i_rdev) {
			status = 0;
			break;
		}
	}

	if (status == 0) {
		if (!chips_data->buffer) {
			chips_data->buffer = kmalloc(CHIPS_BUFSIZ, GFP_KERNEL);
			if (!chips_data->buffer)
				status = -ENOMEM;
		}
		if (status == 0) {
			chips_data->users++;
			fp->private_data = chips_data;
			nonseekable_open(inode, fp);
		}
	}
	mutex_unlock(&device_list_lock);

	return status;
}

static int chips_release(struct inode *inode, struct file *fp)
{
	struct chips_data *chips_data;
	int dofree;

	mutex_lock(&device_list_lock);
	chips_data = fp->private_data;
	fp->private_data = NULL;

	if (--chips_data->users == 0) {
		kfree(chips_data->buffer);
		chips_data->buffer = NULL;

		spin_lock_irq(&chips_data->spin_lock);
		dofree = (chips_data->spi == NULL);
		spin_unlock_irq(&chips_data->spin_lock);
		if (dofree) {
			kfree(chips_data);
			chips_spidev = NULL;
		}
	}
	mutex_unlock(&device_list_lock);

	return 0;
}

static int chips_ioc_spi_message(struct chips_data *chips_data,
				 void __user *argp)
{
	struct chips_ioc_transfer ioc;
	int ret;

	if (copy_from_user(&ioc, argp, sizeof(ioc)))
		return -EFAULT;
	if (ioc.actual_len == 0 || ioc.actual_len > CHIPS_BUFSIZ)
		return -EMSGSIZE;

	switch (ioc.cmd) {
	case CHIPS_W_SRAM:
		if (copy_from_user(chips_data->buffer, ioc.buf, ioc.actual_len))
			return -EFAULT;
		ret = chips_sram_write(ioc.addr, chips_data->buffer, ioc.actual_len);
		break;
	case CHIPS_R_SRAM:
		ret = chips_sram_read(ioc.addr, chips_data->buffer, ioc.actual_len);
		if (ret >= 0 && copy_to_user(ioc.buf, chips_data->buffer, ioc.actual_len))
			return -EFAULT;
		break;
	case CHIPS_W_SFR:
		if (copy_from_user(chips_data->buffer, ioc.buf, ioc.actual_len))
			return -EFAULT;
		ret = chips_sfr_write(ioc.addr, chips_data->buffer, ioc.actual_len);
		break;
	case CHIPS_R_SFR:
		ret = chips_sfr_read(ioc.addr, chips_data->buffer, ioc.actual_len);
		if (ret >= 0 && copy_to_user(ioc.buf, chips_data->buffer, ioc.actual_len))
			return -EFAULT;
		break;
	default:
		return -EFAULT;
	}

	return ret < 0 ? -EFAULT : 0;
}

static int chips_ioc_sensor_config(void __user *argp)
{
	struct config cfg;
	struct param *p_param;
	int ret;

	if (copy_from_user(&cfg, argp, sizeof(cfg)))
		return -EFAULT;
	if (cfg.num <= 0 || cfg.num > CHIPS_BUFSIZ / sizeof(struct param))
		return -EFAULT;

	p_param = kcalloc(cfg.num, sizeof(*p_param), GFP_KERNEL);
	if (!p_param)
		return -ENOMEM;

	if (copy_from_user(p_param, (void __user *)cfg.p_param,
			   cfg.num * sizeof(*p_param))) {
		kfree(p_param);
		return -EFAULT;
	}

	ret = chips_write_configs(p_param, cfg.num);
	kfree(p_param);

	return ret;
}

static int chips_usb_online(void)
{
	union power_supply_propval val = { 0 };
	struct power_supply *psy;
	int ret;

	psy = power_supply_get_by_name("usb");
	if (!psy)
		return 0;
	ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_ONLINE, &val);
	power_supply_put(psy);

	return ret < 0 ? 0 : val.intval;
}

static long chips_ioctl(struct file *fp, unsigned int cmd, unsigned long arg)
{
	struct chips_data *chips_data = fp->private_data;
	void __user *argp = (void __user *)arg;
	struct chips_key_event key;
	struct spi_device *spi;
	uint8_t command;
	int val;
	long ret = 0;

	if (_IOC_TYPE(cmd) != CHIPS_IOC_MAGIC)
		return -ENOTTY;

	spin_lock_irq(&chips_data->spin_lock);
	spi = spi_dev_get(chips_data->spi);
	spin_unlock_irq(&chips_data->spin_lock);
	if (!spi)
		return -ESHUTDOWN;

	mutex_lock(&chips_data->buf_lock);
	switch (cmd) {
	case CHIPS_FP_IOC_GET_IRQ_STATE:
		if (copy_to_user(argp, &g_irq_happend, sizeof(int)))
			ret = -EFAULT;
		g_irq_happend = 0;
		break;

	case CHIPS_IOC_SET_RESET_GPIO:
		ret = get_user(command, (u8 __user *)argp);
		if (!ret)
			ret = chips_set_reset_gpio(chips_data, command);
		break;

	case CHIPS_IOC_ENABLE_IRQ:
		chips_enable_irq(chips_data);
		break;

	case CHIPS_IOC_DISABLE_IRQ:
		chips_disable_irq(chips_data);
		break;

	case CHIPS_IOC_INPUT_KEY_EVENT:
		if (copy_from_user(&key, argp, sizeof(key))) {
			ret = -EFAULT;
			break;
		}
		if (key.value == 2) {
			input_report_key(chips_data->input, key.code, 1);
			input_sync(chips_data->input);
			input_report_key(chips_data->input, key.code, 0);
		} else {
			input_report_key(chips_data->input, key.code, key.value);
		}
		input_sync(chips_data->input);
		break;

	case CHIPS_IOC_SPI_MESSAGE:
		ret = chips_ioc_spi_message(chips_data, argp);
		break;

	case CHIPS_IOC_SPI_SEND_CMD:
		ret = get_user(command, (u8 __user *)argp);
		if (!ret && chips_spi_send_cmd(&command, 1) < 0)
			ret = -EFAULT;
		break;

	case CHIPS_IOC_GET_DRIVER_VERSION:
		if (copy_to_user(argp, DRIVER_VERSION, sizeof(DRIVER_VERSION)))
			ret = -EFAULT;
		break;

	case CHIPS_IOC_GET_USB_STATUS:
		val = chips_usb_online();
		if (copy_to_user(argp, &val, sizeof(val)))
			ret = -EFAULT;
		break;

	case CHIPS_IOC_SENSOR_CONFIG:
		ret = chips_ioc_sensor_config(argp);
		break;

	default:
		break;
	}
	mutex_unlock(&chips_data->buf_lock);
	spi_dev_put(spi);

	return ret;
}

static int chips_fasync(int fd, struct file *fp, int mode)
{
	struct chips_data *chips_data = fp->private_data;

	return fasync_helper(fd, fp, mode, &chips_data->async);
}

static const struct file_operations chips_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = chips_ioctl,
	/* the HAL is 64-bit only; the stock kernel passed compat calls as is */
	.compat_ioctl = chips_ioctl,
	.open = chips_open,
	.release = chips_release,
	.read = chips_read,
	.write = chips_write,
	.fasync = chips_fasync,
	.llseek = no_llseek,
};

static int chips_fb_notify(struct notifier_block *self, unsigned long action,
			   void *data)
{
	struct fb_event *event = data;
	int blank;

	if (action != FB_EVENT_BLANK || !event || !event->data)
		return NOTIFY_OK;
	if (event->info && event->info->node != 0)
		return NOTIFY_OK;

	blank = *(int *)event->data;
	if (blank == FB_BLANK_UNBLANK)
		WRITE_ONCE(display_blank_flag, 0);
	else if (blank == FB_BLANK_POWERDOWN)
		WRITE_ONCE(display_blank_flag, 1);
	else
		return NOTIFY_OK;

	chips_notify(chips_spidev);
	return NOTIFY_OK;
}

static struct notifier_block chips_fb_notifier = {
	.notifier_call = chips_fb_notify,
};

static int chips_probe(struct spi_device *spi)
{
	struct chips_data *chips_data;
	struct device *dev;
	uint16_t sensorid = 0;
	unsigned long minor;
	int i, ret;

	chips_data = kzalloc(sizeof(*chips_data), GFP_KERNEL);
	if (!chips_data)
		return -ENOMEM;

	INIT_LIST_HEAD(&chips_data->device_entry);
	spin_lock_init(&chips_data->spin_lock);
	mutex_init(&chips_data->buf_lock);
	chips_data->spi = spi;
	chips_spidev = chips_data;

	ret = chips_spi_setup(spi);
	if (ret)
		goto err_free;

	ret = chips_parse_dts(chips_data);
	if (ret) {
		dev_err(&spi->dev, "gpio setup failed: %d\n", ret);
		goto err_free;
	}

	/* the stock kernel resets the sensor three times */
	for (i = 0; i < 3; i++)
		chips_hw_reset(chips_data, 1);

	chips_probe_sensorID(&sensorid);
	for (i = 0; i < ARRAY_SIZE(chipsailing_chips_id); i++)
		if (sensorid == chipsailing_chips_id[i])
			break;
	if (i == ARRAY_SIZE(chipsailing_chips_id)) {
		dev_info(&spi->dev, "no ChipSailing sensor (id 0x%04x)\n", sensorid);
		ret = -ENODEV;
		goto err_gpio;
	}
	dev_info(&spi->dev, "sensor id 0x%04x\n", sensorid);

	BUILD_BUG_ON(N_SPI_MINORS > 256);
	ret = register_chrdev(CHIPS_FP_MAJOR, CHIPS_CHRD_NAME, &chips_fops);
	if (ret < 0)
		goto err_gpio;

	chips_data->cls = class_create(THIS_MODULE, CHIPS_CLASS_NAME);
	if (IS_ERR(chips_data->cls)) {
		ret = PTR_ERR(chips_data->cls);
		goto err_chrdev;
	}

	mutex_lock(&device_list_lock);
	minor = find_first_zero_bit(minors, N_SPI_MINORS);
	if (minor < N_SPI_MINORS) {
		chips_data->devt = MKDEV(CHIPS_FP_MAJOR, minor);
		dev = device_create(chips_data->cls, &spi->dev, chips_data->devt,
				    chips_data, CHIPS_DEV_NAME);
		ret = PTR_ERR_OR_ZERO(dev);
	} else {
		ret = -ENODEV;
	}
	if (ret == 0) {
		set_bit(minor, minors);
		list_add(&chips_data->device_entry, &device_list);
	}
	mutex_unlock(&device_list_lock);
	if (ret)
		goto err_class;

	spi_set_drvdata(spi, chips_data);

	chips_data->ws = wakeup_source_register(&spi->dev, "chips_wakelock");
	if (!chips_data->ws) {
		ret = -ENOMEM;
		goto err_device;
	}

	ret = chips_register_input(chips_data);
	if (ret)
		goto err_ws;

	ret = request_irq(chips_data->irq, chips_irq_handler,
			  IRQF_TRIGGER_RISING, "fngr_irq", chips_data);
	if (ret)
		goto err_input;
	chips_data->irq_enabled = true;
	device_init_wakeup(&spi->dev, true);
	enable_irq_wake(chips_data->irq);

	fb_register_client(&chips_fb_notifier);

	return 0;

err_input:
	input_unregister_device(chips_data->input);
err_ws:
	wakeup_source_unregister(chips_data->ws);
err_device:
	mutex_lock(&device_list_lock);
	device_destroy(chips_data->cls, chips_data->devt);
	list_del(&chips_data->device_entry);
	clear_bit(MINOR(chips_data->devt), minors);
	mutex_unlock(&device_list_lock);
err_class:
	class_destroy(chips_data->cls);
err_chrdev:
	unregister_chrdev(CHIPS_FP_MAJOR, CHIPS_CHRD_NAME);
err_gpio:
	chips_release_gpio(chips_data);
err_free:
	chips_spidev = NULL;
	kfree(chips_data);
	return ret;
}

static int chips_remove(struct spi_device *spi)
{
	struct chips_data *chips_data = spi_get_drvdata(spi);

	fb_unregister_client(&chips_fb_notifier);

	spin_lock_irq(&chips_data->spin_lock);
	chips_data->spi = NULL;
	spin_unlock_irq(&chips_data->spin_lock);
	spi_set_drvdata(spi, NULL);

	disable_irq_wake(chips_data->irq);
	free_irq(chips_data->irq, chips_data);
	wakeup_source_unregister(chips_data->ws);
	input_unregister_device(chips_data->input);

	mutex_lock(&device_list_lock);
	device_destroy(chips_data->cls, chips_data->devt);
	list_del(&chips_data->device_entry);
	clear_bit(MINOR(chips_data->devt), minors);
	class_destroy(chips_data->cls);
	unregister_chrdev(CHIPS_FP_MAJOR, CHIPS_CHRD_NAME);
	chips_release_gpio(chips_data);
	if (chips_data->users == 0) {
		kfree(chips_data);
		chips_spidev = NULL;
	}
	mutex_unlock(&device_list_lock);

	return 0;
}

static const struct of_device_id chips_of_match_table[] = {
	{ .compatible = "qcom,cs_finger" },
	{ .compatible = "cs,cs_spi" },
	{},
};
MODULE_DEVICE_TABLE(of, chips_of_match_table);

static struct spi_driver chips_spi_driver = {
	.driver = {
		.name = CHIPS_DEV_NAME,
		.of_match_table = chips_of_match_table,
	},
	.probe = chips_probe,
	.remove = chips_remove,
};
module_spi_driver(chips_spi_driver);

MODULE_AUTHOR("ChipSailing Tech");
MODULE_DESCRIPTION("ChipSailing fingerprint sensor SPI interface");
MODULE_LICENSE("GPL");
MODULE_ALIAS("spi:cs_spi");
