// SPDX-License-Identifier: GPL-2.0-only
/*
 * FourSemi FS19xx / FS1958 Smart Audio Amplifier driver.
 *
 * Copyright (C) 2016-2020 Fourier Semiconductor Inc.
 *
 * Ported from the downstream FourSemi FS19XX driver (fsm_core.c,
 * fsm_codec.c, fsm_i2c.c, fsm_firmware.c and fs1958.c).
 */

#include <linux/crc16.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/stddef.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#include "fs19xx.h"

#define FS19XX_I2C_RETRY		5
#define FS19XX_I2C_RETRY_DELAY_US	5000
#define FS19XX_REG_CACHE_MAX		0xFF

#define FS19XX_FORMATS (SNDRV_PCM_FMTBIT_S16_LE | \
			SNDRV_PCM_FMTBIT_S24_LE | \
			SNDRV_PCM_FMTBIT_S24_3LE | \
			SNDRV_PCM_FMTBIT_S32_LE)
#define FS19XX_RATES	SNDRV_PCM_RATE_8000_96000

#define FS19XX_HIGH8(val)	(((val) >> 8) & 0xFF)
#define FS19XX_LOW8(val)	((val) & 0xFF)

struct fs19xx_pll_cfg {
	u32 bclk;
	u16 c1;
	u16 c2;
	u16 c3;
};

static const struct fs19xx_pll_cfg fs19xx_pll_tbl[] = {
	{  256000, 0x0260, 0x0540, 0x0001 },
	{  512000, 0x0260, 0x0540, 0x0002 },
	{ 1024000, 0x0260, 0x0540, 0x0004 },
	{ 1024032, 0x0160, 0x0380, 0x0004 },
	{ 1411200, 0x0260, 0x0460, 0x0005 },
	{ 1536000, 0x0260, 0x0540, 0x0006 },
	{ 2048032, 0x0160, 0x0380, 0x0008 },
	{ 2822400, 0x0260, 0x0460, 0x000A },
	{ 3072000, 0x0260, 0x0540, 0x000C },
	{ 6144000, 0x0260, 0x0540, 0x0018 },
	{12288000, 0x0260, 0x02A0, 0x0018 },
};

struct fs19xx_reg_val {
	u8 srate_index;
	u32 srate;
	u8 bf_val;
};

static const struct fs19xx_reg_val fs19xx_srate_tbl[] = {
	{ 0,   8000, 0x1 },
	{ 1,  16000, 0x3 },
	{ 2,  32000, 0x7 },
	{ 3,  44100, 0x8 },
	{ 4,  48000, 0x9 },
	{ 5,  88200, 0xA },
	{ 6,  96000, 0xB },
	{ 7, 176400, 0xC },
	{ 8, 192000, 0xD },
};

static const unsigned int fs19xx_rates[] = {
	8000, 16000, 32000, 44100, 48000, 96000
};

static const struct snd_pcm_hw_constraint_list fs19xx_constraints = {
	.list  = fs19xx_rates,
	.count = ARRAY_SIZE(fs19xx_rates),
};

struct fs19xx_cfg {
	u16 volume;
	u16 next_scene;
	u16 cur_scene;
	u32 i2s_bclk;
	u32 i2s_srate;
	bool stream_muted;
	bool speaker_on;
	bool force_mute;
	bool ultrasound_on;
	bool force_calib;
	bool force_scene;
	bool force_init;
	int cur_angle;
	int next_angle;
	int spksw_level;
	int dev_count;
	const char *fw_name;
	struct device *pdev;
	struct fs19xx_preset_file *preset;
	size_t preset_size;
	struct gpio_desc *spksw_gpio;
};

struct fs19xx_priv {
	struct device *dev;
	struct i2c_client *client;
	struct regmap *regmap;
	struct regulator *vddd;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *spksw_gpio;
	struct fs19xx_dev_list *dev_list;
	struct list_head list;
	u16 version;
	const char *fw_name;
	u16 own_scene;
	u16 cur_scene;
	u16 pos_mask;
	u16 tmax;
	u16 tcoef;
	u16 tsel;
	u16 spkr;
	u16 rapp;
	int errcode;
	int id;
	u16 addr;
	bool dev_inited;
	bool is19xx;
};

static DEFINE_MUTEX(fs19xx_mutex);
static LIST_HEAD(fs19xx_devs);

static struct fs19xx_cfg fs19xx_cfg = {
	.volume = FS19XX_VOLUME_MAX,
	.next_scene = FS19XX_SCENE_MUSIC,
	.cur_scene = FS19XX_SCENE_MUSIC,
	.i2s_bclk = 6144000,
	.i2s_srate = 96000,
	.stream_muted = true,
	.speaker_on = false,
	.force_mute = false,
	.ultrasound_on = false,
	.force_calib = false,
	.force_scene = false,
	.force_init = false,
	.cur_angle = 0,
	.next_angle = 0,
	.spksw_level = 0,
	.dev_count = 0,
	.fw_name = FS19XX_DEFAULT_FW_NAME,
};

static int fs19xx_reg_write(struct fs19xx_priv *priv, u8 reg, u16 val)
{
	int ret = 0;
	int tries;

	for (tries = 0; tries < FS19XX_I2C_RETRY; tries++) {
		ret = regmap_write(priv->regmap, reg, val);
		if (!ret)
			return 0;
		fsleep(FS19XX_I2C_RETRY_DELAY_US);
	}

	dev_err_ratelimited(priv->dev, "write 0x%02X=0x%04X failed: %d\n",
			    reg, val, ret);
	return ret;
}

static int fs19xx_reg_read(struct fs19xx_priv *priv, u8 reg, u16 *val)
{
	unsigned int v = 0;
	int ret = 0;
	int tries;

	for (tries = 0; tries < FS19XX_I2C_RETRY; tries++) {
		ret = regmap_read(priv->regmap, reg, &v);
		if (!ret)
			break;
		fsleep(FS19XX_I2C_RETRY_DELAY_US);
	}

	if (ret)
		v = 0;

	if (val)
		*val = v & 0xFFFF;

	return ret;
}

static int fs19xx_reg_multiread(struct fs19xx_priv *priv, u8 reg, u16 *pval)
{
	u16 value = 0;
	u16 old = 0;
	int count = 0;
	int ret = 0;

	while (count++ < FS19XX_I2C_RETRY) {
		ret = fs19xx_reg_read(priv, reg, &value);
		if (ret)
			continue;
		if (count > 1 && old == value)
			break;
		old = value;
	}

	if (ret)
		value = 0;

	if (pval)
		*pval = value;

	return ret;
}

static u16 fs19xx_get_bf_val(u16 bf, u16 val)
{
	u8 len = (bf >> 12) & 0xF;
	u8 pos = (bf >> 8) & 0xF;
	u16 mask;

	mask = (u16)(((1U << (len + 1)) - 1U) << pos);
	return (val & mask) >> pos;
}

static u16 fs19xx_set_bf_val(u16 *pval, u16 bf, u16 bf_val)
{
	u8 len = (bf >> 12) & 0xF;
	u8 pos = (bf >> 8) & 0xF;
	u16 mask;
	u16 old_val;

	if (!pval)
		return 0xFFFF;

	old_val = *pval;
	mask = (u16)(((1U << (len + 1)) - 1U) << pos);
	*pval = (old_val & ~mask) | ((bf_val << pos) & mask);

	return old_val;
}

static int fs19xx_reg_case(struct fs19xx_priv *priv,
			   const struct fs19xx_reg_unit *reg)
{
	int ret = 0;

	switch (reg->len) {
	case 1:
		fsleep(reg->value * 1000UL);
		break;
	case 2: {
		u16 reg_wait_val = reg->value & 0xFF;
		u16 reg_wait_pos = (reg->value >> 8) & 0xF;
		u16 reg_wait_len = (reg->value >> 12) & 0xF;
		u16 mask;
		u16 temp = 0;
		int count;

		if (reg_wait_len >= 8)
			return -EINVAL;

		mask = (1 << (reg_wait_len + 1)) - 1;
		for (count = 0; count < 35; count++) {
			fsleep(1000);
			ret = fs19xx_reg_multiread(priv, reg->addr, &temp);
			temp = (temp >> reg_wait_pos) & (~mask);
			if (temp == reg_wait_val)
				break;
		}
		break;
	}
	default:
		break;
	}

	return ret;
}

static int fs19xx_reg_update_bits(struct fs19xx_priv *priv,
				  const struct fs19xx_reg_unit *reg)
{
	u16 temp;
	u16 mask;
	u16 val;
	int ret;

	if (reg->pos == 0xF && reg->len > 0)
		return fs19xx_reg_case(priv, reg);

	if (reg->pos == 0 && reg->len == 0xF)
		return fs19xx_reg_write(priv, reg->addr, reg->value);

	mask = (u16)(((1U << (reg->len + 1)) - 1U) << reg->pos);
	val = (u16)((reg->value << reg->pos) & mask);

	ret = fs19xx_reg_multiread(priv, reg->addr, &temp);
	if (ret)
		return ret;

	temp = (temp & ~mask) | val;

	return fs19xx_reg_write(priv, reg->addr, temp);
}

static int fs19xx_set_bf(struct fs19xx_priv *priv, u16 bf, u16 val)
{
	struct fs19xx_reg_unit reg = { };

	reg.addr = bf & 0xFF;
	reg.pos = (bf >> 8) & 0xF;
	reg.len = (bf >> 12) & 0xF;
	reg.value = val;

	return fs19xx_reg_update_bits(priv, &reg);
}

static int fs19xx_access_key(struct fs19xx_priv *priv, bool on)
{
	return fs19xx_reg_write(priv, FS19XX_REG_ACCKEY,
				on ? FS19XX_ACCKEY_ON : FS19XX_ACCKEY_OFF);
}

static struct fs19xx_dev_list *
fs19xx_search_list(struct fs19xx_priv *priv,
		   struct fs19xx_preset_file *pfile)
{
	struct fs19xx_dev_list *dev_list;
	u8 *preset = (u8 *)pfile;
	u16 offset;
	u16 type;
	int idx;

	for (idx = 0; idx < pfile->hdr.ndev; idx++) {
		type = pfile->index[idx].type;
		if (type != FS19XX_DSC_DEV_INFO)
			continue;

		offset = pfile->index[idx].offset;
		if (offset >= fs19xx_cfg.preset_size)
			continue;

		dev_list = (struct fs19xx_dev_list *)(preset + offset);
		if (priv->addr == dev_list->addr) {
			dev_dbg(priv->dev, "found dev_list at offset %u\n",
				offset);
			return dev_list;
		}
	}

	return NULL;
}

static void *fs19xx_get_data_list(struct fs19xx_priv *priv, u16 type)
{
	struct fs19xx_dev_list *dev_list = priv->dev_list;
	struct fs19xx_index *index;
	u8 *pdata;
	int i;

	if (!dev_list)
		return NULL;

	index = dev_list->index;
	pdata = (u8 *)index;
	for (i = 0; i < dev_list->len; i++) {
		if (index[i].type == type)
			return pdata + index[i].offset;
	}

	return NULL;
}

static u16 fs19xx_get_spk_info(struct fs19xx_priv *priv, u16 info_type)
{
	struct fs19xx_info_list *info;

	info = fs19xx_get_data_list(priv, FS19XX_DSC_SPK_INFO);
	if (!info || info_type > info->len)
		return 0;

	return info->data[info_type];
}

static int fs19xx_init_info(struct fs19xx_priv *priv)
{
	if (!priv->dev_list)
		return -EINVAL;

	priv->tmax = fs19xx_get_spk_info(priv, FS19XX_INFO_SPK_TMAX);
	priv->tcoef = fs19xx_get_spk_info(priv, FS19XX_INFO_SPK_TEMPR_COEF);
	priv->tsel = fs19xx_get_spk_info(priv, FS19XX_INFO_SPK_TEMPR_SEL);
	priv->spkr = fs19xx_get_spk_info(priv, FS19XX_INFO_SPK_RES);
	priv->rapp = fs19xx_get_spk_info(priv, FS19XX_INFO_SPK_RAPP);
	if (FS19XX_PRESET_V3(priv->dev_list->preset_ver)) {
		priv->pos_mask = fs19xx_get_spk_info(priv, FS19XX_INFO_SPK_POSITION);
		fs19xx_get_spk_info(priv, FS19XX_INFO_RSRL_RATIO);
	}

	dev_dbg(priv->dev,
		"tmax:%u tcoef:%u tsel:%u spkr:%u rapp:%u pos:0x%02X\n",
		priv->tmax, priv->tcoef, priv->tsel, priv->spkr,
		priv->rapp, priv->pos_mask);

	return 0;
}

static int fs19xx_init_dev_list(struct fs19xx_priv *priv)
{
	struct fs19xx_preset_file *pfile = fs19xx_cfg.preset;
	struct fs19xx_dev_list *dev_list;
	u16 dev_type;

	if (!pfile)
		return -EINVAL;

	dev_list = fs19xx_search_list(priv, pfile);
	if (!dev_list) {
		priv->dev_list = NULL;
		dev_err(priv->dev, "dev_list for addr 0x%02X not found\n",
			priv->addr);
		return -EINVAL;
	}

	priv->dev_list = dev_list;
	dev_type = dev_list->dev_type;
	if (FS19XX_HIGH8(dev_type) != FS19XX_CHIP_ID_FS1958 &&
	    FS19XX_HIGH8(dev_type) != FS19XX_CHIP_ID_FS19XX) {
		dev_err(priv->dev, "type 0x%04X does not match version 0x%04X\n",
			dev_type, priv->version);
		priv->dev_list = NULL;
		return -EINVAL;
	}

	if (!(dev_list->preset_ver & BIT(15))) {
		dev_err(priv->dev, "invalid preset version: 0x%04X\n",
			dev_list->preset_ver);
		return -EINVAL;
	}

	priv->own_scene = dev_list->reg_scenes | dev_list->eq_scenes;
	dev_dbg(priv->dev, "preset ver:0x%04X own_scene:0x%04X\n",
		dev_list->preset_ver, priv->own_scene);

	return 0;
}

static int fs19xx_write_reg_tbl(struct fs19xx_priv *priv, u16 scene)
{
	struct fs19xx_reg_comm *reg_comm;
	struct fs19xx_reg_scene *reg_scene;
	int ret = 0;
	int i;

	if (scene == FS19XX_SCENE_COMMON) {
		reg_comm = fs19xx_get_data_list(priv, FS19XX_DSC_REG_COMMON);
		if (!reg_comm) {
			dev_dbg(priv->dev, "reg_common data not found\n");
			return 0;
		}
		for (i = 0; i < reg_comm->len; i++)
			ret |= fs19xx_reg_update_bits(priv, &reg_comm->reg[i]);
	} else if (scene != 0) {
		reg_scene = fs19xx_get_data_list(priv, FS19XX_DSC_REG_SCENES);
		if (!reg_scene) {
			dev_dbg(priv->dev, "reg_scene data not found\n");
			return 0;
		}
		for (i = 0; i < reg_scene->len; i++) {
			if ((reg_scene->regs[i].scene & scene) == 0)
				continue;
			ret |= fs19xx_reg_update_bits(priv,
						      &reg_scene->regs[i].reg);
		}
	}

	return ret;
}

static int fs19xx_check_spkcoef(struct fs19xx_priv *priv)
{
	u16 value = 0;
	int ret;

	ret = fs19xx_reg_read(priv, FS19XX_REG_SPKCOEF, &value);
	if (value == 0)
		return -EINVAL;

	return ret;
}

static int fs19xx_config_vol(struct fs19xx_priv *priv)
{
	struct fs19xx_cfg *cfg = &fs19xx_cfg;
	u16 volume;

	if (cfg->volume > FS19XX_VOLUME_MAX)
		cfg->volume = FS19XX_VOLUME_MAX;

	if (FS19XX_HIGH8(priv->version) == FS19XX_CHIP_ID_FS1958)
		volume = ((cfg->volume << 1) + 1) << 7;
	else
		volume = (cfg->volume << 8) | 0x00C0;

	dev_dbg(priv->dev, "volume: %u, reg: 0x%04X\n", cfg->volume, volume);

	return fs19xx_reg_write(priv, FS19XX_REG_VOLCTRL, volume);
}

static int fs19xx_i2c_reset(struct fs19xx_priv *priv)
{
	u16 val = 0;
	u16 dummy;
	int ret = 0;
	int i;

	for (i = 0; i < FS19XX_I2C_RETRY; i++) {
		fs19xx_reg_write(priv, FS19XX_REG_PWRCTRL, 0x0002);
		fs19xx_reg_read(priv, FS19XX_REG_PWRCTRL, &dummy);
		fsleep(15000);
		ret = fs19xx_reg_write(priv, FS19XX_REG_PWRCTRL, 0x0001);
		ret |= fs19xx_reg_multiread(priv, FS19XX_REG_CHIPINI, &val);
		if (val == 0x0003 || val == 0x0300)
			break;
	}

	if (i == FS19XX_I2C_RETRY) {
		dev_err(priv->dev, "i2c reset timeout\n");
		return -ETIMEDOUT;
	}

	return ret;
}

static int fs19xx_reg_init(struct fs19xx_priv *priv)
{
	struct fs19xx_cfg *cfg = &fs19xx_cfg;
	int ret;

	ret = fs19xx_i2c_reset(priv);
	ret |= fs19xx_reg_write(priv, FS19XX_REG_SPKCOEF,
				priv->tcoef << 1);
	ret |= fs19xx_write_reg_tbl(priv, FS19XX_SCENE_COMMON);
	ret |= fs19xx_write_reg_tbl(priv, cfg->next_scene);
	priv->cur_scene = cfg->next_scene;

	if (ret) {
		dev_err(priv->dev, "register init failed: %d\n", ret);
		priv->dev_inited = false;
	}

	return ret;
}

static int fs19xx_get_srate_bits(u32 srate)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(fs19xx_srate_tbl); i++) {
		if (fs19xx_srate_tbl[i].srate == srate)
			return fs19xx_srate_tbl[i].bf_val;
	}

	return -EINVAL;
}

static int fs19xx_config_pll(struct fs19xx_priv *priv, bool on)
{
	struct fs19xx_cfg *cfg = &fs19xx_cfg;
	const struct fs19xx_pll_cfg *pll_cfg = NULL;
	int ret;
	int i;

	if (!on)
		return 0;

	for (i = 0; i < ARRAY_SIZE(fs19xx_pll_tbl); i++) {
		if (fs19xx_pll_tbl[i].bclk == cfg->i2s_bclk) {
			pll_cfg = &fs19xx_pll_tbl[i];
			break;
		}
	}

	if (!pll_cfg) {
		dev_err(priv->dev, "invalid bclk/rate: %u/%u\n",
			cfg->i2s_bclk, cfg->i2s_srate);
		return -EINVAL;
	}

	ret = fs19xx_access_key(priv, true);
	ret |= fs19xx_reg_write(priv, FS19XX_REG_PLLCTRL1, pll_cfg->c1);
	ret |= fs19xx_reg_write(priv, FS19XX_REG_PLLCTRL2, pll_cfg->c2);
	ret |= fs19xx_reg_write(priv, FS19XX_REG_PLLCTRL3, pll_cfg->c3);
	ret |= fs19xx_access_key(priv, false);

	return ret;
}

static int fs19xx_config_i2s(struct fs19xx_priv *priv)
{
	struct fs19xx_cfg *cfg = &fs19xx_cfg;
	u16 i2sctrl = 0;
	u16 revid = 0;
	int i2ssr;
	int ret;

	i2ssr = fs19xx_get_srate_bits(cfg->i2s_srate);
	if (i2ssr < 0) {
		dev_err(priv->dev, "unsupported srate: %u\n", cfg->i2s_srate);
		return -EINVAL;
	}

	ret = fs19xx_reg_read(priv, FS19XX_REG_I2SCTRL, &i2sctrl);
	ret |= fs19xx_reg_read(priv, FS19XX_REG_REVID, &revid);
	if (FS19XX_HIGH8(priv->version) == FS19XX_CHIP_ID_FS1958 &&
	    FS19XX_LOW8(revid) == 0xA1)
		i2ssr = 7;

	fs19xx_set_bf_val(&i2sctrl, FS19XX_I2SSR, i2ssr);
	fs19xx_set_bf_val(&i2sctrl, FS19XX_I2SDOE, 1);
	ret |= fs19xx_reg_write(priv, FS19XX_REG_I2SCTRL, i2sctrl);

	dev_dbg(priv->dev, "srate:%u, i2sctrl:0x%04X\n",
		cfg->i2s_srate, i2sctrl);

	return ret;
}

static int fs19xx_start_up(struct fs19xx_priv *priv)
{
	struct fs19xx_cfg *cfg = &fs19xx_cfg;
	u16 tsctrl = 0;
	int ret;

	ret = fs19xx_config_i2s(priv);
	ret |= fs19xx_config_pll(priv, true);
	ret |= fs19xx_reg_write(priv, FS19XX_REG_SYSCTRL, 0x00EF);
	ret |= fs19xx_reg_write(priv, FS19XX_REG_PWRCTRL, 0x0000);
	ret |= fs19xx_config_vol(priv);
	ret |= fs19xx_reg_write(priv, FS19XX_REG_DACCTRL, 0x0210);
	fsleep(10000);
	ret |= fs19xx_reg_multiread(priv, FS19XX_REG_TSCTRL, &tsctrl);

	if (priv->cur_scene == FS19XX_SCENE_RCV ||
	    priv->cur_scene == FS19XX_SCENE_TOP_LEFT_BYPASS ||
	    priv->cur_scene == FS19XX_SCENE_TOP_RIGHT_BYPASS ||
	    priv->cur_scene == FS19XX_SCENE_BOT_LEFT_BYPASS ||
	    priv->cur_scene == FS19XX_SCENE_BOT_RIGHT_BYPASS ||
	    priv->cur_scene == FS19XX_SCENE_MMI_ALL_BYPASS ||
	    (priv->cur_scene == FS19XX_SCENE_VOIP_ULTRA &&
	     priv->pos_mask == FS19XX_POS_LTOP)) {
		fs19xx_set_bf_val(&tsctrl, FS19XX_TSEN, 0);
		ret |= fs19xx_reg_write(priv, FS19XX_REG_TSCTRL, tsctrl);
		fsleep(35000);
	} else {
		u16 old = tsctrl;

		fs19xx_set_bf_val(&tsctrl, FS19XX_TSEN, 1);
		if (old != tsctrl)
			ret |= fs19xx_reg_write(priv, FS19XX_REG_TSCTRL,
						tsctrl);
	}

	priv->errcode = ret;
	return ret;
}

static int fs19xx_shut_down(struct fs19xx_priv *priv)
{
	int ret;

	ret = fs19xx_reg_write(priv, FS19XX_REG_DACCTRL, 0x0310);
	fsleep(10000);
	ret |= fs19xx_reg_write(priv, FS19XX_REG_PWRCTRL, 0x0001);
	ret |= fs19xx_reg_write(priv, FS19XX_REG_SYSCTRL, 0x0000);

	return ret;
}

static int fs19xx_pre_calib(struct fs19xx_priv *priv)
{
	u16 tsctrl = 0;
	u16 bsgctrl = 0;
	u16 lpmctrl = 0;
	int ret;

	ret = fs19xx_reg_multiread(priv, 0x3C, &lpmctrl);
	if (fs19xx_get_bf_val(FS19XX_TSCTRL_LPM, lpmctrl)) {
		fs19xx_set_bf_val(&lpmctrl, FS19XX_TSCTRL_LPM, 0);
		ret |= fs19xx_reg_write(priv, 0x3C, lpmctrl);
	}

	ret |= fs19xx_reg_multiread(priv, 0x4C, &tsctrl);
	if (fs19xx_get_bf_val(FS19XX_OFFSTA, tsctrl) &&
	    fs19xx_get_bf_val(FS19XX_TSEN, tsctrl)) {
		fs19xx_set_bf_val(&tsctrl, FS19XX_TSEN, 0);
		ret |= fs19xx_reg_write(priv, 0x4C, tsctrl);
		fsleep(35000);
	}

	fs19xx_set_bf_val(&tsctrl, FS19XX_OFFSTA, 0);
	fs19xx_set_bf_val(&tsctrl, FS19XX_OFF_AUTOEN, 0);
	fs19xx_set_bf_val(&tsctrl, FS19XX_TSEN, 1);
	ret |= fs19xx_reg_write(priv, 0x4C, tsctrl);

	ret |= fs19xx_reg_multiread(priv, 0xBC, &bsgctrl);
	if (fs19xx_get_bf_val(FS19XX_TSCTRL_BSG0, bsgctrl) ||
	    fs19xx_get_bf_val(FS19XX_TSCTRL_BSG1, bsgctrl)) {
		fs19xx_set_bf_val(&bsgctrl, FS19XX_TSCTRL_BSG0, 0);
		fs19xx_set_bf_val(&bsgctrl, FS19XX_TSCTRL_BSG1, 0);
		ret |= fs19xx_reg_write(priv, 0xBC, bsgctrl);
		fsleep(35000);
	}

	priv->cur_scene = 0;
	return ret;
}

static int fs19xx_firmware_load_locked(void)
{
	struct fs19xx_cfg *cfg = &fs19xx_cfg;
	const struct firmware *fw;
	const struct fs19xx_preset_header *hdr;
	struct fs19xx_preset_file *pfile;
	size_t crc_size;
	u16 checksum;
	int ret;

	if (cfg->preset)
		return 0;
	if (!cfg->pdev)
		return -EINVAL;

	dev_info(cfg->pdev, "loading firmware %s\n", cfg->fw_name);
	ret = request_firmware(&fw, cfg->fw_name, cfg->pdev);
	if (ret) {
		dev_err(cfg->pdev, "request firmware %s failed: %d\n",
			cfg->fw_name, ret);
		return ret;
	}

	if (fw->size < sizeof(*hdr) || fw->size < sizeof(*pfile)) {
		dev_err(cfg->pdev, "firmware too small: %zu\n", fw->size);
		ret = -EINVAL;
		goto out;
	}

	hdr = (const struct fs19xx_preset_header *)fw->data;
	if (hdr->size == 0 || hdr->size != fw->size) {
		dev_err(cfg->pdev, "invalid firmware size: hdr=%u fw=%zu\n",
			hdr->size, fw->size);
		ret = -EINVAL;
		goto out;
	}

	crc_size = (fw->size - sizeof(*hdr) + 2) / 2;
	if (offsetof(struct fs19xx_preset_header, ndev) + crc_size * 2 >
	    fw->size) {
		dev_err(cfg->pdev, "invalid firmware checksum range\n");
		ret = -EINVAL;
		goto out;
	}
	checksum = crc16(0, (const u8 *)&hdr->ndev, crc_size * 2);
	if (checksum != hdr->crc16) {
		dev_err(cfg->pdev, "checksum mismatch: 0x%04X != 0x%04X\n",
			checksum, hdr->crc16);
		ret = -EINVAL;
		goto out;
	}

	pfile = kmemdup(fw->data, fw->size, GFP_KERNEL);
	if (!pfile) {
		ret = -ENOMEM;
		goto out;
	}

	cfg->preset = pfile;
	cfg->preset_size = fw->size;
	dev_info(cfg->pdev, "firmware loaded, version 0x%04X, %u devices\n",
		 hdr->version, hdr->ndev);
	ret = 0;

out:
	release_firmware(fw);
	return ret;
}

static void fs19xx_firmware_deinit_locked(void)
{
	kfree(fs19xx_cfg.preset);
	fs19xx_cfg.preset = NULL;
	fs19xx_cfg.preset_size = 0;
}

static int fs19xx_dev_init_locked(struct fs19xx_priv *priv)
{
	struct fs19xx_cfg *cfg = &fs19xx_cfg;
	int ret;

	if (cfg->force_init)
		dev_info(priv->dev, "force init\n");

	ret = fs19xx_check_spkcoef(priv);
	if (ret) {
		dev_dbg(priv->dev, "spkcoef invalid, reinitializing device\n");
		priv->dev_inited = false;
	}

	if (!cfg->force_init && priv->dev_inited)
		return 0;

	ret = fs19xx_init_dev_list(priv);
	if (ret || !priv->dev_list)
		return ret ? ret : -EINVAL;

	priv->dev_inited = true;
	fs19xx_init_info(priv);
	ret = fs19xx_reg_init(priv);
	ret |= fs19xx_shut_down(priv);
	priv->errcode = ret;

	return ret;
}

static int fs19xx_try_init_locked(void)
{
	struct fs19xx_cfg *cfg = &fs19xx_cfg;
	struct fs19xx_priv *priv;
	u16 next_scene;
	int ret;

	if (cfg->dev_count <= 0)
		return -EINVAL;

	cfg->force_scene = cfg->force_init;
	ret = fs19xx_firmware_load_locked();
	if (!cfg->preset) {
		if (cfg->pdev)
			dev_err(cfg->pdev, "invalid firmware, ret: %d\n", ret);
		return ret ? ret : -EINVAL;
	}

	next_scene = cfg->next_scene;
	cfg->next_scene = FS19XX_SCENE_MUSIC;
	list_for_each_entry(priv, &fs19xx_devs, list)
		fs19xx_dev_init_locked(priv);
	cfg->next_scene = next_scene;
	cfg->force_scene = false;
	cfg->force_init = false;

	return 0;
}

static bool fs19xx_skip_device(struct fs19xx_priv *priv)
{
	if (!priv || !priv->dev_inited)
		return true;
	if ((priv->own_scene & fs19xx_cfg.next_scene) == 0)
		return true;

	return false;
}

static int fs19xx_switch_preset(struct fs19xx_priv *priv)
{
	struct fs19xx_cfg *cfg = &fs19xx_cfg;
	int ret = 0;

	if (!cfg->force_scene && priv->cur_scene == cfg->next_scene) {
		dev_dbg(priv->dev, "same scene, skip\n");
		return 0;
	}

	if (cfg->speaker_on)
		ret |= fs19xx_shut_down(priv);

	if ((priv->own_scene & cfg->next_scene) == 0)
		return ret;

	ret |= fs19xx_write_reg_tbl(priv, cfg->next_scene);
	priv->cur_scene = cfg->next_scene;
	if (cfg->speaker_on)
		ret |= fs19xx_start_up(priv);

	return ret;
}

static int fs19xx_swap_channel(struct fs19xx_priv *priv, int next_angle)
{
	u16 left_chn;
	u16 chs12;

	switch (next_angle) {
	case 90:
		left_chn = FS19XX_POS_LBTM | FS19XX_POS_RBTM;
		break;
	case 180:
		left_chn = FS19XX_POS_RTOP | FS19XX_POS_RBTM;
		break;
	case 270:
		left_chn = FS19XX_POS_LTOP | FS19XX_POS_RTOP;
		break;
	case 0:
	default:
		left_chn = FS19XX_POS_LTOP | FS19XX_POS_LBTM;
		break;
	}

	left_chn &= priv->pos_mask;
	chs12 = left_chn ? 1 : 2;
	if (fs19xx_cfg.dev_count == 1 ||
	    priv->pos_mask == FS19XX_POS_MONO)
		chs12 = 3;

	dev_dbg(priv->dev, "pos:0x%02X CHS12:%u\n", priv->pos_mask, chs12);

	return fs19xx_set_bf(priv, FS19XX_CHS12, chs12);
}

static void fs19xx_disable_vddd(void *data)
{
	struct regulator *vddd = data;

	regulator_disable(vddd);
}

static void fs19xx_set_calib_mode(void);
static void fs19xx_speaker_on(void);

static void fs19xx_speaker_on(void)
{
	struct fs19xx_cfg *cfg = &fs19xx_cfg;
	struct fs19xx_priv *priv;
	int ret;

	if (cfg->speaker_on && cfg->next_scene == cfg->cur_scene) {
		dev_dbg(cfg->pdev, "no need to repeat speaker on\n");
		return;
	}
	if (cfg->speaker_on)
		return;

	dev_dbg(cfg->pdev, "scene: 0x%04X\n", cfg->next_scene);
	mutex_lock(&fs19xx_mutex);
	cfg->stream_muted = false;
	ret = fs19xx_try_init_locked();
	if (ret) {
		if (cfg->pdev)
			dev_err(cfg->pdev, "init failed: %d\n", ret);
		mutex_unlock(&fs19xx_mutex);
		return;
	}

	list_for_each_entry(priv, &fs19xx_devs, list) {
		if (fs19xx_skip_device(priv))
			continue;
		fs19xx_switch_preset(priv);
	}
	list_for_each_entry(priv, &fs19xx_devs, list) {
		if (fs19xx_skip_device(priv))
			continue;
		fs19xx_start_up(priv);
	}

	cfg->cur_angle = cfg->next_angle;
	cfg->cur_scene = cfg->next_scene;
	cfg->speaker_on = true;
	mutex_unlock(&fs19xx_mutex);

	fs19xx_set_calib_mode();
}

static void fs19xx_speaker_off(void)
{
	struct fs19xx_cfg *cfg = &fs19xx_cfg;
	struct fs19xx_priv *priv;
	int ret;

	if (!cfg->speaker_on) {
		dev_dbg(cfg->pdev, "no need to repeat speaker off\n");
		return;
	}

	dev_dbg(cfg->pdev, "scene: 0x%04X\n", cfg->next_scene);
	mutex_lock(&fs19xx_mutex);
	cfg->stream_muted = true;
	ret = fs19xx_try_init_locked();
	if (ret) {
		if (cfg->pdev)
			dev_err(cfg->pdev, "try init failed: %d\n", ret);
		mutex_unlock(&fs19xx_mutex);
		return;
	}

	list_for_each_entry(priv, &fs19xx_devs, list) {
		if (fs19xx_skip_device(priv))
			continue;
		fs19xx_shut_down(priv);
	}

	cfg->speaker_on = false;
	cfg->force_calib = false;
	cfg->next_scene = FS19XX_SCENE_MUSIC;
	mutex_unlock(&fs19xx_mutex);
}

static void fs19xx_set_calib_mode(void)
{
	struct fs19xx_cfg *cfg = &fs19xx_cfg;
	struct fs19xx_priv *priv;
	int retry = 0;

	if (!cfg->force_calib)
		return;

	while (!cfg->speaker_on && retry < 50) {
		fsleep(10000);
		retry++;
	}

	mutex_lock(&fs19xx_mutex);
	list_for_each_entry(priv, &fs19xx_devs, list) {
		if (fs19xx_skip_device(priv))
			continue;
		fs19xx_pre_calib(priv);
	}
	cfg->next_scene = FS19XX_SCENE_MUSIC;
	mutex_unlock(&fs19xx_mutex);
}

static void fs19xx_set_scene(int scene)
{
	struct fs19xx_cfg *cfg = &fs19xx_cfg;
	struct fs19xx_priv *priv;
	bool stream_on;

	if (scene < 0 || scene > FS19XX_SCENE_MAX) {
		dev_err(cfg->pdev, "invalid scene: %d\n", scene);
		return;
	}

	stream_on = !cfg->stream_muted;
	if (stream_on) {
		fs19xx_speaker_off();
		fsleep(20000);
	}

	mutex_lock(&fs19xx_mutex);
	if (scene == FS19XX_SCENE_MAX) {
		dev_dbg(cfg->pdev, "calib scene id: %d\n", scene);
		cfg->force_calib = true;
		scene = 0;
	} else {
		cfg->force_calib = false;
	}

	if (cfg->next_scene != BIT(scene) && cfg->speaker_on) {
		list_for_each_entry(priv, &fs19xx_devs, list) {
			if (fs19xx_skip_device(priv))
				continue;
			fs19xx_shut_down(priv);
		}
		fsleep(20000);
	}

	cfg->next_scene = BIT(scene);
	if (cfg->next_scene == FS19XX_SCENE_MUSIC && cfg->ultrasound_on &&
	    !cfg->force_calib)
		cfg->next_scene = FS19XX_SCENE_VOIP_ULTRA;

	list_for_each_entry(priv, &fs19xx_devs, list) {
		if (fs19xx_skip_device(priv))
			continue;
		fs19xx_switch_preset(priv);
	}
	mutex_unlock(&fs19xx_mutex);

	if (stream_on)
		fs19xx_speaker_on();

	if (cfg->speaker_on)
		fs19xx_set_calib_mode();
}

static void fs19xx_set_volume(int volume)
{
	struct fs19xx_cfg *cfg = &fs19xx_cfg;
	struct fs19xx_priv *priv;

	mutex_lock(&fs19xx_mutex);
	if (volume < 0 || volume > FS19XX_VOLUME_MAX)
		volume = FS19XX_VOLUME_MAX;

	cfg->volume = volume;
	if (!cfg->stream_muted) {
		list_for_each_entry(priv, &fs19xx_devs, list) {
			if (fs19xx_skip_device(priv))
				continue;
			fs19xx_config_vol(priv);
		}
	}
	mutex_unlock(&fs19xx_mutex);
}

static void fs19xx_stereo_rotation(int next_angle)
{
	struct fs19xx_cfg *cfg = &fs19xx_cfg;
	struct fs19xx_priv *priv;

	if (next_angle >= 360)
		next_angle %= 360;
	if (cfg->cur_angle == next_angle)
		return;

	mutex_lock(&fs19xx_mutex);
	dev_dbg(cfg->pdev, "scene:0x%04X angle:%d\n",
		cfg->next_scene, next_angle);
	cfg->next_angle = next_angle;
	if (cfg->stream_muted || !(cfg->next_scene & FS19XX_SCENE_MUSIC)) {
		mutex_unlock(&fs19xx_mutex);
		return;
	}

	list_for_each_entry(priv, &fs19xx_devs, list) {
		if (fs19xx_skip_device(priv))
			continue;
		fs19xx_swap_channel(priv, cfg->next_angle);
	}
	cfg->cur_angle = cfg->next_angle;
	mutex_unlock(&fs19xx_mutex);
}

static void fs19xx_set_i2s_clocks(u32 rate, u32 bclk)
{
	mutex_lock(&fs19xx_mutex);
	fs19xx_cfg.i2s_bclk = bclk;
	fs19xx_cfg.i2s_srate = rate;
	if (rate == 32000)
		fs19xx_cfg.i2s_bclk += 32;
	mutex_unlock(&fs19xx_mutex);
}

static int fs19xx_get_scene_index(u16 scene)
{
	int index = 0;

	while (scene) {
		scene >>= 1;
		if (scene == 0)
			break;
		index++;
	}

	return index;
}

static int fs19xx_scene_get(struct snd_kcontrol *kcontrol,
			    struct snd_ctl_elem_value *ucontrol)
{
	struct fs19xx_cfg *cfg = &fs19xx_cfg;
	int scene_index = fs19xx_get_scene_index(cfg->next_scene);

	ucontrol->value.integer.value[0] = scene_index;
	dev_dbg(cfg->pdev, "scene:0x%04X BIT(%d)\n",
		cfg->next_scene, scene_index);

	return 0;
}

static int fs19xx_scene_put(struct snd_kcontrol *kcontrol,
			    struct snd_ctl_elem_value *ucontrol)
{
	int next_scene = ucontrol->value.integer.value[0];

	fs19xx_set_scene(next_scene);
	return 0;
}

static int fs19xx_volume_get(struct snd_kcontrol *kcontrol,
			     struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.integer.value[0] = fs19xx_cfg.volume;
	return 0;
}

static int fs19xx_volume_put(struct snd_kcontrol *kcontrol,
			     struct snd_ctl_elem_value *ucontrol)
{
	fs19xx_set_volume(ucontrol->value.integer.value[0]);
	return 0;
}

static int fs19xx_stop_get(struct snd_kcontrol *kcontrol,
			   struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.integer.value[0] = fs19xx_cfg.force_mute;
	return 0;
}

static int fs19xx_stop_put(struct snd_kcontrol *kcontrol,
			   struct snd_ctl_elem_value *ucontrol)
{
	struct fs19xx_cfg *cfg = &fs19xx_cfg;
	int stop = ucontrol->value.integer.value[0];

	if (stop) {
		cfg->force_mute = true;
		fs19xx_speaker_off();
	} else {
		cfg->force_mute = false;
		fs19xx_speaker_on();
	}

	return 0;
}

static int fs19xx_amp_get(struct snd_kcontrol *kcontrol,
			  struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.integer.value[0] = fs19xx_cfg.speaker_on;
	return 0;
}

static int fs19xx_amp_put(struct snd_kcontrol *kcontrol,
			  struct snd_ctl_elem_value *ucontrol)
{
	int enable = ucontrol->value.integer.value[0];

	if (enable)
		fs19xx_speaker_on();
	else
		fs19xx_speaker_off();

	return 0;
}

static int fs19xx_rotation_get(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.integer.value[0] = fs19xx_cfg.cur_angle;
	return 0;
}

static int fs19xx_rotation_put(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_value *ucontrol)
{
	fs19xx_stereo_rotation(ucontrol->value.integer.value[0]);
	return 0;
}

static int fs19xx_ultrasound_get(struct snd_kcontrol *kcontrol,
				 struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.integer.value[0] = fs19xx_cfg.ultrasound_on;
	return 0;
}

static int fs19xx_ultrasound_put(struct snd_kcontrol *kcontrol,
				 struct snd_ctl_elem_value *ucontrol)
{
	struct fs19xx_cfg *cfg = &fs19xx_cfg;

	cfg->ultrasound_on = !!ucontrol->value.integer.value[0];
	if (cfg->ultrasound_on && cfg->next_scene == FS19XX_SCENE_MUSIC)
		fs19xx_set_scene(4);
	else if (!cfg->ultrasound_on &&
		 cfg->next_scene == FS19XX_SCENE_VOIP_ULTRA)
		fs19xx_set_scene(0);

	return 0;
}

static int fs19xx_spksw_get(struct snd_kcontrol *kcontrol,
			    struct snd_ctl_elem_value *ucontrol)
{
	struct fs19xx_cfg *cfg = &fs19xx_cfg;
	int current_level;

	if (!cfg->spksw_gpio) {
		ucontrol->value.integer.value[0] = cfg->spksw_level;
		return 0;
	}

	current_level = gpiod_get_value_cansleep(cfg->spksw_gpio);
	if (current_level < 0) {
		ucontrol->value.integer.value[0] = cfg->spksw_level;
	} else {
		ucontrol->value.integer.value[0] = current_level;
		cfg->spksw_level = current_level;
	}

	return 0;
}

static int fs19xx_spksw_put(struct snd_kcontrol *kcontrol,
			    struct snd_ctl_elem_value *ucontrol)
{
	struct fs19xx_cfg *cfg = &fs19xx_cfg;
	int level = ucontrol->value.integer.value[0];

	if (cfg->spksw_gpio)
		gpiod_set_value_cansleep(cfg->spksw_gpio, !!level);

	return 0;
}

static const struct snd_kcontrol_new fs19xx_snd_controls[] = {
	SOC_SINGLE_EXT("FSM_Scene", SND_SOC_NOPM, 0, FS19XX_SCENE_MAX, 0,
		       fs19xx_scene_get, fs19xx_scene_put),
	SOC_SINGLE_EXT("FSM_Volume", SND_SOC_NOPM, 0, FS19XX_VOLUME_MAX, 0,
		       fs19xx_volume_get, fs19xx_volume_put),
	SOC_SINGLE_EXT("FSM_Stop", SND_SOC_NOPM, 0, 1, 0,
		       fs19xx_stop_get, fs19xx_stop_put),
	SOC_SINGLE_EXT("FSM_AMP_ON", SND_SOC_NOPM, 0, 1, 0,
		       fs19xx_amp_get, fs19xx_amp_put),
	SOC_SINGLE_EXT("FSM_Rotation", SND_SOC_NOPM, 0, 360, 0,
		       fs19xx_rotation_get, fs19xx_rotation_put),
	SOC_SINGLE_EXT("FSM_Ultrasound_Enable", SND_SOC_NOPM, 0, 1, 0,
		       fs19xx_ultrasound_get, fs19xx_ultrasound_put),
	SOC_SINGLE_EXT("FSM_SW_GPIO", SND_SOC_NOPM, 0, 0x3, 0,
		       fs19xx_spksw_get, fs19xx_spksw_put),
};

static const struct snd_soc_dapm_widget fs19xx_dapm_widgets[] = {
	SND_SOC_DAPM_AIF_IN("AIF IN", "AIF Playback", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_OUT("AIF OUT", "AIF Capture", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_OUTPUT("OUTL"),
	SND_SOC_DAPM_INPUT("AEC Loopback"),
};

static const struct snd_soc_dapm_route fs19xx_dapm_routes[] = {
	{ "OUTL", NULL, "AIF IN" },
	{ "AIF OUT", NULL, "AEC Loopback" },
};

static int fs19xx_dai_startup(struct snd_pcm_substream *substream,
			      struct snd_soc_dai *dai)
{
	int ret;

	if (!substream->runtime)
		return 0;

	ret = snd_pcm_hw_constraint_mask64(substream->runtime,
					   SNDRV_PCM_HW_PARAM_FORMAT,
					   FS19XX_FORMATS);
	if (ret < 0)
		return ret;

	return snd_pcm_hw_constraint_list(substream->runtime, 0,
					  SNDRV_PCM_HW_PARAM_RATE,
					  &fs19xx_constraints);
}

static int fs19xx_dai_set_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	dev_dbg(fs19xx_cfg.pdev, "fmt: 0x%X\n", fmt);
	return 0;
}

static int fs19xx_dai_set_sysclk(struct snd_soc_dai *dai, int clk_id,
				 unsigned int freq, int dir)
{
	dev_dbg(fs19xx_cfg.pdev, "freq:%u\n", freq);
	return 0;
}

static int fs19xx_dai_hw_params(struct snd_pcm_substream *substream,
				struct snd_pcm_hw_params *params,
				struct snd_soc_dai *dai)
{
	snd_pcm_format_t format = params_format(params);
	int srate = params_rate(params);
	int chn_size = snd_pcm_format_physical_width(format);
	int channel = params_channels(params);
	int bclk;

	bclk = srate * chn_size * channel;
	fs19xx_set_i2s_clocks(srate, bclk);

	dev_dbg(fs19xx_cfg.pdev, "srate:%d chn:%d chn_size:%d bclk:%d\n",
		srate, channel, chn_size, bclk);

	return 0;
}

static int fs19xx_dai_mute(struct snd_soc_dai *dai, int mute, int stream)
{
	if (stream != SNDRV_PCM_STREAM_PLAYBACK)
		return 0;

	if (mute)
		fs19xx_speaker_off();
	else
		fs19xx_speaker_on();

	return 0;
}

static const struct snd_soc_dai_ops fs19xx_dai_ops = {
	.startup	= fs19xx_dai_startup,
	.set_fmt	= fs19xx_dai_set_fmt,
	.set_sysclk	= fs19xx_dai_set_sysclk,
	.hw_params	= fs19xx_dai_hw_params,
	.mute_stream	= fs19xx_dai_mute,
};

static struct snd_soc_dai_driver fs19xx_dai = {
	.name = FS19XX_DEFAULT_DAI_NAME,
	.playback = {
		.stream_name = "AIF Playback",
		.channels_min = 1,
		.channels_max = 4,
		.rates = FS19XX_RATES,
		.formats = FS19XX_FORMATS,
	},
	.capture = {
		.stream_name = "AIF Capture",
		.channels_min = 1,
		.channels_max = 4,
		.rates = FS19XX_RATES,
		.formats = FS19XX_FORMATS,
	},
	.ops = &fs19xx_dai_ops,
};

static int fs19xx_component_probe(struct snd_soc_component *cmpnt)
{
	struct fs19xx_priv *priv = snd_soc_component_get_drvdata(cmpnt);
	int ret = 0;

	if (!priv)
		return -EINVAL;

	if (priv->id == 0) {
		mutex_lock(&fs19xx_mutex);
		fs19xx_cfg.pdev = cmpnt->dev;
		ret = fs19xx_firmware_load_locked();
		if (!ret)
			ret = fs19xx_try_init_locked();
		mutex_unlock(&fs19xx_mutex);
		if (ret)
			dev_err(priv->dev,
				"firmware init failed: %d, retry on playback\n",
				ret);
	}

	return 0;
}

static void fs19xx_component_remove(struct snd_soc_component *cmpnt)
{
}

static const struct snd_soc_component_driver fs19xx_component_driver = {
	.probe			= fs19xx_component_probe,
	.remove			= fs19xx_component_remove,
	.controls		= fs19xx_snd_controls,
	.num_controls		= ARRAY_SIZE(fs19xx_snd_controls),
	.dapm_widgets		= fs19xx_dapm_widgets,
	.num_dapm_widgets	= ARRAY_SIZE(fs19xx_dapm_widgets),
	.dapm_routes		= fs19xx_dapm_routes,
	.num_dapm_routes	= ARRAY_SIZE(fs19xx_dapm_routes),
};

static const struct regmap_config fs19xx_regmap_config = {
	.reg_bits		= 8,
	.val_bits		= 16,
	.val_format_endian	= REGMAP_ENDIAN_BIG,
	.max_register		= FS19XX_REG_CACHE_MAX,
};

static void fs19xx_reset_config_locked(void)
{
	fs19xx_cfg.volume = FS19XX_VOLUME_MAX;
	fs19xx_cfg.next_scene = FS19XX_SCENE_MUSIC;
	fs19xx_cfg.cur_scene = FS19XX_SCENE_MUSIC;
	fs19xx_cfg.i2s_bclk = 6144000;
	fs19xx_cfg.i2s_srate = 96000;
	fs19xx_cfg.stream_muted = true;
	fs19xx_cfg.speaker_on = false;
	fs19xx_cfg.force_mute = false;
	fs19xx_cfg.ultrasound_on = false;
	fs19xx_cfg.force_calib = false;
	fs19xx_cfg.force_scene = false;
	fs19xx_cfg.force_init = false;
	fs19xx_cfg.cur_angle = 0;
	fs19xx_cfg.next_angle = 0;
	fs19xx_cfg.spksw_level = 0;
	fs19xx_cfg.dev_count = 0;
	fs19xx_cfg.fw_name = FS19XX_DEFAULT_FW_NAME;
	fs19xx_cfg.pdev = NULL;
	fs19xx_cfg.spksw_gpio = NULL;
}

static int fs19xx_parse_dts(struct fs19xx_priv *priv)
{
	struct device *dev = priv->dev;
	struct device_node *np = dev->of_node;
	const char *fw_name;

	priv->spksw_gpio = devm_gpiod_get_optional(dev, "spksw",
						   GPIOD_OUT_LOW);
	if (IS_ERR(priv->spksw_gpio))
		return dev_err_probe(dev, PTR_ERR(priv->spksw_gpio),
				     "failed to get spksw gpio\n");

	priv->fw_name = FS19XX_DEFAULT_FW_NAME;
	if (np && !of_property_read_string(np, "firmware-name", &fw_name))
		priv->fw_name = fw_name;

	return 0;
}

static int fs19xx_i2c_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct fs19xx_priv *priv;
	u16 id = 0;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;
	priv->client = client;
	priv->addr = client->addr;
	priv->is19xx = true;
	i2c_set_clientdata(client, priv);

	priv->regmap = devm_regmap_init_i2c(client, &fs19xx_regmap_config);
	if (IS_ERR(priv->regmap))
		return dev_err_probe(dev, PTR_ERR(priv->regmap),
				     "failed to init regmap\n");

	ret = fs19xx_parse_dts(priv);
	if (ret)
		return ret;

	priv->vddd = devm_regulator_get_optional(dev, "vddd");
	if (IS_ERR(priv->vddd)) {
		ret = PTR_ERR(priv->vddd);
		if (ret != -ENODEV)
			return dev_err_probe(dev, ret,
					     "failed to get vddd supply\n");
		priv->vddd = NULL;
	}

	if (priv->vddd) {
		ret = regulator_enable(priv->vddd);
		if (ret)
			return dev_err_probe(dev, ret,
					     "failed to enable vddd supply\n");
		fsleep(10000);
		ret = devm_add_action_or_reset(dev, fs19xx_disable_vddd,
					       priv->vddd);
		if (ret)
			return ret;
	}

	priv->reset_gpio = devm_gpiod_get_optional(dev, "reset",
						   GPIOD_OUT_HIGH);
	if (IS_ERR(priv->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(priv->reset_gpio),
				     "failed to get reset gpio\n");

	if (priv->reset_gpio) {
		fsleep(10000);
		gpiod_set_value_cansleep(priv->reset_gpio, 0);
		fsleep(1000);
	}

	ret = fs19xx_reg_read(priv, FS19XX_REG_DEVID, &id);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read device ID\n");

	if (FS19XX_HIGH8(id) != FS19XX_CHIP_ID_FS1958 &&
	    FS19XX_HIGH8(id) != FS19XX_CHIP_ID_FS19XX)
		return dev_err_probe(dev, -ENODEV, "unknown DEVID: 0x%04X\n", id);

	priv->version = id;
	dev_info(dev, "FourSemi FS19xx smart PA detected, DEVID 0x%04X\n", id);

	mutex_lock(&fs19xx_mutex);
	priv->id = fs19xx_cfg.dev_count++;
	list_add_tail(&priv->list, &fs19xx_devs);
	if (priv->id == 0) {
		fs19xx_cfg.pdev = dev;
		fs19xx_cfg.fw_name = priv->fw_name;
	}
	if (priv->spksw_gpio && !fs19xx_cfg.spksw_gpio)
		fs19xx_cfg.spksw_gpio = priv->spksw_gpio;
	mutex_unlock(&fs19xx_mutex);

	if (priv->id == 0) {
		ret = snd_soc_register_component(dev, &fs19xx_component_driver,
						 &fs19xx_dai, 1);
		if (ret) {
			mutex_lock(&fs19xx_mutex);
			if (priv->spksw_gpio &&
			    fs19xx_cfg.spksw_gpio == priv->spksw_gpio)
				fs19xx_cfg.spksw_gpio = NULL;
			list_del(&priv->list);
			fs19xx_cfg.dev_count--;
			if (fs19xx_cfg.pdev == dev)
				fs19xx_cfg.pdev = NULL;
			if (fs19xx_cfg.dev_count == 0) {
				fs19xx_firmware_deinit_locked();
				fs19xx_reset_config_locked();
			}
			mutex_unlock(&fs19xx_mutex);
			return dev_err_probe(dev, ret,
					     "failed to register component\n");
		}
	}

	dev_info(dev, "i2c probe completed\n");
	return 0;
}

static void fs19xx_i2c_remove(struct i2c_client *client)
{
	struct fs19xx_priv *priv = i2c_get_clientdata(client);

	if (!priv)
		return;

	if (priv->id == 0)
		snd_soc_unregister_component(priv->dev);

	mutex_lock(&fs19xx_mutex);
	if (priv->spksw_gpio && fs19xx_cfg.spksw_gpio == priv->spksw_gpio)
		fs19xx_cfg.spksw_gpio = NULL;
	list_del(&priv->list);
	if (fs19xx_cfg.dev_count > 0)
		fs19xx_cfg.dev_count--;
	if (fs19xx_cfg.dev_count == 0) {
		fs19xx_firmware_deinit_locked();
		fs19xx_reset_config_locked();
	} else if (fs19xx_cfg.pdev == priv->dev) {
		fs19xx_cfg.pdev = NULL;
	}
	mutex_unlock(&fs19xx_mutex);

	dev_info(priv->dev, "i2c removed\n");
}

static const struct i2c_device_id fs19xx_i2c_id[] = {
	{ "fs16xx", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, fs19xx_i2c_id);

static const struct of_device_id fs19xx_of_match[] = {
	{ .compatible = "foursemi,fs16xx" },
	{ }
};
MODULE_DEVICE_TABLE(of, fs19xx_of_match);

static struct i2c_driver fs19xx_i2c_driver = {
	.driver = {
		.name = "fs19xx",
		.of_match_table = fs19xx_of_match,
	},
	.probe = fs19xx_i2c_probe,
	.remove = fs19xx_i2c_remove,
	.id_table = fs19xx_i2c_id,
};
module_i2c_driver(fs19xx_i2c_driver);

MODULE_AUTHOR("Fourier Semiconductor Inc.");
MODULE_DESCRIPTION("FourSemi FS19xx/FS1958 Smart Audio Amplifier driver");
MODULE_LICENSE("GPL");
