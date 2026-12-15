# SPDX-License-Identifier: GPL-2.0-only
# techpack/Kbuild descends into every techpack directory, so build nothing
# unless the board is selected.
subdir-ccflags-y += -I$(srctree)/techpack/bootleg-w2019/include

obj-$(CONFIG_MACH_BOOTLEG_W2019) += display/ touchscreen/ fingerprint/ typec/
