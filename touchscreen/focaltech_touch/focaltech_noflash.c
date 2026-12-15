// SPDX-License-Identifier: GPL-2.0-only
/*
 * The w2019 touch panels keep the firmware they shipped with: the stock
 * kernel never flashed them and no firmware images are available. These
 * stubs stand in for focaltech_flash.c.
 */
#include "focaltech_core.h"

int fts_fwupg_init(struct fts_ts_data *ts_data)
{
	return 0;
}

int fts_fwupg_exit(struct fts_ts_data *ts_data)
{
	return 0;
}

int fts_upgrade_bin(char *fw_name, bool force)
{
	return -ENODEV;
}

int fts_enter_test_environment(bool test_state)
{
	return -ENODEV;
}
