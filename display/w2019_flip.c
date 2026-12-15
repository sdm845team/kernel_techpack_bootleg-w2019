// SPDX-License-Identifier: GPL-2.0-only
/*
 * Bootleg SM-W2019 dual-panel flip handling for the fbdev MDSS driver.
 *
 * The phone has two identical video-mode panels on one DSI host. A GPIO lane
 * mux (mipi-sel) routes DSI to one of them, each panel has its own backlight
 * enable GPIO (bl-a, bl-b) on the shared WLED, and a hall sensor on the hinge
 * says which one should be lit. Both panels share reset and supplies.
 *
 *  - mdss powers the panels and initialises the panel the mux points at, as
 *    for any single panel;
 *  - on a hall edge with the screen on this driver puts the current panel to
 *    sleep, moves the mux and wakes the other one. The video stream keeps
 *    running, so no MDP involvement is needed;
 *  - the first switch to a panel after power on sends the full init sequence
 *    instead. That takes about 2 s, one LP command per frame, so it is not
 *    done for the hidden panel on every unblank as stock does;
 *  - after a bootloader splash the hidden panel has not seen a reset with its
 *    supplies up, and ignores the init until it gets one.
 *
 * Touch follows through the notifier in <bootleg-w2019/flip.h>, and the flip
 * is reported to userspace as SW_LID (1 = closed = panel A).
 *
 * Stock also cut the hidden panel's 5 V rail (GPIO 33 = panel A, 38 = panel B).
 * Here both rails are plain fixed regulators in the panel supply list and stay
 * on while the screen is on.
 */

#define pr_fmt(fmt) "w2019-flip: " fmt

#include <linux/delay.h>
#include <linux/fb.h>
#include <linux/gpio.h>
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "mdss_dsi.h"
#include "mdss_dsi_cmd.h"

#include <bootleg-w2019/flip.h>

#define HALL_DEBOUNCE_MS	30

/* Stock waits this long after waking the new panel before backlight on. */
static unsigned int bl_on_delay_ms = 320;
module_param(bl_on_delay_ms, uint, 0644);

enum panel_state {
	PANEL_NEEDS_RESET,
	PANEL_RESET,		/* reset done, not initialised */
	PANEL_READY,
};

struct w2019_flip {
	struct device *dev;
	struct mutex lock;

	struct gpio_desc *hall;
	struct gpio_desc *mipi_sel;
	struct gpio_desc *bl[2];
	int hall_irq;

	struct mdss_dsi_ctrl_pdata *ctrl;

	struct input_dev *input;
	struct notifier_block fb_nb;
	struct delayed_work hall_work;

	int state;		/* panel the mux points at */
	bool screen_on;		/* between unblank and the next blank */
	enum panel_state panel[2];
};

static struct w2019_flip *flip_dev;
static BLOCKING_NOTIFIER_HEAD(flip_notifier);

int w2019_flip_register_client(struct notifier_block *nb)
{
	return blocking_notifier_chain_register(&flip_notifier, nb);
}
EXPORT_SYMBOL(w2019_flip_register_client);

int w2019_flip_unregister_client(struct notifier_block *nb)
{
	return blocking_notifier_chain_unregister(&flip_notifier, nb);
}
EXPORT_SYMBOL(w2019_flip_unregister_client);

int w2019_flip_get_state(void)
{
	struct w2019_flip *f = READ_ONCE(flip_dev);

	return f ? READ_ONCE(f->state) : -EPROBE_DEFER;
}
EXPORT_SYMBOL(w2019_flip_get_state);

static void flip_send(struct w2019_flip *f, struct dsi_panel_cmds *pcmds)
{
	struct mdss_dsi_ctrl_pdata *ctrl = f->ctrl;
	struct dcs_cmd_req req = { };

	if (!pcmds->cmd_cnt)
		return;

	req.cmds = pcmds->cmds;
	req.cmds_cnt = pcmds->cmd_cnt;
	req.flags = CMD_REQ_COMMIT;
	if (pcmds->link_state == DSI_LP_MODE)
		req.flags |= CMD_REQ_LP_MODE;
	else
		req.flags |= CMD_REQ_HS_MODE;

	mdss_dsi_clk_ctrl(ctrl, ctrl->dsi_clk_handle, MDSS_DSI_ALL_CLKS,
			  MDSS_DSI_CLK_ON);
	mdss_dsi_cmdlist_put(ctrl, &req);
	mdss_dsi_clk_ctrl(ctrl, ctrl->dsi_clk_handle, MDSS_DSI_ALL_CLKS,
			  MDSS_DSI_CLK_OFF);
}

/* sleep out + display on, for a panel that is initialised and asleep */
static char cmd_sleep_out[] = { 0x11, 0x00 };
static char cmd_display_on[] = { 0x29, 0x00 };
static struct dsi_cmd_desc wake_descs[] = {
	{ { DTYPE_DCS_WRITE, 1, 0, 0, 120, sizeof(cmd_sleep_out) }, cmd_sleep_out },
	{ { DTYPE_DCS_WRITE, 1, 0, 0, 0, sizeof(cmd_display_on) }, cmd_display_on },
};
static struct dsi_panel_cmds wake_cmds = {
	.cmds = wake_descs,
	.cmd_cnt = ARRAY_SIZE(wake_descs),
	.link_state = DSI_HS_MODE,
};

static void flip_backlight(struct w2019_flip *f, int on_state)
{
	/* on_state < 0: both off */
	gpiod_set_value_cansleep(f->bl[0], on_state == 0);
	gpiod_set_value_cansleep(f->bl[1], on_state == 1);
}

static void flip_set_mux(struct w2019_flip *f, int state)
{
	gpiod_set_value_cansleep(f->mipi_sel, state);
	usleep_range(10000, 11000);
}

/* Reset is shared by both panels. */
static void flip_reset_panels(struct w2019_flip *f)
{
	struct mdss_panel_info *pinfo = &f->ctrl->panel_data.panel_info;
	int i;

	for (i = 0; i + 1 < pinfo->rst_seq_len; i += 2) {
		gpio_set_value_cansleep(f->ctrl->rst_gpio, pinfo->rst_seq[i]);
		if (pinfo->rst_seq[i + 1])
			usleep_range(pinfo->rst_seq[i + 1] * 1000,
				     pinfo->rst_seq[i + 1] * 1000 + 10);
	}
	f->panel[0] = f->panel[1] = PANEL_RESET;
}

static void flip_report(struct w2019_flip *f)
{
	input_report_switch(f->input, SW_LID, f->state == W2019_FLIP_PANEL_A);
	input_sync(f->input);
}

/* Called with f->lock held. */
static void flip_switch(struct w2019_flip *f, int new)
{
	int old = f->state;

	if (new == old)
		return;

	pr_info("panel %c -> %c (screen %s)\n", 'A' + old, 'A' + new,
		f->screen_on ? "on" : "off");
	blocking_notifier_call_chain(&flip_notifier, W2019_FLIP_EVENT_PREPARE,
				     (void *)(long)old);

	if (f->screen_on) {
		flip_backlight(f, -1);
		if (f->panel[new] == PANEL_NEEDS_RESET) {
			flip_set_mux(f, new);
			flip_reset_panels(f);
		} else {
			if (f->panel[old] == PANEL_READY)
				flip_send(f, &f->ctrl->off_cmds);
			flip_set_mux(f, new);
		}
		if (f->panel[new] == PANEL_READY) {
			flip_send(f, &wake_cmds);
		} else {
			flip_send(f, &f->ctrl->on_cmds);
			f->panel[new] = PANEL_READY;
		}
		msleep(bl_on_delay_ms);
		flip_backlight(f, new);
	} else {
		flip_set_mux(f, new);
	}

	WRITE_ONCE(f->state, new);
	blocking_notifier_call_chain(&flip_notifier, W2019_FLIP_EVENT_DONE,
				     (void *)(long)new);
	flip_report(f);
}

static void flip_hall_work(struct work_struct *work)
{
	struct w2019_flip *f = container_of(to_delayed_work(work),
					    struct w2019_flip, hall_work);

	pm_stay_awake(f->dev);
	mutex_lock(&f->lock);
	flip_switch(f, gpiod_get_value_cansleep(f->hall));
	mutex_unlock(&f->lock);
	pm_relax(f->dev);
}

static irqreturn_t flip_hall_irq(int irq, void *data)
{
	struct w2019_flip *f = data;

	pm_wakeup_event(f->dev, HALL_DEBOUNCE_MS + 500);
	mod_delayed_work(system_highpri_wq, &f->hall_work,
			 msecs_to_jiffies(HALL_DEBOUNCE_MS));
	return IRQ_HANDLED;
}

static int flip_fb_notify(struct notifier_block *nb, unsigned long event,
			  void *data)
{
	struct w2019_flip *f = container_of(nb, struct w2019_flip, fb_nb);
	struct fb_event *evdata = data;
	int blank;

	if (event != FB_EARLY_EVENT_BLANK && event != FB_EVENT_BLANK)
		return NOTIFY_DONE;
	if (!evdata || !evdata->data || !evdata->info ||
	    evdata->info->node != 0)
		return NOTIFY_DONE;
	blank = *(int *)evdata->data;

	mutex_lock(&f->lock);
	if (blank == FB_BLANK_UNBLANK && event == FB_EARLY_EVENT_BLANK) {
		/* Let MDSS initialise the panel that the hall sensor wants. */
		flip_switch(f, gpiod_get_value_cansleep(f->hall));
	} else if (blank == FB_BLANK_UNBLANK) {
		/* already ready: still on from the splash, nothing was reset */
		if (f->panel[f->state] != PANEL_READY) {
			f->panel[f->state] = PANEL_READY;
			f->panel[!f->state] = PANEL_RESET;
		}
		f->screen_on = true;
		flip_backlight(f, f->state);
	} else if (event == FB_EARLY_EVENT_BLANK) {
		/* any blank mode powers the panels down */
		f->screen_on = false;
		f->panel[0] = f->panel[1] = PANEL_NEEDS_RESET;
		flip_backlight(f, -1);
	}
	mutex_unlock(&f->lock);

	/* the hall may have moved while we were not looking */
	if (blank == FB_BLANK_UNBLANK && event == FB_EVENT_BLANK)
		mod_delayed_work(system_highpri_wq, &f->hall_work, 0);

	return NOTIFY_OK;
}

static ssize_t state_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct w2019_flip *f = dev_get_drvdata(dev);

	return scnprintf(buf, PAGE_SIZE, "%d\n", READ_ONCE(f->state));
}

/* Debug aid: switch by hand. The next hall edge or unblank overrides it. */
static ssize_t state_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct w2019_flip *f = dev_get_drvdata(dev);
	bool state;
	int ret;

	ret = kstrtobool(buf, &state);
	if (ret)
		return ret;

	mutex_lock(&f->lock);
	flip_switch(f, state);
	mutex_unlock(&f->lock);
	return count;
}
static DEVICE_ATTR_RW(state);

static int flip_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mdss_dsi_ctrl_pdata *ctrl;
	struct w2019_flip *f;
	int ret;

	ctrl = mdss_dsi_get_ctrl_by_index(DSI_CTRL_0);
	if (!ctrl || !ctrl->dsi_clk_handle)
		return -EPROBE_DEFER;

	f = devm_kzalloc(dev, sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	f->dev = dev;
	f->ctrl = ctrl;
	mutex_init(&f->lock);
	INIT_DELAYED_WORK(&f->hall_work, flip_hall_work);

	f->hall = devm_gpiod_get(dev, "hall", GPIOD_IN);
	if (IS_ERR(f->hall))
		return PTR_ERR(f->hall);
	/* keep whatever the bootloader selected for the splash */
	f->mipi_sel = devm_gpiod_get(dev, "mipi-sel", GPIOD_ASIS);
	if (IS_ERR(f->mipi_sel))
		return PTR_ERR(f->mipi_sel);
	f->bl[0] = devm_gpiod_get(dev, "bl-a", GPIOD_ASIS);
	if (IS_ERR(f->bl[0]))
		return PTR_ERR(f->bl[0]);
	f->bl[1] = devm_gpiod_get(dev, "bl-b", GPIOD_ASIS);
	if (IS_ERR(f->bl[1]))
		return PTR_ERR(f->bl[1]);

	f->state = gpiod_get_value_cansleep(f->mipi_sel) ? 1 : 0;
	ret = gpiod_direction_output(f->mipi_sel, f->state);
	if (ret)
		return ret;
	f->screen_on = ctrl->panel_data.panel_info.cont_splash_enabled;
	if (f->screen_on)
		f->panel[f->state] = PANEL_READY;
	ret = gpiod_direction_output(f->bl[0], f->screen_on && f->state == 0);
	if (!ret)
		ret = gpiod_direction_output(f->bl[1],
					     f->screen_on && f->state == 1);
	if (ret)
		return ret;

	f->input = devm_input_allocate_device(dev);
	if (!f->input)
		return -ENOMEM;
	f->input->name = "w2019_flip";
	f->input->phys = "w2019_flip/input0";
	input_set_capability(f->input, EV_SW, SW_LID);
	ret = input_register_device(f->input);
	if (ret)
		return ret;
	flip_report(f);

	device_init_wakeup(dev, true);
	platform_set_drvdata(pdev, f);
	ret = device_create_file(dev, &dev_attr_state);
	if (ret)
		return ret;

	f->fb_nb.notifier_call = flip_fb_notify;
	ret = fb_register_client(&f->fb_nb);
	if (ret)
		goto err_attr;

	f->hall_irq = gpiod_to_irq(f->hall);
	if (f->hall_irq < 0) {
		ret = f->hall_irq;
		goto err_fb;
	}
	ret = devm_request_irq(dev, f->hall_irq, flip_hall_irq,
			       IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING,
			       "w2019_hall", f);
	if (ret)
		goto err_fb;
	enable_irq_wake(f->hall_irq);

	WRITE_ONCE(flip_dev, f);
	/* reconcile the bootloader's choice with the hall sensor */
	mod_delayed_work(system_highpri_wq, &f->hall_work, 0);

	dev_info(dev, "panel %c, splash %s\n", 'A' + f->state,
		 f->screen_on ? "on" : "off");
	return 0;

err_fb:
	fb_unregister_client(&f->fb_nb);
err_attr:
	device_remove_file(dev, &dev_attr_state);
	return ret;
}

static const struct of_device_id flip_of_match[] = {
	{ .compatible = "bootleg,w2019-flip" },
	{ }
};

static struct platform_driver flip_driver = {
	.probe = flip_probe,
	.driver = {
		.name = "w2019-flip",
		.of_match_table = flip_of_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(flip_driver);
