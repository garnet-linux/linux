/* SPDX-License-Identifier: GPL-2.0 */
/*
 * FS19xx / FS1958 digital audio amplifier definitions.
 *
 * Copyright (C) 2016-2020 Fourier Semiconductor Inc.
 *
 * Ported from the downstream FourSemi fs19xx driver (fsm_core.c, fs19xx.c,
 * fsm_i2c.c and related headers).
 */

#ifndef __FS19XX_H__
#define __FS19XX_H__

#include <linux/types.h>

/* Register addresses (8-bit register address, 16-bit big-endian value). */
#define FS19XX_REG_STATUS		0x00
#define FS19XX_REG_DEVID		0x03
#define FS19XX_REG_ACCKEY		0x0B
#define FS19XX_REG_PWRCTRL		0x10
#define FS19XX_REG_SYSCTRL		0x11
#define FS19XX_REG_SPKCOEF		0x14
#define FS19XX_REG_VOLCTRL		0x16
#define FS19XX_REG_I2SCTRL		0x17
#define FS19XX_REG_DACCTRL		0x30
#define FS19XX_REG_TSCTRL		0x4C
#define FS19XX_REG_PLLCTRL1		0xA1
#define FS19XX_REG_PLLCTRL2		0xA2
#define FS19XX_REG_PLLCTRL3		0xA3
#define FS19XX_REG_CHIPINI		0x0E
#define FS19XX_REG_REVID		0x04

/*
 * Bit-field encoding: bits 15:12 = width - 1, bits 11:8 = bit position,
 * bits 7:0 = register address.
 */
#define FS19XX_BF(chip, width, pos, addr) \
	((((width) - 1) << 12) | ((pos) << 8) | (addr))

#define FS19XX_I2SSR		FS19XX_BF(0x3C, 4, 12, 0x17)
#define FS19XX_I2SDOE		FS19XX_BF(0x0B, 1, 11, 0x17)
#define FS19XX_CHS12		FS19XX_BF(0x13, 2, 3, 0x17)
#define FS19XX_TSEN		FS19XX_BF(0x03, 1, 3, 0x4C)
#define FS19XX_OFFSTA		FS19XX_BF(0x0E, 1, 14, 0x4C)
#define FS19XX_OFF_AUTOEN	FS19XX_BF(0x0D, 1, 13, 0x4C)

#define FS19XX_TSCTRL_LPM	FS19XX_BF(0x0F, 1, 15, 0x3C)
#define FS19XX_TSCTRL_BSG0	FS19XX_BF(0x0E, 1, 14, 0xBC)
#define FS19XX_TSCTRL_BSG1	FS19XX_BF(0x0F, 1, 15, 0xBC)

#define FS19XX_ACCKEY_ON	0xCA91
#define FS19XX_ACCKEY_OFF	0x0000

#define FS19XX_CHIP_ID_FS1958	0x17
#define FS19XX_CHIP_ID_FS19XX	0x29
#define FS19XX_DEFAULT_FW_NAME	"fs19xx.fsm"
#define FS19XX_DEFAULT_DAI_NAME	"fs16xx-aif"

/* Scenes. */
#define FS19XX_SCENE_MUSIC		BIT(0)
#define FS19XX_SCENE_VOICE		BIT(1)
#define FS19XX_SCENE_VOIP		BIT(2)
#define FS19XX_SCENE_RING		BIT(3)
#define FS19XX_SCENE_VOIP_ULTRA		BIT(4)
#define FS19XX_SCENE_MMI_ALL		BIT(5)
#define FS19XX_SCENE_MMI_ALL_BYPASS	BIT(6)
#define FS19XX_SCENE_TOP_LEFT		BIT(7)
#define FS19XX_SCENE_TOP_LEFT_BYPASS	BIT(8)
#define FS19XX_SCENE_TOP_RIGHT		BIT(9)
#define FS19XX_SCENE_TOP_RIGHT_BYPASS	BIT(10)
#define FS19XX_SCENE_BOT_LEFT		BIT(11)
#define FS19XX_SCENE_BOT_LEFT_BYPASS	BIT(12)
#define FS19XX_SCENE_BOT_RIGHT		BIT(13)
#define FS19XX_SCENE_BOT_RIGHT_BYPASS	BIT(14)
#define FS19XX_SCENE_RCV		BIT(15)
#define FS19XX_SCENE_MAX		16
#define FS19XX_SCENE_COMMON		0xFFFF
#define FS19XX_VOLUME_MAX		0xFF

/* Device positions. */
#define FS19XX_POS_MONO			0
#define FS19XX_POS_LTOP			BIT(3)
#define FS19XX_POS_LBTM			BIT(2)
#define FS19XX_POS_RTOP			BIT(1)
#define FS19XX_POS_RBTM			BIT(0)

/* Firmware data block types. */
#define FS19XX_DSC_DEV_INFO		0
#define FS19XX_DSC_SPK_INFO		1
#define FS19XX_DSC_REG_COMMON		2
#define FS19XX_DSC_REG_SCENES		3

/* Speaker info indices. */
#define FS19XX_INFO_SPK_TMAX		0
#define FS19XX_INFO_SPK_TEMPR_COEF	1
#define FS19XX_INFO_SPK_TEMPR_SEL	2
#define FS19XX_INFO_SPK_RES		3
#define FS19XX_INFO_SPK_RAPP		4
#define FS19XX_INFO_RSRL_RATIO		15
#define FS19XX_INFO_SPK_POSITION		16

#define FS19XX_PRESET_VER3		0x93
#define FS19XX_PRESET_V3(ver)		((((ver) >> 8) >= FS19XX_PRESET_VER3))

struct fs19xx_preset_date {
	u8 raw[4];
} __packed;

struct fs19xx_preset_header {
	u16 version;
	char customer[8];
	char project[8];
	struct fs19xx_preset_date date;
	u16 size;
	u16 crc16;
	u16 ndev;
} __packed;

struct fs19xx_index {
	u16 offset;
	u16 type;
} __packed;

struct fs19xx_preset_file {
	struct fs19xx_preset_header hdr;
	struct fs19xx_index index[];
} __packed;

struct fs19xx_dev_list {
	u16 preset_ver;
	char project[8];
	char customer[8];
	u8 date[4];
	u16 data_len;
	u16 crc16;
	u16 len;
	u16 bus;
	u16 addr;
	u16 dev_type;
	u16 npreset;
	u16 reg_scenes;
	u16 eq_scenes;
	struct fs19xx_index index[];
} __packed;

struct fs19xx_info_list {
	u16 len;
	u16 data[];
} __packed;

struct fs19xx_reg_unit {
	u16 addr : 8;
	u16 pos : 4;
	u16 len : 4;
	u16 value;
} __packed;

struct fs19xx_reg_comm {
	u16 len;
	struct fs19xx_reg_unit reg[];
} __packed;

struct fs19xx_regs_unit {
	u16 scene;
	struct fs19xx_reg_unit reg;
} __packed;

struct fs19xx_reg_scene {
	u16 len;
	struct fs19xx_regs_unit regs[];
} __packed;

#endif /* __FS19XX_H__ */
