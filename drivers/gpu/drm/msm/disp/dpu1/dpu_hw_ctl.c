// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2015-2018, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022-2024 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/delay.h>
#include <linux/module.h>
#include <linux/sprintf.h>

#include <drm/drm_managed.h>

#include "dpu_hwio.h"
#include "dpu_hw_ctl.h"
#include "dpu_kms.h"
#include "dpu_trace.h"

#define   CTL_LAYER(lm)                 \
	(((lm) == LM_5) ? (0x024) : (((lm) - LM_0) * 0x004))
#define   CTL_LAYER_EXT(lm)             \
	(0x40 + (((lm) - LM_0) * 0x004))
#define   CTL_LAYER_EXT2(lm)             \
	(0x70 + (((lm) - LM_0) * 0x004))
#define   CTL_LAYER_EXT3(lm)             \
	(0xA0 + (((lm) - LM_0) * 0x004))
#define CTL_LAYER_EXT4(lm)             \
	(0xB8 + (((lm) - LM_0) * 0x004))
#define   CTL_TOP                       0x014
#define   CTL_FLUSH                     0x018
#define   CTL_START                     0x01C
#define   CTL_PREPARE                   0x0d0
#define   CTL_SW_RESET                  0x030
#define   CTL_SW_RESET_OVERRIDE         0x060
#define   CTL_STATUS                    0x064
#define   CTL_LAYER_EXTN_OFFSET         0x40
#define   CTL_MERGE_3D_ACTIVE           0x0E4
#define   CTL_DSC_ACTIVE                0x0E8
#define   CTL_WB_ACTIVE                 0x0EC
#define   CTL_CWB_ACTIVE                0x0F0
#define   CTL_INTF_ACTIVE               0x0F4
#define   CTL_CDM_ACTIVE                0x0F8
#define   CTL_FETCH_PIPE_ACTIVE         0x0FC
#define   CTL_MERGE_3D_FLUSH            0x100
#define   CTL_DSC_FLUSH                0x104
#define   CTL_WB_FLUSH                  0x108
#define   CTL_CWB_FLUSH                 0x10C
#define   CTL_INTF_FLUSH                0x110
#define   CTL_CDM_FLUSH                0x114
#define   CTL_PERIPH_FLUSH              0x128
#define   CTL_PIPE_ACTIVE               0x12c
#define   CTL_LAYER_ACTIVE              0x130
#define   CTL_INTF_MASTER               0x134
#define   CTL_DSPP_n_FLUSH(n)           ((0x13C) + ((n) * 4))

#define CTL_MIXER_BORDER_OUT            BIT(24)
#define CTL_FLUSH_MASK_CTL              BIT(17)

#define DPU_REG_RESET_TIMEOUT_US        2000
#define DPU_REG_WAIT_RESET_TIMEOUT_US   100000
#define  MERGE_3D_IDX   23
#define  DSC_IDX        22
#define CDM_IDX         26
#define  PERIPH_IDX     30
#define  INTF_IDX       31
#define WB_IDX          16
#define CWB_IDX         28
#define  DSPP_IDX       29  /* From DPU hw rev 7.x.x */
#define CTL_INVALID_BIT                 0xffff
#define CTL_DEFAULT_GROUP_ID		0xf

/*
 * GARNET debug knob (kernel command line, e.g. dpu.dsc_no_active=1):
 * do not advertise the DSC blocks in CTL_DSC_ACTIVE on the enable path.
 * Downstream only programs that bitmap from the DCE update path.
 */
static bool dpu_dsc_no_active;
module_param_named(dsc_no_active, dpu_dsc_no_active, bool, 0644);
MODULE_PARM_DESC(dsc_no_active, "Do not set CTL_DSC_ACTIVE from intf_cfg_v1");

static const u32 fetch_tbl[SSPP_MAX] = {CTL_INVALID_BIT, 16, 17, 18, 19,
	CTL_INVALID_BIT, CTL_INVALID_BIT, CTL_INVALID_BIT, CTL_INVALID_BIT, 0,
	1, 2, 3, 4, 5};

static const u32 lm_tbl[LM_MAX] = {CTL_INVALID_BIT, 0, 1, 2, 3, 4, 5, 6, 7};

static int _mixer_stages(const struct dpu_lm_cfg *mixer, int count,
		enum dpu_lm lm)
{
	int i;
	int stages = -EINVAL;

	for (i = 0; i < count; i++) {
		if (lm == mixer[i].id) {
			stages = mixer[i].sblk->maxblendstages;
			break;
		}
	}

	return stages;
}

static inline u32 dpu_hw_ctl_get_flush_register(struct dpu_hw_ctl *ctx)
{
	struct dpu_hw_blk_reg_map *c = &ctx->hw;

	return DPU_REG_READ(c, CTL_FLUSH);
}

static void dpu_hw_ctl_dbg_dump(struct dpu_hw_ctl *ctx, const char *tag);
static void dpu_hw_ctl_dbg_probe_flush(struct dpu_hw_ctl *ctx);
static void dpu_hw_ctl_dbg_drain(struct dpu_hw_ctl *ctx);
static void dpu_hw_ctl_hard_reset(struct dpu_hw_ctl *ctx, bool reset);

/*
 * GARNET debug knob (kernel command line, dpu.flush_drain=0 to disable):
 * after the ctl flush write, sample CTL_FLUSH and CTL_SW_RESET for the first
 * two flushes.  This is the only way to tell the two remaining stories apart:
 *  - the flush bits stay set and the sw reset goes pending  => a block in the
 *    flush set never acknowledges, and its name is the bit that is left,
 *  - the flush bits drain to 0 and the sw reset still goes pending => the
 *    reset comes from somewhere else than an undrained flush.
 */
static bool dpu_flush_drain = true;
module_param_named(flush_drain, dpu_flush_drain, bool, 0644);
MODULE_PARM_DESC(flush_drain, "Trace ctl flush drain on the first flushes (default: on)");

/*
 * EXPERIMENT (dpu.flush_probe=1): the probe replays flushes and pokes
 * CTL_SW_RESET_OVERRIDE from the first real commit, so it is off by default.
 * Note that whenever the "real-sequence" control does not reproduce the stuck
 * reset (all "swreset now=0 late=0"), the per-bit "X is the trigger" lines
 * are meaningless: nothing reproduced the reset in the first place.
 */
static bool dpu_flush_probe;
module_param_named(flush_probe, dpu_flush_probe, bool, 0644);
MODULE_PARM_DESC(flush_probe, "Run the ctl flush/trigger probe on first flush (default: off)");

static void dpu_hw_ctl_dbg_note(struct dpu_hw_ctl *ctx, const char *what)
{
	if (ctx->dbg_count >= 32)
		return;

	ctx->dbg_count++;
	pr_err("GARNET-DBG ctl%d: %s swreset=%x override=%x fetch=%08x start=%x flush=%08x\n",
	       ctx->idx, what,
	       DPU_REG_READ(&ctx->hw, CTL_SW_RESET),
	       DPU_REG_READ(&ctx->hw, CTL_SW_RESET_OVERRIDE),
	       DPU_REG_READ(&ctx->hw, CTL_FETCH_PIPE_ACTIVE),
	       DPU_REG_READ(&ctx->hw, CTL_START),
	       DPU_REG_READ(&ctx->hw, CTL_FLUSH));
	/*
	 * diag: only for CTL_0 (sits at MDP+0x15000), only when DMA0 is
	 * actually in the fetch set (so its clock is on) and only for the
	 * flush notes -- never at init probes of the other CTLs, where the
	 * computed base is wrong and the reads can hit holes (bus error).
	 */
	if (ctx->idx == CTL_0 && !strncmp(what, "flush-", 6) &&
	    (DPU_REG_READ(&ctx->hw, CTL_FETCH_PIPE_ACTIVE) & BIT(0))) {
		void __iomem *mdp = ctx->hw.blk_addr - 0x15000;

		pr_err("GARNET-DBG ctl%d: %s dma0 size=%08x addr=%08x stride=%08x fmt=%08x clk2ac=%08x\n",
		       ctx->idx, what,
		       readl_relaxed(mdp + 0x24000), readl_relaxed(mdp + 0x24014),
		       readl_relaxed(mdp + 0x24024), readl_relaxed(mdp + 0x24030),
		       readl_relaxed(mdp + 0x2ac));
	}
}

static inline void dpu_hw_ctl_trigger_start(struct dpu_hw_ctl *ctx)
{
	trace_dpu_hw_ctl_trigger_start(ctx->pending_flush_mask,
				       dpu_hw_ctl_get_flush_register(ctx));
	dpu_hw_ctl_dbg_note(ctx, "start-pre");
	DPU_REG_WRITE(&ctx->hw, CTL_START, 0x1);
	dpu_hw_ctl_dbg_note(ctx, "start-post");
}

static inline bool dpu_hw_ctl_is_started(struct dpu_hw_ctl *ctx)
{
	return !!(DPU_REG_READ(&ctx->hw, CTL_START) & BIT(0));
}

static inline void dpu_hw_ctl_trigger_pending(struct dpu_hw_ctl *ctx)
{
	trace_dpu_hw_ctl_trigger_prepare(ctx->pending_flush_mask,
					 dpu_hw_ctl_get_flush_register(ctx));
	DPU_REG_WRITE(&ctx->hw, CTL_PREPARE, 0x1);
}

static inline void dpu_hw_ctl_clear_pending_flush(struct dpu_hw_ctl *ctx)
{
	trace_dpu_hw_ctl_clear_pending_flush(ctx->pending_flush_mask,
				     dpu_hw_ctl_get_flush_register(ctx));
	ctx->pending_flush_mask = 0x0;
	ctx->pending_intf_flush_mask = 0;
	ctx->pending_wb_flush_mask = 0;
	ctx->pending_cwb_flush_mask = 0;
	ctx->pending_periph_flush_mask = 0;
	ctx->pending_merge_3d_flush_mask = 0;
	ctx->pending_dsc_flush_mask = 0;
	ctx->pending_cdm_flush_mask = 0;

	memset(ctx->pending_dspp_flush_mask, 0,
		sizeof(ctx->pending_dspp_flush_mask));
}

static inline void dpu_hw_ctl_update_pending_flush(struct dpu_hw_ctl *ctx,
		u32 flushbits)
{
	trace_dpu_hw_ctl_update_pending_flush(flushbits,
					      ctx->pending_flush_mask);
	ctx->pending_flush_mask |= flushbits;
}

static u32 dpu_hw_ctl_get_pending_flush(struct dpu_hw_ctl *ctx)
{
	return ctx->pending_flush_mask;
}

static inline void dpu_hw_ctl_trigger_flush_v1(struct dpu_hw_ctl *ctx)
{
	int dspp;

	if (dpu_flush_probe && !ctx->dbg_probe_done)
		dpu_hw_ctl_dbg_probe_flush(ctx);

	if (ctx->pending_flush_mask & BIT(MERGE_3D_IDX))
		DPU_REG_WRITE(&ctx->hw, CTL_MERGE_3D_FLUSH,
				ctx->pending_merge_3d_flush_mask);
	if (ctx->pending_flush_mask & BIT(INTF_IDX))
		DPU_REG_WRITE(&ctx->hw, CTL_INTF_FLUSH,
				ctx->pending_intf_flush_mask);
	if (ctx->pending_flush_mask & BIT(WB_IDX))
		DPU_REG_WRITE(&ctx->hw, CTL_WB_FLUSH,
				ctx->pending_wb_flush_mask);
	if (ctx->pending_flush_mask & BIT(CWB_IDX))
		DPU_REG_WRITE(&ctx->hw, CTL_CWB_FLUSH,
				ctx->pending_cwb_flush_mask);

	if (ctx->pending_flush_mask & BIT(DSPP_IDX))
		for (dspp = DSPP_0; dspp < DSPP_MAX; dspp++) {
			if (ctx->pending_dspp_flush_mask[dspp - DSPP_0])
				DPU_REG_WRITE(&ctx->hw,
				CTL_DSPP_n_FLUSH(dspp - DSPP_0),
				ctx->pending_dspp_flush_mask[dspp - DSPP_0]);
		}

	if (ctx->pending_flush_mask & BIT(PERIPH_IDX))
		DPU_REG_WRITE(&ctx->hw, CTL_PERIPH_FLUSH,
			      ctx->pending_periph_flush_mask);

	if (ctx->pending_flush_mask & BIT(DSC_IDX))
		DPU_REG_WRITE(&ctx->hw, CTL_DSC_FLUSH,
			      ctx->pending_dsc_flush_mask);

	if (ctx->pending_flush_mask & BIT(CDM_IDX))
		DPU_REG_WRITE(&ctx->hw, CTL_CDM_FLUSH,
			      ctx->pending_cdm_flush_mask);

	dpu_hw_ctl_dbg_note(ctx, "flush-pre");
	DPU_REG_WRITE(&ctx->hw, CTL_FLUSH, ctx->pending_flush_mask);
	dpu_hw_ctl_dbg_note(ctx, "flush-post");

	if (dpu_flush_drain && ctx->dbg_drain_count < 2) {
		ctx->dbg_drain_count++;
		dpu_hw_ctl_dbg_drain(ctx);
	}
}

static inline void dpu_hw_ctl_trigger_flush(struct dpu_hw_ctl *ctx)
{
	trace_dpu_hw_ctl_trigger_pending_flush(ctx->pending_flush_mask,
				     dpu_hw_ctl_get_flush_register(ctx));
	DPU_REG_WRITE(&ctx->hw, CTL_FLUSH, ctx->pending_flush_mask);
}

static void dpu_hw_ctl_update_pending_flush_sspp(struct dpu_hw_ctl *ctx,
	enum dpu_sspp sspp)
{
	switch (sspp) {
	case SSPP_VIG0:
		ctx->pending_flush_mask |=  BIT(0);
		break;
	case SSPP_VIG1:
		ctx->pending_flush_mask |= BIT(1);
		break;
	case SSPP_VIG2:
		ctx->pending_flush_mask |= BIT(2);
		break;
	case SSPP_VIG3:
		ctx->pending_flush_mask |= BIT(18);
		break;
	case SSPP_RGB0:
		ctx->pending_flush_mask |= BIT(3);
		break;
	case SSPP_RGB1:
		ctx->pending_flush_mask |= BIT(4);
		break;
	case SSPP_RGB2:
		ctx->pending_flush_mask |= BIT(5);
		break;
	case SSPP_RGB3:
		ctx->pending_flush_mask |= BIT(19);
		break;
	case SSPP_DMA0:
		ctx->pending_flush_mask |= BIT(11);
		break;
	case SSPP_DMA1:
		ctx->pending_flush_mask |= BIT(12);
		break;
	case SSPP_DMA2:
		ctx->pending_flush_mask |= BIT(24);
		break;
	case SSPP_DMA3:
		ctx->pending_flush_mask |= BIT(25);
		break;
	case SSPP_DMA4:
		ctx->pending_flush_mask |= BIT(13);
		break;
	case SSPP_DMA5:
		ctx->pending_flush_mask |= BIT(14);
		break;
	case SSPP_CURSOR0:
		ctx->pending_flush_mask |= BIT(22);
		break;
	case SSPP_CURSOR1:
		ctx->pending_flush_mask |= BIT(23);
		break;
	default:
		break;
	}
}

static void dpu_hw_ctl_update_pending_flush_mixer(struct dpu_hw_ctl *ctx,
	enum dpu_lm lm)
{
	switch (lm) {
	case LM_0:
		ctx->pending_flush_mask |= BIT(6);
		break;
	case LM_1:
		ctx->pending_flush_mask |= BIT(7);
		break;
	case LM_2:
		ctx->pending_flush_mask |= BIT(8);
		break;
	case LM_3:
		ctx->pending_flush_mask |= BIT(9);
		break;
	case LM_4:
		ctx->pending_flush_mask |= BIT(10);
		break;
	case LM_5:
		ctx->pending_flush_mask |= BIT(20);
		break;
	case LM_6:
		ctx->pending_flush_mask |= BIT(21);
		break;
	case LM_7:
		ctx->pending_flush_mask |= BIT(27);
		break;
	default:
		break;
	}

	ctx->pending_flush_mask |= CTL_FLUSH_MASK_CTL;
}

static void dpu_hw_ctl_update_pending_flush_intf(struct dpu_hw_ctl *ctx,
		enum dpu_intf intf)
{
	switch (intf) {
	case INTF_0:
		ctx->pending_flush_mask |= BIT(31);
		break;
	case INTF_1:
		ctx->pending_flush_mask |= BIT(30);
		break;
	case INTF_2:
		ctx->pending_flush_mask |= BIT(29);
		break;
	case INTF_3:
		ctx->pending_flush_mask |= BIT(28);
		break;
	default:
		break;
	}
}

static void dpu_hw_ctl_update_pending_flush_wb(struct dpu_hw_ctl *ctx,
		enum dpu_wb wb)
{
	switch (wb) {
	case WB_0:
	case WB_1:
	case WB_2:
		ctx->pending_flush_mask |= BIT(WB_IDX);
		break;
	default:
		break;
	}
}

static void dpu_hw_ctl_update_pending_flush_cdm(struct dpu_hw_ctl *ctx, enum dpu_cdm cdm_num)
{
	/* update pending flush only if CDM_0 is flushed */
	if (cdm_num == CDM_0)
		ctx->pending_flush_mask |= BIT(CDM_IDX);
}

static void dpu_hw_ctl_update_pending_flush_wb_v1(struct dpu_hw_ctl *ctx,
		enum dpu_wb wb)
{
	ctx->pending_wb_flush_mask |= BIT(wb - WB_0);
	ctx->pending_flush_mask |= BIT(WB_IDX);
}

static void dpu_hw_ctl_update_pending_flush_cwb_v1(struct dpu_hw_ctl *ctx,
		enum dpu_cwb cwb)
{
	ctx->pending_cwb_flush_mask |= BIT(cwb - CWB_0);
	ctx->pending_flush_mask |= BIT(CWB_IDX);
}

static void dpu_hw_ctl_update_pending_flush_intf_v1(struct dpu_hw_ctl *ctx,
		enum dpu_intf intf)
{
	ctx->pending_intf_flush_mask |= BIT(intf - INTF_0);
	ctx->pending_flush_mask |= BIT(INTF_IDX);
}

static void dpu_hw_ctl_update_pending_flush_periph_v1(struct dpu_hw_ctl *ctx,
						      enum dpu_intf intf)
{
	ctx->pending_periph_flush_mask |= BIT(intf - INTF_0);
	ctx->pending_flush_mask |= BIT(PERIPH_IDX);
}

static void dpu_hw_ctl_update_pending_flush_merge_3d_v1(struct dpu_hw_ctl *ctx,
		enum dpu_merge_3d merge_3d)
{
	ctx->pending_merge_3d_flush_mask |= BIT(merge_3d - MERGE_3D_0);
	ctx->pending_flush_mask |= BIT(MERGE_3D_IDX);
}

static void dpu_hw_ctl_update_pending_flush_dsc_v1(struct dpu_hw_ctl *ctx,
						   enum dpu_dsc dsc_num)
{
	/* dpu.dsc_no_active=1 keeps the DSC out of the flush set as well */
	if (dpu_dsc_no_active)
		return;

	ctx->pending_dsc_flush_mask |= BIT(dsc_num - DSC_0);
	ctx->pending_flush_mask |= BIT(DSC_IDX);
}

static void dpu_hw_ctl_update_pending_flush_cdm_v1(struct dpu_hw_ctl *ctx, enum dpu_cdm cdm_num)
{
	ctx->pending_cdm_flush_mask |= BIT(cdm_num - CDM_0);
	ctx->pending_flush_mask |= BIT(CDM_IDX);
}

static void dpu_hw_ctl_update_pending_flush_dspp(struct dpu_hw_ctl *ctx,
	enum dpu_dspp dspp, u32 dspp_sub_blk)
{
	switch (dspp) {
	case DSPP_0:
		ctx->pending_flush_mask |= BIT(13);
		break;
	case DSPP_1:
		ctx->pending_flush_mask |= BIT(14);
		break;
	case DSPP_2:
		ctx->pending_flush_mask |= BIT(15);
		break;
	case DSPP_3:
		ctx->pending_flush_mask |= BIT(21);
		break;
	default:
		break;
	}
}

static void dpu_hw_ctl_update_pending_flush_dspp_sub_blocks(
	struct dpu_hw_ctl *ctx,	enum dpu_dspp dspp, u32 dspp_sub_blk)
{
	if (dspp >= DSPP_MAX)
		return;

	switch (dspp_sub_blk) {
	case DPU_DSPP_PCC:
		ctx->pending_dspp_flush_mask[dspp - DSPP_0] |= BIT(4);
		break;
	case DPU_DSPP_GC:
		ctx->pending_dspp_flush_mask[dspp - DSPP_0] |= BIT(5);
		break;
	default:
		return;
	}

	ctx->pending_flush_mask |= BIT(DSPP_IDX);
}

static void dpu_hw_ctl_dbg_dump(struct dpu_hw_ctl *ctx, const char *tag)
{
	struct dpu_hw_blk_reg_map *c = &ctx->hw;
	enum dpu_lm lm = ctx->mixer_count ? ctx->mixer_hw_caps[0].id : LM_0;

	if (ctx->dbg_dump_count >= 12)
		return;
	ctx->dbg_dump_count++;

	pr_err("GARNET-DBG ctl%d %s: swreset=%08x override=%08x status=%08x top=%08x flush=%08x active[intf=%08x master=%08x dsc=%08x merge3d=%08x wb=%08x cwb=%08x cdm=%08x] fetch=%08x pipe=%08x\n",
	       ctx->idx, tag,
	       DPU_REG_READ(c, CTL_SW_RESET),
	       DPU_REG_READ(c, CTL_SW_RESET_OVERRIDE),
	       DPU_REG_READ(c, CTL_STATUS),
	       DPU_REG_READ(c, CTL_TOP),
	       DPU_REG_READ(c, CTL_FLUSH),
	       DPU_REG_READ(c, CTL_INTF_ACTIVE),
	       DPU_REG_READ(c, CTL_INTF_MASTER),
	       DPU_REG_READ(c, CTL_DSC_ACTIVE),
	       DPU_REG_READ(c, CTL_MERGE_3D_ACTIVE),
	       DPU_REG_READ(c, CTL_WB_ACTIVE),
	       DPU_REG_READ(c, CTL_CWB_ACTIVE),
	       DPU_REG_READ(c, CTL_CDM_ACTIVE),
	       DPU_REG_READ(c, CTL_FETCH_PIPE_ACTIVE),
	       DPU_REG_READ(c, CTL_PIPE_ACTIVE));
	pr_err("GARNET-DBG ctl%d %s: layer=%08x ext=%08x lactive=%08x flushsub[intf=%08x dsc=%08x merge3d=%08x cdm=%08x periph=%08x]\n",
	       ctx->idx, tag,
	       DPU_REG_READ(c, CTL_LAYER(lm)),
	       DPU_REG_READ(c, CTL_LAYER_EXT(lm)),
	       DPU_REG_READ(c, CTL_LAYER_ACTIVE),
	       DPU_REG_READ(c, CTL_INTF_FLUSH),
	       DPU_REG_READ(c, CTL_DSC_FLUSH),
	       DPU_REG_READ(c, CTL_MERGE_3D_FLUSH),
	       DPU_REG_READ(c, CTL_CDM_FLUSH),
	       DPU_REG_READ(c, CTL_PERIPH_FLUSH));
}

/*
 * GARNET debug: how fast does CTL_FLUSH drain, and when does the ctl path
 * raise the hw initiated (sticky) reset?  Sampled right after the flush write.
 * Runs with the encoder spinlock held (irqs off), so it busy waits.
 */
static void dpu_hw_ctl_dbg_drain(struct dpu_hw_ctl *ctx)
{
	static const unsigned int at_us[] = { 0, 2, 5, 10, 50, 200 };
	char trace[160];
	unsigned int prev = 0;
	int i, n = 0;

	for (i = 0; i < ARRAY_SIZE(at_us); i++) {
		if (at_us[i] > prev)
			udelay(at_us[i] - prev);
		prev = at_us[i];
		n += scnprintf(trace + n, sizeof(trace) - n, " %u:%08x/%u",
			       at_us[i],
			       DPU_REG_READ(&ctx->hw, CTL_FLUSH),
			       DPU_REG_READ(&ctx->hw, CTL_SW_RESET) & 0x1);
	}

	pr_err("GARNET-DBG ctl%d: drain t_us:flush/swreset =%s\n", ctx->idx, trace);
}

/*
 * GARNET debug: write a flush mask (optionally preceded by the DSC sub-block
 * flush register write, like the real path does) and report what the ctl path
 * thinks of it.  Returns true if the ctl path requested a reset and the reset
 * did not complete by itself; the stuck reset is cleared again before
 * returning so the next test starts from a clean state.
 *
 * Runs with the encoder spinlock held, so no sleeping.
 */
static bool dpu_hw_ctl_dbg_probe_once(struct dpu_hw_ctl *ctx, const char *what,
				      u32 mask, bool sub_flush)
{
	u32 imm, late;

	if (sub_flush && (mask & BIT(DSC_IDX)))
		DPU_REG_WRITE(&ctx->hw, CTL_DSC_FLUSH,
			      ctx->pending_dsc_flush_mask);

	DPU_REG_WRITE(&ctx->hw, CTL_FLUSH, mask);
	imm = DPU_REG_READ(&ctx->hw, CTL_SW_RESET);
	udelay(20);
	late = DPU_REG_READ(&ctx->hw, CTL_SW_RESET);

	pr_err("GARNET-DBG ctl%d probe %s mask=%08x: swreset now=%08x late=%08x flush=%08x dsc_active=%08x\n",
	       ctx->idx, what, mask, imm, late,
	       DPU_REG_READ(&ctx->hw, CTL_FLUSH),
	       DPU_REG_READ(&ctx->hw, CTL_DSC_ACTIVE));

	if (!(late & 0x1))
		return false;

	DPU_REG_WRITE(&ctx->hw, CTL_SW_RESET_OVERRIDE, 0x1);
	udelay(200);
	DPU_REG_WRITE(&ctx->hw, CTL_SW_RESET_OVERRIDE, 0x0);
	udelay(200);

	return true;
}

/*
 * GARNET debug: find out which flush bit makes the ctl path request a reset.
 * Runs exactly once, from trigger_flush_v1().
 *
 * 1. replay the exact real sequence (DSC sub-block flush + CTL_FLUSH) to check
 *    that the reset reproduces here at all;
 * 2. replay CTL_FLUSH alone (no CTL_DSC_FLUSH write);
 * 3. removal tests: write the real mask with one candidate bit cleared.  A
 *    single bit on its own can be invalid and give a false positive, so the
 *    bit is removed from the real mask instead of written alone.
 */
static void dpu_hw_ctl_dbg_probe_flush(struct dpu_hw_ctl *ctx)
{
	static const struct {
		const char *name;
		const char *label;
		u32 bit;
	} drop[] = {
		{ "dsc0", "without-dsc0", BIT(DSC_IDX) },
		{ "lm0", "without-lm0", BIT(6) },
		{ "dma0", "without-dma0", BIT(11) },
		{ "ctl-cfg", "without-ctl-cfg", CTL_FLUSH_MASK_CTL },
	};
	u32 full = ctx->pending_flush_mask;
	u32 dsc_active;
	int i;

	if (ctx->dbg_probe_done)
		return;
	ctx->dbg_probe_done = 1;

	pr_err("GARNET-DBG ctl%d probe: full mask=%08x dsc_flush=%08x dsc_active=%08x\n",
	       ctx->idx, full, ctx->pending_dsc_flush_mask,
	       DPU_REG_READ(&ctx->hw, CTL_DSC_ACTIVE));
	if (!full) {
		dpu_hw_ctl_dbg_dump(ctx, "probe-post");
		return;
	}

	dpu_hw_ctl_dbg_probe_once(ctx, "real-sequence", full, true);
	dpu_hw_ctl_dbg_probe_once(ctx, "no-sublk-flush", full, false);

	for (i = 0; i < ARRAY_SIZE(drop); i++) {
		if (!(full & drop[i].bit))
			continue;

		if (!dpu_hw_ctl_dbg_probe_once(ctx, drop[i].label,
					      full & ~drop[i].bit, true)) {
			pr_err("GARNET-DBG ctl%d probe: %s is the trigger\n",
			       ctx->idx, drop[i].name);
			break;
		}
	}

	/*
	 * Last: is it the DSC "active" bitmap that the ctl path objects to?
	 * Mainline programs CTL_DSC_ACTIVE on the enable path, downstream
	 * only does so from the DCE update path.
	 */
	dsc_active = DPU_REG_READ(&ctx->hw, CTL_DSC_ACTIVE);
	DPU_REG_WRITE(&ctx->hw, CTL_DSC_ACTIVE, 0);
	dpu_hw_ctl_dbg_probe_once(ctx, "no-dsc-active", full, true);
	DPU_REG_WRITE(&ctx->hw, CTL_DSC_ACTIVE, dsc_active);

	dpu_hw_ctl_dbg_dump(ctx, "probe-post");
}

static u32 dpu_hw_ctl_poll_reset_status(struct dpu_hw_ctl *ctx, u32 timeout_us)
{
	struct dpu_hw_blk_reg_map *c = &ctx->hw;
	ktime_t timeout;
	u32 status;

	timeout = ktime_add_us(ktime_get(), timeout_us);

	/*
	 * it takes around 30us to have mdp finish resetting its ctl path
	 * poll every 50us so that reset should be completed at 1st poll
	 */
	do {
		status = DPU_REG_READ(c, CTL_SW_RESET);
		status &= 0x1;
		if (status)
			usleep_range(20, 50);
	} while (status && ktime_compare_safe(ktime_get(), timeout) < 0);

	return status;
}

static int dpu_hw_ctl_reset_control(struct dpu_hw_ctl *ctx)
{
	struct dpu_hw_blk_reg_map *c = &ctx->hw;
	u32 before, after;

	pr_debug("issuing hw ctl reset for ctl:%d\n", ctx->idx);
	before = DPU_REG_READ(c, CTL_SW_RESET);
	DPU_REG_WRITE(c, CTL_SW_RESET, 0x1);
	after = DPU_REG_READ(c, CTL_SW_RESET);
	pr_err("GARNET-DBG ctl%d: sw reset from %pS, before=%x after=%x override=%x\n",
	       ctx->idx, __builtin_return_address(0), before, after,
	       DPU_REG_READ(c, CTL_SW_RESET_OVERRIDE));
	if (dpu_hw_ctl_poll_reset_status(ctx, DPU_REG_RESET_TIMEOUT_US))
		return -EINVAL;

	return 0;
}

static void dpu_hw_ctl_hard_reset(struct dpu_hw_ctl *ctx, bool reset)
{
	DPU_REG_WRITE(&ctx->hw, CTL_SW_RESET_OVERRIDE, reset ? 0x1 : 0x0);
	if (reset)
		usleep_range(2000, 2500);
}

static bool dpu_hw_ctl_is_reset_pending(struct dpu_hw_ctl *ctx)
{
	return !!(DPU_REG_READ(&ctx->hw, CTL_SW_RESET) & 0x1);
}

static int dpu_hw_ctl_wait_reset_status(struct dpu_hw_ctl *ctx)
{
	struct dpu_hw_blk_reg_map *c = &ctx->hw;
	ktime_t start;
	u32 status;

	status = DPU_REG_READ(c, CTL_SW_RESET);
	status &= 0x01;
	if (!status)
		return 0;

	pr_err("GARNET-DBG ctl%d: wait enter swreset=%x override=%x top=%08x\n",
	       ctx->idx, status, DPU_REG_READ(c, CTL_SW_RESET_OVERRIDE),
	       DPU_REG_READ(c, CTL_TOP));
	dpu_hw_ctl_dbg_dump(ctx, "reset-pending");

	start = ktime_get();
	if (dpu_hw_ctl_poll_reset_status(ctx, DPU_REG_WAIT_RESET_TIMEOUT_US)) {
		pr_err("GARNET-DBG ctl%d: hw recovery incomplete after %lld us swreset=%x override=%x\n",
		       ctx->idx, ktime_to_us(ktime_sub(ktime_get(), start)),
		       DPU_REG_READ(c, CTL_SW_RESET),
		       DPU_REG_READ(c, CTL_SW_RESET_OVERRIDE));
		return -EINVAL;
	}

	pr_err("GARNET-DBG ctl%d: hw recovery OK after %lld us\n",
	       ctx->idx, ktime_to_us(ktime_sub(ktime_get(), start)));

	return 0;
}

static void dpu_hw_ctl_clear_all_blendstages(struct dpu_hw_ctl *ctx)
{
	struct dpu_hw_blk_reg_map *c = &ctx->hw;
	int i;

	for (i = 0; i < ctx->mixer_count; i++) {
		enum dpu_lm mixer_id = ctx->mixer_hw_caps[i].id;

		DPU_REG_WRITE(c, CTL_LAYER(mixer_id), 0);
		DPU_REG_WRITE(c, CTL_LAYER_EXT(mixer_id), 0);
		DPU_REG_WRITE(c, CTL_LAYER_EXT2(mixer_id), 0);
		DPU_REG_WRITE(c, CTL_LAYER_EXT3(mixer_id), 0);
	}

	DPU_REG_WRITE(c, CTL_FETCH_PIPE_ACTIVE, 0);
}

struct ctl_blend_config {
	int idx, shift, ext_shift;
};

static const struct ctl_blend_config ctl_blend_config[][2] = {
	[SSPP_NONE] = { { -1 }, { -1 } },
	[SSPP_MAX] =  { { -1 }, { -1 } },
	[SSPP_VIG0] = { { 0, 0,  0  }, { 3, 0 } },
	[SSPP_VIG1] = { { 0, 3,  2  }, { 3, 4 } },
	[SSPP_VIG2] = { { 0, 6,  4  }, { 3, 8 } },
	[SSPP_VIG3] = { { 0, 26, 6  }, { 3, 12 } },
	[SSPP_RGB0] = { { 0, 9,  8  }, { -1 } },
	[SSPP_RGB1] = { { 0, 12, 10 }, { -1 } },
	[SSPP_RGB2] = { { 0, 15, 12 }, { -1 } },
	[SSPP_RGB3] = { { 0, 29, 14 }, { -1 } },
	[SSPP_DMA0] = { { 0, 18, 16 }, { 2, 8 } },
	[SSPP_DMA1] = { { 0, 21, 18 }, { 2, 12 } },
	[SSPP_DMA2] = { { 2, 0      }, { 2, 16 } },
	[SSPP_DMA3] = { { 2, 4      }, { 2, 20 } },
	[SSPP_DMA4] = { { 4, 0      }, { 4, 8 } },
	[SSPP_DMA5] = { { 4, 4      }, { 4, 12 } },
	[SSPP_CURSOR0] =  { { 1, 20 }, { -1 } },
	[SSPP_CURSOR1] =  { { 1, 26 }, { -1 } },
};

static void dpu_hw_ctl_setup_blendstage(struct dpu_hw_ctl *ctx,
	enum dpu_lm lm, struct dpu_hw_stage_cfg *stage_cfg)
{
	struct dpu_hw_blk_reg_map *c = &ctx->hw;
	u32 mix, ext, mix_ext;
	u32 mixercfg[5] = { 0 };
	int i, j;
	int stages;
	int pipes_per_stage;

	stages = _mixer_stages(ctx->mixer_hw_caps, ctx->mixer_count, lm);
	if (stages < 0)
		return;

	if (test_bit(DPU_MIXER_SOURCESPLIT,
		&ctx->mixer_hw_caps->features))
		pipes_per_stage = PIPES_PER_STAGE;
	else
		pipes_per_stage = 1;

	mixercfg[0] = CTL_MIXER_BORDER_OUT; /* always set BORDER_OUT */

	if (!stage_cfg)
		goto exit;

	for (i = 0; i <= stages; i++) {
		/* overflow to ext register if 'i + 1 > 7' */
		mix = (i + 1) & 0x7;
		ext = i >= 7;
		mix_ext = (i + 1) & 0xf;

		for (j = 0 ; j < pipes_per_stage; j++) {
			enum dpu_sspp_multirect_index rect_index =
				stage_cfg->multirect_index[i][j];
			enum dpu_sspp pipe = stage_cfg->stage[i][j];
			const struct ctl_blend_config *cfg =
				&ctl_blend_config[pipe][rect_index == DPU_SSPP_RECT_1];

			/*
			 * CTL_LAYER has 3-bit field (and extra bits in EXT register),
			 * all EXT registers has 4-bit fields.
			 */
			if (cfg->idx == -1) {
				continue;
			} else if (cfg->idx == 0) {
				mixercfg[0] |= mix << cfg->shift;
				mixercfg[1] |= ext << cfg->ext_shift;
			} else {
				mixercfg[cfg->idx] |= mix_ext << cfg->shift;
			}
		}
	}

exit:
	DPU_REG_WRITE(c, CTL_LAYER(lm), mixercfg[0]);
	DPU_REG_WRITE(c, CTL_LAYER_EXT(lm), mixercfg[1]);
	DPU_REG_WRITE(c, CTL_LAYER_EXT2(lm), mixercfg[2]);
	DPU_REG_WRITE(c, CTL_LAYER_EXT3(lm), mixercfg[3]);
	if (ctx->mdss_ver->core_major_ver >= 9)
		DPU_REG_WRITE(c, CTL_LAYER_EXT4(lm), mixercfg[4]);
}


static void dpu_hw_ctl_intf_cfg_v1(struct dpu_hw_ctl *ctx,
		struct dpu_hw_intf_cfg *cfg)
{
	struct dpu_hw_blk_reg_map *c = &ctx->hw;
	u32 intf_active = 0;
	u32 dsc_active = 0;
	u32 wb_active = 0;
	u32 cwb_active = 0;
	u32 mode_sel = 0;
	u32 merge_3d_active = 0;

	/* CTL_TOP[31:28] carries group_id to collate CTL paths
	 * per VM. Explicitly disable it until VM support is
	 * added in SW. Power on reset value is not disable.
	 */
	if (ctx->mdss_ver->core_major_ver >= 7)
		mode_sel = CTL_DEFAULT_GROUP_ID  << 28;

	if (cfg->intf_mode_sel == DPU_CTL_MODE_SEL_CMD)
		mode_sel |= BIT(17);

	intf_active = DPU_REG_READ(c, CTL_INTF_ACTIVE);
	wb_active = DPU_REG_READ(c, CTL_WB_ACTIVE);
	cwb_active = DPU_REG_READ(c, CTL_CWB_ACTIVE);
	dsc_active = DPU_REG_READ(c, CTL_DSC_ACTIVE);
	merge_3d_active = DPU_REG_READ(c, CTL_MERGE_3D_ACTIVE);

	if (cfg->intf)
		intf_active |= BIT(cfg->intf - INTF_0);

	if (cfg->wb)
		wb_active |= BIT(cfg->wb - WB_0);

	if (cfg->cwb)
		cwb_active |= cfg->cwb;

	if (cfg->dsc && !dpu_dsc_no_active)
		dsc_active |= cfg->dsc;

	if (cfg->merge_3d)
		merge_3d_active |= BIT(cfg->merge_3d - MERGE_3D_0);

	DPU_REG_WRITE(c, CTL_TOP, mode_sel);
	DPU_REG_WRITE(c, CTL_INTF_ACTIVE, intf_active);
	DPU_REG_WRITE(c, CTL_WB_ACTIVE, wb_active);
	DPU_REG_WRITE(c, CTL_CWB_ACTIVE, cwb_active);
	DPU_REG_WRITE(c, CTL_DSC_ACTIVE, dsc_active);
	DPU_REG_WRITE(c, CTL_MERGE_3D_ACTIVE, merge_3d_active);

	if (cfg->intf_master)
		DPU_REG_WRITE(c, CTL_INTF_MASTER, BIT(cfg->intf_master - INTF_0));

	if (cfg->cdm)
		DPU_REG_WRITE(c, CTL_CDM_ACTIVE, cfg->cdm);
}

static void dpu_hw_ctl_intf_cfg(struct dpu_hw_ctl *ctx,
		struct dpu_hw_intf_cfg *cfg)
{
	struct dpu_hw_blk_reg_map *c = &ctx->hw;
	u32 intf_cfg = 0;

	intf_cfg |= (cfg->intf & 0xF) << 4;

	if (cfg->mode_3d) {
		intf_cfg |= BIT(19);
		intf_cfg |= (cfg->mode_3d - 0x1) << 20;
	}

	if (cfg->wb)
		intf_cfg |= (cfg->wb & 0x3) + 2;

	switch (cfg->intf_mode_sel) {
	case DPU_CTL_MODE_SEL_VID:
		intf_cfg &= ~BIT(17);
		intf_cfg &= ~(0x3 << 15);
		break;
	case DPU_CTL_MODE_SEL_CMD:
		intf_cfg |= BIT(17);
		intf_cfg |= ((cfg->stream_sel & 0x3) << 15);
		break;
	default:
		pr_err("unknown interface type %d\n", cfg->intf_mode_sel);
		return;
	}

	DPU_REG_WRITE(c, CTL_TOP, intf_cfg);
}

static void dpu_hw_ctl_reset_intf_cfg_v1(struct dpu_hw_ctl *ctx,
		struct dpu_hw_intf_cfg *cfg)
{
	struct dpu_hw_blk_reg_map *c = &ctx->hw;
	u32 intf_active = 0;
	u32 intf_master = 0;
	u32 wb_active = 0;
	u32 cwb_active = 0;
	u32 merge3d_active = 0;
	u32 dsc_active;
	u32 cdm_active;

	/*
	 * This API resets each portion of the CTL path namely,
	 * clearing the sspps staged on the lm, merge_3d block,
	 * interfaces , writeback etc to ensure clean teardown of the pipeline.
	 * This will be used for writeback to begin with to have a
	 * proper teardown of the writeback session but upon further
	 * validation, this can be extended to all interfaces.
	 */
	if (cfg->merge_3d) {
		merge3d_active = DPU_REG_READ(c, CTL_MERGE_3D_ACTIVE);
		merge3d_active &= ~BIT(cfg->merge_3d - MERGE_3D_0);
		DPU_REG_WRITE(c, CTL_MERGE_3D_ACTIVE,
				merge3d_active);
	}

	if (ctx->ops.clear_all_blendstages)
		ctx->ops.clear_all_blendstages(ctx);

	if (ctx->ops.set_active_lms)
		ctx->ops.set_active_lms(ctx, NULL);

	if (ctx->ops.set_active_fetch_pipes)
		ctx->ops.set_active_fetch_pipes(ctx, NULL);

	if (ctx->ops.set_active_pipes)
		ctx->ops.set_active_pipes(ctx, NULL);

	if (cfg->intf) {
		intf_active = DPU_REG_READ(c, CTL_INTF_ACTIVE);
		intf_active &= ~BIT(cfg->intf - INTF_0);
		DPU_REG_WRITE(c, CTL_INTF_ACTIVE, intf_active);

		intf_master = DPU_REG_READ(c, CTL_INTF_MASTER);

		/* Unset this intf as master, if it is the current master */
		if (intf_master == BIT(cfg->intf - INTF_0)) {
			DPU_DEBUG_DRIVER("Unsetting INTF_%d master\n", cfg->intf - INTF_0);
			DPU_REG_WRITE(c, CTL_INTF_MASTER, 0);
		}
	}

	if (cfg->cwb) {
		cwb_active = DPU_REG_READ(c, CTL_CWB_ACTIVE);
		cwb_active &= ~cfg->cwb;
		DPU_REG_WRITE(c, CTL_CWB_ACTIVE, cwb_active);
	}

	if (cfg->wb) {
		wb_active = DPU_REG_READ(c, CTL_WB_ACTIVE);
		wb_active &= ~BIT(cfg->wb - WB_0);
		DPU_REG_WRITE(c, CTL_WB_ACTIVE, wb_active);
	}

	if (cfg->dsc) {
		dsc_active = DPU_REG_READ(c, CTL_DSC_ACTIVE);
		dsc_active &= ~cfg->dsc;
		DPU_REG_WRITE(c, CTL_DSC_ACTIVE, dsc_active);
	}

	if (cfg->cdm) {
		cdm_active = DPU_REG_READ(c, CTL_CDM_ACTIVE);
		cdm_active &= ~cfg->cdm;
		DPU_REG_WRITE(c, CTL_CDM_ACTIVE, cdm_active);
	}
}

static void dpu_hw_ctl_set_active_fetch_pipes(struct dpu_hw_ctl *ctx,
					      unsigned long *fetch_active)
{
	int i;
	u32 val = 0;

	if (fetch_active) {
		for (i = 0; i < SSPP_MAX; i++) {
			if (test_bit(i, fetch_active) &&
				fetch_tbl[i] != CTL_INVALID_BIT)
				val |= BIT(fetch_tbl[i]);
		}
	}

	DPU_REG_WRITE(&ctx->hw, CTL_FETCH_PIPE_ACTIVE, val);
}

static void dpu_hw_ctl_set_active_pipes(struct dpu_hw_ctl *ctx,
					unsigned long *active_pipes)
{
	int i;
	u32 val = 0;

	if (active_pipes) {
		for (i = 0; i < SSPP_MAX; i++) {
			if (test_bit(i, active_pipes) &&
			    fetch_tbl[i] != CTL_INVALID_BIT)
				val |= BIT(fetch_tbl[i]);
		}
	}

	DPU_REG_WRITE(&ctx->hw, CTL_PIPE_ACTIVE, val);
}

static void dpu_hw_ctl_set_active_lms(struct dpu_hw_ctl *ctx,
				      unsigned long *active_lms)
{
	int i;
	u32 val = 0;

	if (active_lms) {
		for (i = LM_0; i < LM_MAX; i++) {
			if (test_bit(i, active_lms) &&
			    lm_tbl[i] != CTL_INVALID_BIT)
				val |= BIT(lm_tbl[i]);
		}
	}

	DPU_REG_WRITE(&ctx->hw, CTL_LAYER_ACTIVE, val);
}

/**
 * dpu_hw_ctl_init() - Initializes the ctl_path hw driver object.
 * Should be called before accessing any ctl_path register.
 * @dev:  Corresponding device for devres management
 * @cfg:  ctl_path catalog entry for which driver object is required
 * @addr: mapped register io address of MDP
 * @mdss_ver: dpu core's major and minor versions
 * @mixer_count: Number of mixers in @mixer
 * @mixer: Pointer to an array of Layer Mixers defined in the catalog
 */
struct dpu_hw_ctl *dpu_hw_ctl_init(struct drm_device *dev,
				   const struct dpu_ctl_cfg *cfg,
				   void __iomem *addr,
				   const struct dpu_mdss_version *mdss_ver,
				   u32 mixer_count,
				   const struct dpu_lm_cfg *mixer)
{
	struct dpu_hw_ctl *c;

	c = drmm_kzalloc(dev, sizeof(*c), GFP_KERNEL);
	if (!c)
		return ERR_PTR(-ENOMEM);

	c->hw.blk_addr = addr + cfg->base;
	c->hw.log_mask = DPU_DBG_MASK_CTL;

	c->caps = cfg;
	c->mdss_ver = mdss_ver;

	if (mdss_ver->core_major_ver >= 5) {
		c->ops.trigger_flush = dpu_hw_ctl_trigger_flush_v1;
		c->ops.setup_intf_cfg = dpu_hw_ctl_intf_cfg_v1;
		c->ops.reset_intf_cfg = dpu_hw_ctl_reset_intf_cfg_v1;
		c->ops.update_pending_flush_intf =
			dpu_hw_ctl_update_pending_flush_intf_v1;

		c->ops.update_pending_flush_periph =
			dpu_hw_ctl_update_pending_flush_periph_v1;

		c->ops.update_pending_flush_merge_3d =
			dpu_hw_ctl_update_pending_flush_merge_3d_v1;
		c->ops.update_pending_flush_wb = dpu_hw_ctl_update_pending_flush_wb_v1;
		c->ops.update_pending_flush_cwb = dpu_hw_ctl_update_pending_flush_cwb_v1;
		c->ops.update_pending_flush_dsc =
			dpu_hw_ctl_update_pending_flush_dsc_v1;
		c->ops.update_pending_flush_cdm = dpu_hw_ctl_update_pending_flush_cdm_v1;
	} else {
		c->ops.trigger_flush = dpu_hw_ctl_trigger_flush;
		c->ops.setup_intf_cfg = dpu_hw_ctl_intf_cfg;
		c->ops.update_pending_flush_intf =
			dpu_hw_ctl_update_pending_flush_intf;
		c->ops.update_pending_flush_wb = dpu_hw_ctl_update_pending_flush_wb;
		c->ops.update_pending_flush_cdm = dpu_hw_ctl_update_pending_flush_cdm;
	}
	c->ops.clear_pending_flush = dpu_hw_ctl_clear_pending_flush;
	c->ops.update_pending_flush = dpu_hw_ctl_update_pending_flush;
	c->ops.get_pending_flush = dpu_hw_ctl_get_pending_flush;
	c->ops.get_flush_register = dpu_hw_ctl_get_flush_register;
	c->ops.trigger_start = dpu_hw_ctl_trigger_start;
	c->ops.is_started = dpu_hw_ctl_is_started;
	c->ops.trigger_pending = dpu_hw_ctl_trigger_pending;
	c->ops.reset = dpu_hw_ctl_reset_control;
	c->ops.hard_reset = dpu_hw_ctl_hard_reset;
	c->ops.is_reset_pending = dpu_hw_ctl_is_reset_pending;
	c->ops.wait_reset_status = dpu_hw_ctl_wait_reset_status;
	c->ops.dbg_dump = dpu_hw_ctl_dbg_dump;
	if (mdss_ver->core_major_ver < 12) {
		c->ops.clear_all_blendstages = dpu_hw_ctl_clear_all_blendstages;
		c->ops.setup_blendstage = dpu_hw_ctl_setup_blendstage;
	} else {
		c->ops.set_active_pipes = dpu_hw_ctl_set_active_pipes;
		c->ops.set_active_lms = dpu_hw_ctl_set_active_lms;
	}
	c->ops.update_pending_flush_sspp = dpu_hw_ctl_update_pending_flush_sspp;
	c->ops.update_pending_flush_mixer = dpu_hw_ctl_update_pending_flush_mixer;
	if (mdss_ver->core_major_ver >= 7)
		c->ops.update_pending_flush_dspp = dpu_hw_ctl_update_pending_flush_dspp_sub_blocks;
	else
		c->ops.update_pending_flush_dspp = dpu_hw_ctl_update_pending_flush_dspp;

	if (mdss_ver->core_major_ver >= 7)
		c->ops.set_active_fetch_pipes = dpu_hw_ctl_set_active_fetch_pipes;

	c->idx = cfg->id;
	c->mixer_count = mixer_count;
	c->mixer_hw_caps = mixer;

	return c;
}
