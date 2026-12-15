/* SPDX-License-Identifier: GPL-2.0 */
/*
 * ChipSailing fingerprint sensor, QCOM flavour of the vendor driver as
 * found in the stock bootleg SM-W2019 kernel (qcom,cs_finger).
 */
#ifndef __CHIPS_H__
#define __CHIPS_H__

#include <linux/types.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>

#define CHIPS_W_SRAM 0xAA
#define CHIPS_R_SRAM 0xBB
#define CHIPS_W_SFR  0xCC
#define CHIPS_R_SFR  0xDD

#define CHIPS_SPI_SPEED_HZ	7000000

struct chips_data {
	dev_t devt;
	uint8_t *buffer;
	int users;
	int irq;
	int irq_gpio;
	int reset_gpio;
	int pwr_gpio;
	bool irq_enabled;
	spinlock_t spin_lock;

	struct class *cls;
	struct mutex buf_lock;
	struct fasync_struct *async;
	struct input_dev *input;
	struct list_head device_entry;
	struct spi_device *spi;
	struct wakeup_source *ws;
};

#define chips_dbg(fmt, args...) \
	pr_debug("[chipsailing]%5d:<%s>  " fmt, __LINE__, __func__, ##args)

int chips_parse_dts(struct chips_data *chips_data);
void chips_release_gpio(struct chips_data *chips_data);
int chips_hw_reset(struct chips_data *chips_data, unsigned int delay_ms);
int chips_set_reset_gpio(struct chips_data *chips_data, unsigned int level);

#endif
