// SPDX-License-Identifier: GPL-2.0-only
/*
 * Novatek NT37706 AMOLED DSI panel driver
 *
 * The NT37706 is used in the 1220x2712 120 Hz panel found in the
 * Xiaomi Redmi Note 13 Pro 5G (garnet).
 *
 * The initialization sequence was derived from the vendor device tree
 * (dsi-panel-n16-42-02-0b-dsc-vid.dtsi).
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#include <drm/display/drm_dsc.h>
#include <drm/display/drm_dsc_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

#include <video/mipi_display.h>

struct nt37706_panel {
	struct drm_panel panel;
	struct drm_connector *connector;
	struct mipi_dsi_device *dsi;
	struct drm_dsc_config dsc;
	struct gpio_desc *reset_gpio;
	struct regulator_bulk_data supplies[3];
	bool n16_pa;
	bool prepared;
	bool boot_reuse_tried;
	u8 boot_gamma;
	bool id_read;
};

/*
 * On the first prepare only, keep the N16 PA panel as the bootloader left it
 * (no reset, no init) if its supplies are on and reset is released.
 */
static bool pa_reuse_boot = true;
module_param(pa_reuse_boot, bool, 0444);
MODULE_PARM_DESC(pa_reuse_boot, "Reuse the boot-initialised N16 PA panel on first prepare (default: on)");

static const struct regulator_bulk_data nt37706_supplies[] = {
	{ .supply = "vddio" },
	{ .supply = "vci" },
	{ .supply = "vddd" },
};

static inline struct nt37706_panel *to_nt37706_panel(struct drm_panel *panel)
{
	return container_of(panel, struct nt37706_panel, panel);
}

/*
 * The vendor DSI stack sends every init command as a DCS long write (0x39),
 * even when the payload is only one or two bytes. The generic DCS helpers pick
 * a short write (0x05/0x15) for those, which the host/DDIC combination does not
 * accept (first short write after the page switch times out with -110).
 * Always use long writes for the init sequence.
 */
static void nt37706_long_write(struct mipi_dsi_multi_context *ctx,
			       const u8 *data, size_t len)
{
	struct mipi_dsi_device *dsi = ctx->dsi;
	struct mipi_dsi_msg msg = {
		.channel = dsi->channel,
		.type = MIPI_DSI_DCS_LONG_WRITE,
		.tx_buf = data,
		.tx_len = len,
	};
	ssize_t ret;

	if (ctx->accum_err)
		return;

	if (dsi->mode_flags & MIPI_DSI_MODE_LPM)
		msg.flags |= MIPI_DSI_MSG_USE_LPM;

	ret = dsi->host->ops->transfer(dsi->host, &msg);
	if (ret < 0) {
		dev_err(&dsi->dev, "long write 0x%02x failed: %zd\n",
			data[0], ret);
		ctx->accum_err = ret;
	}
}

#define nt37706_write_seq(ctx, cmd, seq...)				\
	do {								\
		static const u8 d[] = { cmd, seq };			\
		nt37706_long_write(ctx, d, ARRAY_SIZE(d));		\
	} while (0)

#include "panel-xiaomi-n16-pa.h"

/* Android cmds@60/90/120 differ only in the 0x6c parameter. */
static u8 n16_pa_mode_gamma(const struct drm_display_mode *mode)
{
	switch (drm_mode_vrefresh(mode)) {
	case 120:
		return 2;
	case 90:
		return 1;
	default:
		return 0;
	}
}

static u8 n16_pa_gamma(struct nt37706_panel *ctx)
{
	struct drm_connector *connector = ctx->connector;

	if (!connector || !connector->state || !connector->state->crtc)
		return 0;

	return n16_pa_mode_gamma(&connector->state->crtc->state->mode);
}

#define NT37706_SWITCH_PAGE	0xf0

#define nt37706_switch_page(dsi_ctx, page) \
	nt37706_write_seq((dsi_ctx), NT37706_SWITCH_PAGE, \
			  0x55, 0xaa, 0x52, 0x08, (page))

static void nt37706_reset(struct nt37706_panel *ctx)
{
	unsigned int high = ctx->n16_pa ? 20000 : 11000;
	unsigned int low = ctx->n16_pa ? 5000 : 1000;

	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(high, high + 1000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(low, low + 1000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(high, high + 1000);
}

static bool n16_pa_read_id(struct mipi_dsi_device *dsi)
{
	unsigned long flags = dsi->mode_flags;
	u8 id[3];
	int i;

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	for (i = 0; i < ARRAY_SIZE(id); i++)
		if (mipi_dsi_dcs_read(dsi, 0xda + i, &id[i], 1) != 1)
			break;
	dsi->mode_flags = flags;
	if (i == ARRAY_SIZE(id)) {
		dev_info(&dsi->dev, "PA DCS ID: %3ph\n", id);
		return true;
	}
	dev_warn(&dsi->dev, "PA DCS ID unavailable at %#x\n", 0xda + i);
	return false;
}

static void n16_pa_read_status(struct mipi_dsi_device *dsi, const char *stage)
{
	unsigned long flags = dsi->mode_flags;
	u8 power = 0, dbv[2] = {};
	ssize_t ret;

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	ret = mipi_dsi_dcs_read(dsi, MIPI_DCS_GET_POWER_MODE, &power, 1);
	if (ret == 1) {
		dev_info(&dsi->dev, "PA %s: power mode=%#02x\n", stage, power);
		ret = mipi_dsi_dcs_read(dsi, MIPI_DCS_GET_DISPLAY_BRIGHTNESS,
					dbv, sizeof(dbv));
		if (ret == sizeof(dbv))
			dev_info(&dsi->dev, "PA %s: DBV=%02x%02x\n", stage, dbv[0], dbv[1]);
		else
			dev_warn(&dsi->dev, "PA %s: DBV read returned %zd\n", stage, ret);
	} else {
		dev_warn(&dsi->dev, "PA %s: power read returned %zd\n", stage, ret);
	}
	dsi->mode_flags = flags;
}

/* Must run before nt37706_power_on() so the supply state is the boot state. */
static bool n16_pa_boot_state_ok(struct nt37706_panel *ctx)
{
	struct device *dev = &ctx->dsi->dev;
	int i, val;

	if (!ctx->n16_pa || !pa_reuse_boot || ctx->boot_reuse_tried)
		return false;
	ctx->boot_reuse_tried = true;

	for (i = 0; i < ARRAY_SIZE(ctx->supplies); i++) {
		val = regulator_is_enabled(ctx->supplies[i].consumer);
		/* <0 (e.g. -EINVAL): state unknown, not off. */
		if (!val)
			goto fallback;
	}

	val = gpiod_get_value_cansleep(ctx->reset_gpio);
	if (val)
		goto fallback;

	return true;

fallback:
	dev_info(dev, "boot panel state not reusable, reinitializing\n");
	return false;
}

static int nt37706_on(struct nt37706_panel *ctx)
{
	struct mipi_dsi_device *dsi = ctx->dsi;
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = dsi };
	struct drm_dsc_picture_parameter_set pps;

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	if (ctx->n16_pa) {
		n16_pa_on(&dsi_ctx, n16_pa_gamma(ctx));
		/*
		 * Android marks this panel config-by-manufacture-cmd, but after a
		 * reset its DSC decoder still needs the standard PPS, as sent by
		 * the bootloader. Without it the picture is moving noise.
		 */
		drm_dsc_pps_payload_pack(&pps, &ctx->dsc);
		mipi_dsi_picture_parameter_set_multi(&dsi_ctx, &pps);
		if (!dsi_ctx.accum_err)
			n16_pa_read_status(dsi, "after init");
		dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
		return dsi_ctx.accum_err;
	}

	nt37706_switch_page(&dsi_ctx, 0x00);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x03);
	nt37706_write_seq(&dsi_ctx, 0xc0, 0x21);
	nt37706_write_seq(&dsi_ctx, 0xdf, 0x09);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x01);
	nt37706_write_seq(&dsi_ctx, 0xdf, 0x40);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x31);
	nt37706_write_seq(&dsi_ctx, 0xdf, 0x00, 0x1a);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x34);
	nt37706_write_seq(&dsi_ctx, 0xdf, 0x23);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x2d);
	nt37706_write_seq(&dsi_ctx, 0xc0, 0x00, 0x32, 0x00, 0x04, 0x50);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x01);
	nt37706_write_seq(&dsi_ctx, 0xc7, 0x01);
	nt37706_switch_page(&dsi_ctx, 0x01);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x2a);
	nt37706_write_seq(&dsi_ctx, 0xb9, 0x10);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x0c);
	nt37706_write_seq(&dsi_ctx, 0xb9, 0x1a);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x05);
	nt37706_write_seq(&dsi_ctx, 0xe3, 0x00, 0x00);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x0a);
	nt37706_write_seq(&dsi_ctx, 0xe3, 0x00, 0x00, 0x00, 0x00);
	nt37706_switch_page(&dsi_ctx, 0x08);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0xce);
	nt37706_write_seq(&dsi_ctx, 0xbc, 0x01);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0xcf);
	nt37706_write_seq(&dsi_ctx, 0xbc, 0x01, 0x11, 0x00, 0xb6,
				     0x01, 0x11, 0x00, 0x44);
	nt37706_write_seq(&dsi_ctx, 0xbe, 0x03);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x0c);
	nt37706_write_seq(&dsi_ctx, 0xe9, 0x1d, 0x36, 0x0f, 0xd6,
				     0x1c, 0x51, 0x0f, 0xab);
	nt37706_write_seq(&dsi_ctx, 0x88, 0x81, 0x02, 0x61, 0x09, 0x85);
	nt37706_write_seq(&dsi_ctx, 0xff, 0xaa, 0x55, 0xa5, 0x80);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x2a);
	nt37706_write_seq(&dsi_ctx, 0xf4, 0x08);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x46);
	nt37706_write_seq(&dsi_ctx, 0xf4, 0x07, 0x09);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x4a);
	nt37706_write_seq(&dsi_ctx, 0xf4, 0x08, 0x0a);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x56);
	nt37706_write_seq(&dsi_ctx, 0xf4, 0x44, 0x44);
	nt37706_write_seq(&dsi_ctx, 0xff, 0xaa, 0x55, 0xa5, 0x81);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x3c);
	nt37706_write_seq(&dsi_ctx, 0xf5, 0x84);
	nt37706_write_seq(&dsi_ctx, 0x17, 0x03);
	nt37706_write_seq(&dsi_ctx, 0x71, 0x00);
	nt37706_write_seq(&dsi_ctx, 0x8d, 0x00, 0x00, 0x04, 0xc3,
				     0x00, 0x00, 0x0a, 0x97);
	nt37706_write_seq(&dsi_ctx, 0x2a, 0x00, 0x00, 0x04, 0xc3);
	nt37706_write_seq(&dsi_ctx, 0x2b, 0x00, 0x00, 0x0a, 0x97);
	nt37706_write_seq(&dsi_ctx, 0x90, 0x03, 0x43);
	nt37706_write_seq(&dsi_ctx, 0x91, 0xab, 0xa8, 0x00, 0x0c,
				     0xc2, 0x00, 0x02, 0x32, 0x01, 0x31,
				     0x00, 0x08, 0x08, 0xbb, 0x07, 0x7b,
				     0x10, 0xf0);
	nt37706_write_seq(&dsi_ctx, 0x3b, 0x00, 0x0b, 0x00, 0x2d,
				     0x00, 0x0b, 0x03, 0xcd, 0x00, 0x0b,
				     0x0a, 0xfd);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x10);
	nt37706_write_seq(&dsi_ctx, 0x3b, 0x00, 0x0b, 0x00, 0x2d);
	nt37706_write_seq(&dsi_ctx, 0x35, 0x00);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x04);
	nt37706_write_seq(&dsi_ctx, 0x51, 0x00, 0x00);
	nt37706_write_seq(&dsi_ctx, 0x53, 0x20);
	nt37706_write_seq(&dsi_ctx, 0x57, 0x00);
	nt37706_write_seq(&dsi_ctx, 0x2f, 0x00);
	nt37706_write_seq(&dsi_ctx, 0x26, 0x00);
	nt37706_write_seq(&dsi_ctx, 0x5f, 0x04, 0x40);
	nt37706_switch_page(&dsi_ctx, 0x00);
	nt37706_write_seq(&dsi_ctx, 0xbe, 0x47, 0x45);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x05);
	nt37706_write_seq(&dsi_ctx, 0xbe, 0x28);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x19);
	nt37706_write_seq(&dsi_ctx, 0xbe, 0x10, 0x91, 0x00, 0xab);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x0d);
	nt37706_write_seq(&dsi_ctx, 0xd8, 0x02);
	nt37706_switch_page(&dsi_ctx, 0x07);
	nt37706_write_seq(&dsi_ctx, 0xb0, 0x8c, 0xc0, 0x78,
				     0x70, 0x00, 0x00);
	nt37706_write_seq(&dsi_ctx, 0xb1, 0x1c, 0x0c, 0x00,
				     0x0c, 0x1c, 0x00);
	nt37706_write_seq(&dsi_ctx, 0xb2, 0x28, 0x28, 0x28,
				     0x28, 0x28, 0x28, 0x28, 0x28, 0x28);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x36);
	nt37706_write_seq(&dsi_ctx, 0xb2, 0x32, 0x32, 0x32,
				     0x32, 0x32, 0x32, 0x32, 0x32, 0x32,
				     0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c,
				     0x0c, 0x0c, 0x0c);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x09);
	nt37706_write_seq(&dsi_ctx, 0xb2, 0x28, 0x28, 0x28,
				     0x28, 0x28, 0x28, 0x28, 0x28, 0x28);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x48);
	nt37706_write_seq(&dsi_ctx, 0xb2, 0x32, 0x32, 0x32,
				     0x32, 0x32, 0x32, 0x32, 0x32, 0x32,
				     0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c,
				     0x0c, 0x0c, 0x0c);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x1b);
	nt37706_write_seq(&dsi_ctx, 0xb2, 0x28, 0x28, 0x28,
				     0x28, 0x28, 0x28, 0x28, 0x28, 0x28);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x6c);
	nt37706_write_seq(&dsi_ctx, 0xb2, 0x32, 0x32, 0x32,
				     0x32, 0x32, 0x32, 0x32, 0x32, 0x32,
				     0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c,
				     0x0c, 0x0c, 0x0c);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x24);
	nt37706_write_seq(&dsi_ctx, 0xb2, 0x28, 0x28, 0x28,
				     0x28, 0x28, 0x28, 0x28, 0x28, 0x28);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x7e);
	nt37706_write_seq(&dsi_ctx, 0xb2, 0x32, 0x32, 0x32,
				     0x32, 0x32, 0x32, 0x32, 0x32, 0x32,
				     0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c,
				     0x0c, 0x0c, 0x0c);
	nt37706_write_seq(&dsi_ctx, 0xb3, 0x6c);
	nt37706_switch_page(&dsi_ctx, 0x01);
	nt37706_write_seq(&dsi_ctx, 0xea, 0x91);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x08);
	nt37706_write_seq(&dsi_ctx, 0xea, 0x48);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x0b);
	nt37706_write_seq(&dsi_ctx, 0xea, 0x91);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x13);
	nt37706_write_seq(&dsi_ctx, 0xea, 0x72);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x04);
	nt37706_write_seq(&dsi_ctx, 0xc3, 0x0a);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x09);
	nt37706_write_seq(&dsi_ctx, 0xc3, 0x0a);
	nt37706_switch_page(&dsi_ctx, 0x01);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x03);
	nt37706_write_seq(&dsi_ctx, 0xc7, 0xc7);
	nt37706_switch_page(&dsi_ctx, 0x00);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x02);
	nt37706_write_seq(&dsi_ctx, 0xbe, 0x4c, 0x4b);
	nt37706_switch_page(&dsi_ctx, 0x01);
	nt37706_write_seq(&dsi_ctx, 0xd1, 0x07, 0x04, 0x04);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x08);
	nt37706_write_seq(&dsi_ctx, 0xd1, 0x01);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x0b);
	nt37706_write_seq(&dsi_ctx, 0xd1, 0x01);
	nt37706_write_seq(&dsi_ctx, 0x11, 0x00);
	mipi_dsi_msleep(&dsi_ctx, 120);
	nt37706_write_seq(&dsi_ctx, 0x29, 0x00);
	nt37706_switch_page(&dsi_ctx, 0x04);
	nt37706_write_seq(&dsi_ctx, 0xcb, 0x66);
	nt37706_write_seq(&dsi_ctx, 0xdd, 0x05, 0x08, 0x1f,
				     0x3e, 0x9b);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x05);
	nt37706_write_seq(&dsi_ctx, 0xdd, 0x05, 0x08, 0x1f,
				     0x3e, 0x9b);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x0a);
	nt37706_write_seq(&dsi_ctx, 0xdd, 0x05, 0x08, 0x1f,
				     0x3e, 0x9b);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x0f);
	nt37706_write_seq(&dsi_ctx, 0xdd, 0x05, 0x08, 0x1f,
				     0x3e, 0x9b);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x14);
	nt37706_write_seq(&dsi_ctx, 0xdd, 0x05, 0x08, 0x1f,
				     0x3e, 0x9b);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x19);
	nt37706_write_seq(&dsi_ctx, 0xdd, 0x05, 0x08, 0x1f,
				     0x3e, 0x9b);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x5a);
	nt37706_write_seq(&dsi_ctx, 0xd2, 0x10, 0x10, 0x10,
				     0x10, 0x10, 0x14);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x60);
	nt37706_write_seq(&dsi_ctx, 0xd2, 0x10, 0x10, 0x10,
				     0x10, 0x10, 0x0c);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x66);
	nt37706_write_seq(&dsi_ctx, 0xd2, 0x12, 0x12, 0x12,
				     0x12, 0x12, 0x0c);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x6c);
	nt37706_write_seq(&dsi_ctx, 0xd2, 0x12, 0x12, 0x12,
				     0x12, 0x12, 0x0a);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x72);
	nt37706_write_seq(&dsi_ctx, 0xd2, 0x12, 0x12, 0x12,
				     0x12, 0x12, 0x08);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x78);
	nt37706_write_seq(&dsi_ctx, 0xd2, 0x28, 0x28, 0x28,
				     0x28, 0x28, 0x14);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x7e);
	nt37706_write_seq(&dsi_ctx, 0xd2, 0x1a, 0x1a, 0x1a,
				     0x1a, 0x1a, 0x10);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x84);
	nt37706_write_seq(&dsi_ctx, 0xd2, 0x1a, 0x1a, 0x1a,
				     0x1a, 0x1a, 0x10);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x8a);
	nt37706_write_seq(&dsi_ctx, 0xd2, 0x1a, 0x1a, 0x1a,
				     0x1a, 0x1a, 0x10);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x90);
	nt37706_write_seq(&dsi_ctx, 0xd2, 0x1a, 0x1a, 0x1a,
				     0x1a, 0x1a, 0x08);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x96);
	nt37706_write_seq(&dsi_ctx, 0xd2, 0x14, 0x14, 0x14,
				     0x14, 0x14, 0x10);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0x9c);
	nt37706_write_seq(&dsi_ctx, 0xd2, 0x10, 0x10, 0x10,
				     0x10, 0x10, 0x08);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0xa2);
	nt37706_write_seq(&dsi_ctx, 0xd2, 0x0d, 0x0d, 0x0d,
				     0x0d, 0x0d, 0x08);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0xa8);
	nt37706_write_seq(&dsi_ctx, 0xd2, 0x0d, 0x0d, 0x0d,
				     0x0d, 0x0d, 0x08);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0xae);
	nt37706_write_seq(&dsi_ctx, 0xd2, 0x0b, 0x0b, 0x0b,
				     0x0b, 0x0b, 0x08);
	nt37706_switch_page(&dsi_ctx, 0x00);
	nt37706_write_seq(&dsi_ctx, 0xe6, 0x80);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0xea);
	nt37706_write_seq(&dsi_ctx, 0xe8, 0x10, 0x10, 0x20,
				     0x00, 0x00, 0x00);
	nt37706_write_seq(&dsi_ctx, 0xe6, 0x81);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0xea);
	nt37706_write_seq(&dsi_ctx, 0xe8, 0x10, 0x10, 0x20,
				     0x00, 0x00, 0x00);
	nt37706_write_seq(&dsi_ctx, 0xe6, 0x82);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0xea);
	nt37706_write_seq(&dsi_ctx, 0xe8, 0x10, 0x10, 0x20,
				     0x00, 0x00, 0x00);
	nt37706_write_seq(&dsi_ctx, 0xe6, 0x83);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0xea);
	nt37706_write_seq(&dsi_ctx, 0xe8, 0x10, 0x10, 0x20,
				     0x00, 0x00, 0x00);
	nt37706_write_seq(&dsi_ctx, 0xe6, 0x84);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0xea);
	nt37706_write_seq(&dsi_ctx, 0xe8, 0x10, 0x10, 0x20,
				     0x00, 0x00, 0x00);
	nt37706_write_seq(&dsi_ctx, 0xe6, 0x85);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0xea);
	nt37706_write_seq(&dsi_ctx, 0xe8, 0x10, 0x10, 0x20,
				     0x00, 0x00, 0x00);
	nt37706_write_seq(&dsi_ctx, 0xe6, 0x86);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0xea);
	nt37706_write_seq(&dsi_ctx, 0xe8, 0x10, 0x10, 0x20,
				     0x00, 0x00, 0x00);
	nt37706_write_seq(&dsi_ctx, 0xe6, 0x87);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0xea);
	nt37706_write_seq(&dsi_ctx, 0xe8, 0x10, 0x10, 0x20,
				     0x00, 0x00, 0x00);
	nt37706_write_seq(&dsi_ctx, 0xe6, 0x88);
	nt37706_write_seq(&dsi_ctx, 0x6f, 0xea);
	nt37706_write_seq(&dsi_ctx, 0xe8, 0x10, 0x10, 0x20,
				     0x00, 0x00, 0x00);
	nt37706_write_seq(&dsi_ctx, 0xe6, 0x00);

	mipi_dsi_msleep(&dsi_ctx, 28);

	/*
	 * Match downstream dsi_display_enable(): the panel's DCS_CMD_SET_ON
	 * sequence runs first, then the DSC PPS is sent, and only after that
	 * does the display enable the video engine.  Sending PPS before the
	 * sleep-out/display-on sequence can be dropped by the DDIC.
	 */
	if (!dsi_ctx.accum_err) {
		drm_dsc_pps_payload_pack(&pps, &ctx->dsc);
		mipi_dsi_picture_parameter_set_multi(&dsi_ctx, &pps);
	}

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	return dsi_ctx.accum_err;
}

static int nt37706_off(struct nt37706_panel *ctx)
{
	struct mipi_dsi_device *dsi = ctx->dsi;
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = dsi };

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	if (ctx->n16_pa) {
		mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
		mipi_dsi_msleep(&dsi_ctx, 21);
		mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);
	} else {
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x28, 0x00);
		mipi_dsi_msleep(&dsi_ctx, 20);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x10, 0x00);
	}
	mipi_dsi_msleep(&dsi_ctx, 120);

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	return dsi_ctx.accum_err;
}

static int nt37706_power_on(struct nt37706_panel *ctx)
{
	int i, ret;

	if (!ctx->n16_pa)
		return regulator_bulk_enable(ARRAY_SIZE(ctx->supplies), ctx->supplies);

	/* PA requires sequential VDDIO, VCI and VDDD ramp delays. */
	for (i = 0; i < ARRAY_SIZE(ctx->supplies); i++) {
		ret = regulator_enable(ctx->supplies[i].consumer);
		if (ret) {
			while (i--)
				regulator_disable(ctx->supplies[i].consumer);
			return ret;
		}
		if (i < 2)
			usleep_range(1000, 2000);
	}
	msleep(20);
	return 0;
}

static void nt37706_power_off(struct nt37706_panel *ctx)
{
	if (!ctx->n16_pa) {
		regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
		return;
	}

	usleep_range(2000, 3000);
	regulator_disable(ctx->supplies[2].consumer);
	usleep_range(1000, 2000);
	regulator_disable(ctx->supplies[1].consumer);
	usleep_range(1000, 2000);
	regulator_disable(ctx->supplies[0].consumer);
}

static int nt37706_prepare(struct drm_panel *panel)
{
	struct nt37706_panel *ctx = to_nt37706_panel(panel);
	bool reuse = n16_pa_boot_state_ok(ctx);
	int ret;

	ret = nt37706_power_on(ctx);
	if (ret)
		return ret;

	if (reuse) {
		ctx->boot_gamma = n16_pa_gamma(ctx);
		ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
		dev_info(&ctx->dsi->dev, "pa_reuse_boot: deferring DCS until video\n");
		goto on;
	}

	if (!ctx->n16_pa)
		usleep_range(10000, 11000);

	nt37706_reset(ctx);

	ret = nt37706_on(ctx);
	if (ret < 0) {
		dev_err(&ctx->dsi->dev, "Failed to initialize panel: %d\n", ret);
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		nt37706_power_off(ctx);
		return ret;
	}

on:
	ctx->prepared = true;

	dev_info(&ctx->dsi->dev,
		 "panel on: %dx%d, DSC %dx%d, %d slices, %d bpc, %d bpp\n",
		 ctx->dsc.pic_width, ctx->dsc.pic_height,
		 ctx->dsc.slice_width, ctx->dsc.slice_height,
		 ctx->dsc.slice_count, ctx->dsc.bits_per_component,
		 ctx->dsc.bits_per_pixel >> 4);

	return 0;
}

static int nt37706_unprepare(struct drm_panel *panel)
{
	struct nt37706_panel *ctx = to_nt37706_panel(panel);
	int ret;

	ctx->prepared = false;
	ctx->boot_gamma = 0;

	ret = nt37706_off(ctx);
	if (ret < 0)
		dev_err(&ctx->dsi->dev, "Failed to power off panel: %d\n", ret);

	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	nt37706_power_off(ctx);

	return 0;
}

static const struct drm_display_mode nt37706_mode = {
	.clock = (1220 + 42 + 20 + 80) * (2712 + 45 + 2 + 9) * 120 / 1000,
	.hdisplay = 1220,
	.hsync_start = 1220 + 42,
	.hsync_end = 1220 + 42 + 20,
	.htotal = 1220 + 42 + 20 + 80,
	.vdisplay = 2712,
	.vsync_start = 2712 + 45,
	.vsync_end = 2712 + 45 + 2,
	.vtotal = 2712 + 45 + 2 + 9,
	.width_mm = 70,
	.height_mm = 154,
	.type = DRM_MODE_TYPE_DRIVER,
};

static const struct drm_display_mode n16_pa_mode = {
	.clock = 1370 * 5504 * 60 / 1000,
	.hdisplay = 1220,
	.hsync_start = 1220 + 118,
	.hsync_end = 1220 + 118 + 16,
	.htotal = 1370,
	.vdisplay = 2712,
	.vsync_start = 2712 + 2776,
	.vsync_end = 2712 + 2776 + 4,
	.vtotal = 5504,
	.width_mm = 70,
	.height_mm = 154,
	.type = DRM_MODE_TYPE_DRIVER,
};

static int nt37706_get_modes(struct drm_panel *panel,
			     struct drm_connector *connector)
{
	static const unsigned int rates[] = { 90, 120 };
	struct nt37706_panel *ctx = to_nt37706_panel(panel);
	struct drm_display_mode *mode;
	int count;

	if (!ctx->n16_pa)
		return drm_connector_helper_get_modes_fixed(connector, &nt37706_mode);

	ctx->connector = connector;
	count = drm_connector_helper_get_modes_fixed(connector, &n16_pa_mode);
	if (!count)
		return 0;

	/* Fixed link clock; vary only VFP, keeping VSA/VBP at 4/12. */
	for (unsigned int i = 0; i < ARRAY_SIZE(rates); i++) {
		mode = drm_mode_duplicate(connector->dev, &n16_pa_mode);
		if (!mode)
			break;

		mode->vtotal = DIV_ROUND_CLOSEST(n16_pa_mode.vtotal * 60, rates[i]);
		mode->vsync_end = mode->vtotal - 12;
		mode->vsync_start = mode->vsync_end - 4;
		drm_mode_set_name(mode);
		drm_mode_probed_add(connector, mode);
		count++;
	}

	return count;
}

static int nt37706_enable(struct drm_panel *panel)
{
	struct nt37706_panel *ctx = to_nt37706_panel(panel);
	ssize_t ret;

	/*
	 * drm_panel_enable() turns the backlight on right after this hook.
	 * The vendor DT has qcom,bl-update-flag = "delay_until_first_frame":
	 * let a few video frames go out before the first brightness write.
	 */
	msleep(50);

	/* Only a non-default first modeset skips the matching cold init.
	 * Reuse leaves LPM cleared for the vendor HS gamma short write.
	 */
	if (ctx->boot_gamma) {
		ret = mipi_dsi_dcs_write(ctx->dsi, 0x6c, &ctx->boot_gamma, 1);
		if (ret < 0)
			return ret;
		ctx->boot_gamma = 0;
	}

	return 0;
}

static const struct drm_panel_funcs nt37706_panel_funcs = {
	.prepare = nt37706_prepare,
	.enable = nt37706_enable,
	.unprepare = nt37706_unprepare,
	.get_modes = nt37706_get_modes,
};

/* Vendor dfps: VFP-only switch plus the HS gamma write, sent before flush. */
static int n16_pa_seamless_mode_set(struct drm_panel *panel,
				    const struct drm_display_mode *mode)
{
	struct nt37706_panel *ctx = to_nt37706_panel(panel);
	u8 gamma = n16_pa_mode_gamma(mode);
	ssize_t ret;

	ret = mipi_dsi_dcs_write(ctx->dsi, 0x6c, &gamma, 1);

	return ret < 0 ? ret : 0;
}

static const struct drm_panel_funcs n16_pa_panel_funcs = {
	.prepare = nt37706_prepare,
	.enable = nt37706_enable,
	.unprepare = nt37706_unprepare,
	.get_modes = nt37706_get_modes,
	.seamless_mode_set = n16_pa_seamless_mode_set,
};

static int nt37706_bl_update_status(struct backlight_device *bl)
{
	struct nt37706_panel *ctx = bl_get_data(bl);
	struct mipi_dsi_device *dsi = ctx->dsi;
	unsigned int brightness = backlight_get_brightness(bl);
	unsigned long old_flags = dsi->mode_flags;
	int ret;

	/*
	 * The backlight core calls us at registration time, before the panel
	 * is powered and before the DSI host is up. Any DSI write then just
	 * burns a 200 ms DMA timeout (the 0x51 timeout seen after a failed
	 * init). The brightness is applied by drm_panel_enable() ->
	 * backlight_enable() once the panel has been prepared.
	 */
	if (!ctx->prepared)
		return 0;

	/*
	 * Not inverted: the vendor HBM commands are 51 07 ff (normal max) and
	 * 51 0f ff (HBM), i.e. a bigger DBV is brighter. The vendor
	 * "bl-inverted-dbv" flag only swaps the two bytes for the vendor DCS
	 * helper (which sends LSB first), yielding the same MSB-first wire
	 * bytes as the *_large() helper below.
	 * Sent in LP mode: an HS write right as the video stream starts leaves
	 * DSI data lane 0 in a permanent PHY error state (dsi_err_worker
	 * status=4 flood, DPU vblank timeouts, black panel).
	 */
	dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	ret = mipi_dsi_dcs_set_display_brightness_large(dsi, brightness);
	if (ctx->n16_pa && !ret && brightness) {
		n16_pa_read_status(dsi, "after brightness");
		if (pa_reuse_boot && !ctx->id_read)
			ctx->id_read = n16_pa_read_id(ctx->dsi);
	}
	dsi->mode_flags = old_flags;

	return ret;
}

static const struct backlight_ops nt37706_bl_ops = {
	.update_status = nt37706_bl_update_status,
};

static struct backlight_device *nt37706_create_backlight(struct nt37706_panel *ctx)
{
	struct device *dev = &ctx->dsi->dev;
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.brightness = 307,
		.max_brightness = 4095,
	};

	return devm_backlight_device_register(dev, dev_name(dev), dev, ctx,
					      &nt37706_bl_ops, &props);
}

static int nt37706_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct nt37706_panel *ctx;
	int ret;

	bool n16_pa = of_device_is_compatible(dev->of_node, "xiaomi,garnet-n16-pa");

	ctx = devm_drm_panel_alloc(dev, struct nt37706_panel, panel,
				   n16_pa ? &n16_pa_panel_funcs : &nt37706_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	memcpy(ctx->supplies, nt37706_supplies, sizeof(nt37706_supplies));
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(nt37706_supplies),
				      ctx->supplies);
	if (ret)
		return ret;

	/*
	 * The reset GPIO is active-low. Request it deasserted (physical high)
	 * so the bootloader's framebuffer and panel state stay alive until
	 * prepare(), and the pre-reset DCS readback is meaningful.
	 */
	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "Failed to get reset GPIO\n");

	ctx->n16_pa = n16_pa;
	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	dsi->lanes = 4;
	dsi->format = ctx->n16_pa ? MIPI_DSI_FMT_RGB888 : MIPI_DSI_FMT_RGB101010;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_LPM |
			  MIPI_DSI_MODE_DSC_ALL_SLICES_IN_PKT;
	dsi->mode_flags |= ctx->n16_pa ? MIPI_DSI_CLOCK_NON_CONTINUOUS :
					MIPI_DSI_MODE_VIDEO_BURST;

	/* This panel only supports DSC; unconditionally enable it. */
	ctx->dsc.dsc_version_major = 1;
	ctx->dsc.dsc_version_minor = 2;
	ctx->dsc.slice_height = 12;
	ctx->dsc.slice_width = 610;
	ctx->dsc.slice_count = 2;
	ctx->dsc.bits_per_component = 10;
	ctx->dsc.bits_per_pixel = 8 << 4;
	ctx->dsc.block_pred_enable = true;
	dsi->dsc = &ctx->dsc;

	ctx->panel.prepare_prev_first = true;
	ctx->panel.backlight = nt37706_create_backlight(ctx);
	if (IS_ERR(ctx->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "Failed to create backlight\n");

	drm_panel_add(&ctx->panel);

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		drm_panel_remove(&ctx->panel);
		return ret;
	}

	return 0;
}

static void nt37706_remove(struct mipi_dsi_device *dsi)
{
	struct nt37706_panel *ctx = mipi_dsi_get_drvdata(dsi);
	int ret;

	ret = mipi_dsi_detach(dsi);
	if (ret < 0)
		dev_err(&dsi->dev, "Failed to detach from DSI host: %d\n", ret);

	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id nt37706_of_match[] = {
	{ .compatible = "xiaomi,garnet-n16-pa" },
	{ .compatible = "novatek,nt37706" },
	{ }
};
MODULE_DEVICE_TABLE(of, nt37706_of_match);

static struct mipi_dsi_driver nt37706_driver = {
	.probe = nt37706_probe,
	.remove = nt37706_remove,
	.driver = {
		.name = "panel-novatek-nt37706",
		.of_match_table = nt37706_of_match,
	},
};
module_mipi_dsi_driver(nt37706_driver);

MODULE_AUTHOR("ximi <ximiyadka124@proton.me>");
MODULE_DESCRIPTION("Novatek NT37706 AMOLED DSI panel");
MODULE_LICENSE("GPL");
