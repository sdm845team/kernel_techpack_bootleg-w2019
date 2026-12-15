// SPDX-License-Identifier: GPL-2.0-only
/*
 * WillSemi WUSB3801 Type-C CC controller on the bootleg SM-W2019.
 *
 * Follows the stock 8917 kernel driver (the WillSemi reference driver in
 * its QCOM flavour), minus the dual-role class and the debug sysfs files:
 *  - partner is a sink: report USB host on the extcon, phy-msm-usb goes to
 *    host mode and turns on the PMI OTG boost; advertise the DT host current
 *  - partner is a source: nothing to do, VBUS reaches the PMI charger and
 *    its extcon starts device mode
 *  - analog audio accessory: raise the audio switch select GPIO (WAS4768)
 *    and the headset detect enable GPIO, 10 ms apart; drop both on detach
 */
#include <linux/delay.h>
#include <linux/extcon-provider.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pm_wakeup.h>
#include <linux/regulator/consumer.h>

#define WUSB3801_REG_VERSION_ID		0x01
#define WUSB3801_REG_CONTROL0		0x02
#define WUSB3801_REG_INTERRUPT		0x03
#define WUSB3801_REG_STATUS		0x04
#define WUSB3801_REG_CONTROL1		0x05

#define WUSB3801_VENDOR_ID		0x06
#define WUSB3801_VENDOR_ID_MASK		0x07

/* CONTROL0 */
#define CTRL0_DIS_ACC			BIT(7)
#define CTRL0_MODE_MASK			0xe6	/* DIS_ACC, TRY_SNK/SRC, ROLE */
#define CTRL0_ROLE_MASK			0x06
#define CTRL0_ROLE_SNK			0x00
#define CTRL0_ROLE_SRC			0x02
#define CTRL0_HOST_CUR_MASK		0x18
#define CTRL0_HOST_CUR_SHIFT		3
#define CTRL0_INT_MSK			BIT(0)

/* INTERRUPT */
#define INT_DETACH			BIT(1)
#define INT_ATTACH			BIT(0)

/* STATUS */
#define STATUS_TYPE_MASK		0x1c
#define STATUS_TYPE_SNK			0x04	/* partner is a sink, we source */
#define STATUS_TYPE_SRC			0x08	/* partner is a source, we sink */
#define STATUS_TYPE_AUD_ACC		0x0c
#define STATUS_TYPE_DBG_ACC		0x10

/* CONTROL1 */
#define CTRL1_SM_RST			BIT(0)
#define CTRL1_DISABLED			0x0a

/* DT init-mode values the stock driver accepts */
static const u8 wusb3801_modes[] = {
	0x00, 0x02, 0x04, 0x24, 0x44, 0x80, 0x82, 0x84, 0xa4, 0xc4,
};
#define WUSB3801_DEFAULT_MODE		0x24	/* DRP, try sink, accessories */

#define WUSB3801_HOST_CUR_FORCED	2	/* written while unattached */

enum wusb3801_state {
	WUSB3801_UNATTACHED,
	WUSB3801_ATTACHED_SNK,	/* we sink */
	WUSB3801_ATTACHED_SRC,	/* we source */
	WUSB3801_AUDIO_ACC,
	WUSB3801_DEBUG_ACC,
};

static const unsigned int wusb3801_extcon_cable[] = {
	EXTCON_USB_HOST,
	EXTCON_NONE,
};

struct wusb3801 {
	struct i2c_client *client;
	struct device *dev;
	struct extcon_dev *edev;
	struct regulator *vdd_io;
	struct gpio_desc *enb_gpio;
	struct gpio_desc *audio_sel_gpio;
	struct gpio_desc *hs_det_gpio;
	struct mutex lock;

	u8 init_mode;
	u8 dfp_power;
	u8 mode;
	u8 host_cur;
	enum wusb3801_state state;
	bool attached;
};

static int wusb3801_read(struct wusb3801 *chip, u8 reg)
{
	int ret = i2c_smbus_read_byte_data(chip->client, reg);

	if (ret < 0)
		dev_err(chip->dev, "read 0x%02x failed: %d\n", reg, ret);
	return ret;
}

static int wusb3801_write(struct wusb3801 *chip, u8 reg, u8 val)
{
	int ret = i2c_smbus_write_byte_data(chip->client, reg, val);

	if (ret < 0)
		dev_err(chip->dev, "write 0x%02x=0x%02x failed: %d\n", reg, val, ret);
	return ret;
}

static int wusb3801_update(struct wusb3801 *chip, u8 reg, u8 mask, u8 val)
{
	int ret = wusb3801_read(chip, reg);

	if (ret < 0)
		return ret;
	return wusb3801_write(chip, reg, (ret & ~mask) | (val & mask));
}

static int wusb3801_set_host_cur(struct wusb3801 *chip, u8 cur)
{
	int ret;

	if (chip->host_cur == cur)
		return 0;
	ret = wusb3801_update(chip, WUSB3801_REG_CONTROL0, CTRL0_HOST_CUR_MASK,
			      cur << CTRL0_HOST_CUR_SHIFT);
	if (!ret)
		chip->host_cur = cur;
	return ret;
}

static int wusb3801_set_mode(struct wusb3801 *chip, u8 mode)
{
	int ret;

	if (chip->mode == mode)
		return 0;

	/* change the role with the interrupt masked, then clear and unmask */
	ret = wusb3801_update(chip, WUSB3801_REG_CONTROL0,
			      CTRL0_MODE_MASK | CTRL0_INT_MSK, mode | CTRL0_INT_MSK);
	if (ret < 0)
		return ret;
	ret = wusb3801_read(chip, WUSB3801_REG_INTERRUPT);
	if (ret < 0)
		return ret;
	ret = wusb3801_update(chip, WUSB3801_REG_CONTROL0, CTRL0_INT_MSK, 0);
	if (ret < 0)
		return ret;

	chip->mode = mode;
	return 0;
}

static void wusb3801_audio_switch(struct wusb3801 *chip, int on)
{
	gpiod_set_value_cansleep(chip->audio_sel_gpio, on);
	usleep_range(10000, 11000);
	gpiod_set_value_cansleep(chip->hs_det_gpio, on);
	usleep_range(10000, 11000);
}

static void wusb3801_detach(struct wusb3801 *chip)
{
	switch (chip->state) {
	case WUSB3801_ATTACHED_SRC:
		extcon_set_state_sync(chip->edev, EXTCON_USB_HOST, false);
		wusb3801_set_host_cur(chip, WUSB3801_HOST_CUR_FORCED);
		break;
	case WUSB3801_AUDIO_ACC:
		wusb3801_audio_switch(chip, 0);
		break;
	default:
		break;
	}

	if (chip->state != WUSB3801_UNATTACHED)
		dev_info(chip->dev, "detached\n");
	chip->state = WUSB3801_UNATTACHED;
	chip->attached = false;
}

static int wusb3801_reset(struct wusb3801 *chip);

static void wusb3801_attach(struct wusb3801 *chip)
{
	u8 role = chip->mode & CTRL0_ROLE_MASK;
	int sts;

	sts = wusb3801_read(chip, WUSB3801_REG_STATUS);
	if (sts < 0)
		return;

	if (chip->state != WUSB3801_UNATTACHED)
		wusb3801_detach(chip);

	switch (sts & STATUS_TYPE_MASK) {
	case 0:
		wusb3801_detach(chip);
		return;

	case STATUS_TYPE_SNK:
		if (role == CTRL0_ROLE_SNK) {
			wusb3801_reset(chip);
			return;
		}
		wusb3801_set_host_cur(chip, chip->dfp_power);
		extcon_set_state_sync(chip->edev, EXTCON_USB_HOST, true);
		chip->state = WUSB3801_ATTACHED_SRC;
		break;

	case STATUS_TYPE_SRC:
		if (role == CTRL0_ROLE_SRC) {
			wusb3801_reset(chip);
			return;
		}
		chip->state = WUSB3801_ATTACHED_SNK;
		break;

	case STATUS_TYPE_AUD_ACC:
		if (chip->mode & CTRL0_DIS_ACC) {
			wusb3801_reset(chip);
			return;
		}
		wusb3801_audio_switch(chip, 1);
		chip->state = WUSB3801_AUDIO_ACC;
		break;

	case STATUS_TYPE_DBG_ACC:
		if (chip->mode & CTRL0_DIS_ACC) {
			wusb3801_reset(chip);
			return;
		}
		chip->state = WUSB3801_DEBUG_ACC;
		break;

	default:
		wusb3801_write(chip, WUSB3801_REG_CONTROL1, 0);
		wusb3801_detach(chip);
		dev_err(chip->dev, "unknown type, status 0x%02x\n", sts);
		return;
	}

	dev_info(chip->dev, "attached, status 0x%02x, state %d\n", sts, chip->state);
	chip->attached = true;
}

static int wusb3801_reset(struct wusb3801 *chip)
{
	int ret;

	ret = wusb3801_read(chip, WUSB3801_REG_CONTROL0);
	if (ret < 0)
		return ret;
	chip->mode = ret & CTRL0_MODE_MASK;
	chip->host_cur = ~0;	/* force the write */
	wusb3801_set_host_cur(chip, WUSB3801_HOST_CUR_FORCED);
	wusb3801_set_mode(chip, chip->init_mode);
	wusb3801_write(chip, WUSB3801_REG_CONTROL1, 0);
	wusb3801_detach(chip);

	return wusb3801_update(chip, WUSB3801_REG_CONTROL0, CTRL0_INT_MSK, 0);
}

static irqreturn_t wusb3801_irq(int irq, void *data)
{
	struct wusb3801 *chip = data;
	int intr, sts;

	pm_wakeup_event(chip->dev, 1000);

	mutex_lock(&chip->lock);
	intr = wusb3801_read(chip, WUSB3801_REG_INTERRUPT);
	sts = wusb3801_read(chip, WUSB3801_REG_STATUS);
	if (intr < 0 || sts < 0)
		goto out;

	dev_dbg(chip->dev, "int 0x%02x status 0x%02x\n", intr, sts);
	if (intr & INT_DETACH)
		wusb3801_detach(chip);
	if ((intr & INT_ATTACH) && !chip->attached)
		wusb3801_attach(chip);
out:
	mutex_unlock(&chip->lock);
	return IRQ_HANDLED;
}

static void wusb3801_parse_dt(struct wusb3801 *chip)
{
	struct device_node *np = chip->dev->of_node;
	u32 val;
	int i;

	chip->init_mode = WUSB3801_DEFAULT_MODE;
	if (!of_property_read_u32(np, "wusb3801,init-mode", &val)) {
		for (i = 0; i < ARRAY_SIZE(wusb3801_modes); i++)
			if (val == wusb3801_modes[i])
				chip->init_mode = val;
		if (chip->init_mode != val)
			dev_warn(chip->dev, "bad init-mode 0x%x\n", val);
	}

	chip->dfp_power = 0;
	if (!of_property_read_u32(np, "wusb3801,host-current", &val) && val <= 2)
		chip->dfp_power = val;
}

static int wusb3801_probe(struct i2c_client *client,
			  const struct i2c_device_id *id)
{
	struct device *dev = &client->dev;
	struct pinctrl *pinctrl;
	struct wusb3801 *chip;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_BYTE_DATA))
		return -EIO;
	if (client->irq <= 0)
		return -EINVAL;

	chip = devm_kzalloc(dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;
	chip->client = client;
	chip->dev = dev;
	mutex_init(&chip->lock);
	i2c_set_clientdata(client, chip);
	wusb3801_parse_dt(chip);

	chip->vdd_io = devm_regulator_get(dev, "vdd_io");
	if (IS_ERR(chip->vdd_io))
		return PTR_ERR(chip->vdd_io);

	/*
	 * Stock binding: wusb3801,enb-gpio (raw level, low = chip on). The
	 * audio switch GPIOs were hard-coded on stock (46 and 20); here they
	 * come from wusb3801,audio-sel-gpio and wusb3801,hs-det-gpio.
	 */
	chip->enb_gpio = devm_gpiod_get_optional(dev, "wusb3801,enb", GPIOD_OUT_LOW);
	if (IS_ERR(chip->enb_gpio))
		return PTR_ERR(chip->enb_gpio);
	chip->audio_sel_gpio = devm_gpiod_get_optional(dev, "wusb3801,audio-sel",
						       GPIOD_OUT_LOW);
	if (IS_ERR(chip->audio_sel_gpio))
		return PTR_ERR(chip->audio_sel_gpio);
	chip->hs_det_gpio = devm_gpiod_get_optional(dev, "wusb3801,hs-det",
						    GPIOD_OUT_LOW);
	if (IS_ERR(chip->hs_det_gpio))
		return PTR_ERR(chip->hs_det_gpio);

	pinctrl = devm_pinctrl_get(dev);
	if (!IS_ERR(pinctrl)) {
		struct pinctrl_state *active =
			pinctrl_lookup_state(pinctrl, "pmx_wusb3801_active");

		if (!IS_ERR(active))
			pinctrl_select_state(pinctrl, active);
	}

	ret = regulator_set_voltage(chip->vdd_io, 1800000, 1800000);
	if (ret)
		return ret;
	ret = regulator_enable(chip->vdd_io);
	if (ret)
		return ret;

	ret = wusb3801_read(chip, WUSB3801_REG_VERSION_ID);
	if (ret < 0)
		ret = wusb3801_read(chip, WUSB3801_REG_VERSION_ID);
	if (ret < 0)
		goto err_reg;
	if ((ret & WUSB3801_VENDOR_ID_MASK) != WUSB3801_VENDOR_ID) {
		dev_err(dev, "unknown vendor id 0x%02x\n", ret);
		ret = -ENODEV;
		goto err_reg;
	}
	dev_info(dev, "version 0x%02x\n", ret >> 3);

	chip->edev = devm_extcon_dev_allocate(dev, wusb3801_extcon_cable);
	if (IS_ERR(chip->edev)) {
		ret = PTR_ERR(chip->edev);
		goto err_reg;
	}
	ret = devm_extcon_dev_register(dev, chip->edev);
	if (ret)
		goto err_reg;

	mutex_lock(&chip->lock);
	ret = wusb3801_reset(chip);
	mutex_unlock(&chip->lock);
	if (ret < 0)
		goto err_reg;

	ret = devm_request_threaded_irq(dev, client->irq, NULL, wusb3801_irq,
					IRQF_ONESHOT, "wusb3801_int_irq", chip);
	if (ret)
		goto err_reg;

	device_init_wakeup(dev, true);
	enable_irq_wake(client->irq);

	/* restart the state machine and pick up a cable plugged at boot */
	mutex_lock(&chip->lock);
	wusb3801_write(chip, WUSB3801_REG_CONTROL1, CTRL1_SM_RST);
	wusb3801_attach(chip);
	mutex_unlock(&chip->lock);

	return 0;

err_reg:
	regulator_disable(chip->vdd_io);
	return ret;
}

static int wusb3801_remove(struct i2c_client *client)
{
	struct wusb3801 *chip = i2c_get_clientdata(client);

	disable_irq_wake(client->irq);
	devm_free_irq(chip->dev, client->irq, chip);
	mutex_lock(&chip->lock);
	wusb3801_detach(chip);
	mutex_unlock(&chip->lock);
	regulator_disable(chip->vdd_io);

	return 0;
}

static void wusb3801_shutdown(struct i2c_client *client)
{
	struct wusb3801 *chip = i2c_get_clientdata(client);

	/* as stock: leave the port a plain sink for the bootloader */
	mutex_lock(&chip->lock);
	wusb3801_detach(chip);
	wusb3801_set_mode(chip, CTRL0_DIS_ACC | CTRL0_ROLE_SNK);
	wusb3801_write(chip, WUSB3801_REG_CONTROL1, 0);
	mutex_unlock(&chip->lock);
}

static const struct of_device_id wusb3801_of_match[] = {
	{ .compatible = "qcom,wusb3801x" },
	{ .compatible = "willsemi,wusb3801" },
	{},
};
MODULE_DEVICE_TABLE(of, wusb3801_of_match);

static const struct i2c_device_id wusb3801_id[] = {
	{ "wusb3801", 0 },
	{},
};
MODULE_DEVICE_TABLE(i2c, wusb3801_id);

static struct i2c_driver wusb3801_driver = {
	.driver = {
		.name = "wusb3801",
		.of_match_table = wusb3801_of_match,
	},
	.probe = wusb3801_probe,
	.remove = wusb3801_remove,
	.shutdown = wusb3801_shutdown,
	.id_table = wusb3801_id,
};
module_i2c_driver(wusb3801_driver);

MODULE_DESCRIPTION("WillSemi WUSB3801 Type-C CC controller (bootleg SM-W2019)");
MODULE_LICENSE("GPL v2");
