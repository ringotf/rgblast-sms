#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "hardware/dma.h"
#include "hardware/irq.h"

#include "dvi.h"
#include "dvi_timing.h"
#include "dvi_serialiser.h"
#include "tmds_encode.h"
#include "hardware/gpio.h"
#include "hardware/sync.h"
#include "pico/time.h"
#include "pico/platform.h"

#include "../main.h"

// Time-critical functions pulled into RAM but each in a unique section to
// allow garbage collection
#define __dvi_func(f) __not_in_flash_func(f)
#define __dvi_func_x(f) __scratch_x(__STRING(f)) f
//#define pixels_in_scanline 256
//#define scanlines_in_active_area 192
//#define header_scanlines ((240 - scanlines_in_active_area) / 2)
//#define pixels_border (320 - pixels_in_scanline) / 2

// We require exclusive use of a DMA IRQ line. (you wouldn't want to share
// anyway). It's possible in theory to hook both IRQs and have two DVI outs.
static struct dvi_inst *dma_irq_privdata[2];
static void dvi_dma0_irq();
static void dvi_dma1_irq();
static void scanline_lut_init(void);

static inline void dvi_update_data_packet(struct dvi_inst *inst) {
    data_packet_t packet;
    if (!dvi_update_data_packet_(inst, &packet)) {
        set_null(&packet, sizeof(data_packet_t));
    }
    bool vsync = inst->timing_state.v_state == DVI_STATE_SYNC;
    encode(&inst->next_data_stream, &packet, inst->timing->v_sync_polarity == vsync, inst->timing->h_sync_polarity);
}

void dvi_init(struct dvi_inst *inst, uint spinlock_tmds_queue, uint spinlock_colour_queue) {
    inst->dvi_started = false;
    inst->timing_state.v_ctr  = 0;
    inst->dvi_frame_count = 0;
    inst->vertical_repeat = DVI_VERTICAL_REPEAT_DEFAULT;

    scanline_lut_init();
    dvi_audio_init(inst);
    dvi_timing_state_init(&inst->timing_state);
    dvi_serialiser_init(&inst->ser_cfg);
    for (int i = 0; i < N_TMDS_LANES; ++i) {
        inst->dma_cfg[i].chan_ctrl = dma_claim_unused_channel(true);
        inst->dma_cfg[i].chan_data = dma_claim_unused_channel(true);
        inst->dma_cfg[i].tx_fifo = (void*)&inst->ser_cfg.pio->txf[inst->ser_cfg.sm_tmds[i]];
        inst->dma_cfg[i].dreq = pio_get_dreq(inst->ser_cfg.pio, inst->ser_cfg.sm_tmds[i], true);
    }
    inst->late_scanline_ctr = 0;
    inst->tmds_buf_release[0] = NULL;
    inst->tmds_buf_release[1] = NULL;
    queue_init_with_spinlock(&inst->q_tmds_valid,   sizeof(void*),  8, spinlock_tmds_queue);
    queue_init_with_spinlock(&inst->q_tmds_free,    sizeof(void*),  8, spinlock_tmds_queue);
    queue_init_with_spinlock(&inst->q_colour_valid, sizeof(void*),  8, spinlock_colour_queue);
    queue_init_with_spinlock(&inst->q_colour_free,  sizeof(void*),  8, spinlock_colour_queue);

    dvi_setup_scanline_for_vblank(inst->timing, inst->dma_cfg, true, &inst->dma_list_vblank_sync);
    dvi_setup_scanline_for_vblank(inst->timing, inst->dma_cfg, false, &inst->dma_list_vblank_nosync);
    dvi_setup_scanline_for_active(inst->timing, inst->dma_cfg, (void*)SRAM_BASE, &inst->dma_list_active, 0);
    dvi_setup_scanline_for_active(inst->timing, inst->dma_cfg, NULL, &inst->dma_list_error, 0);
    dvi_setup_scanline_for_active(inst->timing, inst->dma_cfg, NULL, &inst->dma_list_active_blank, 1);
    dvi_setup_scanline_for_active(inst->timing, inst->dma_cfg, NULL, &inst->dma_list_scanline, 2);

    uint16_t mask = 0;

#ifdef DVI_1BPP_BUFFER
    mask = 0x1f;  // To account for worst case of 1bpp horizontal pixels generated 32 bits at a time (e.g. 720x568)
#endif

    for (int i = 0; i < DVI_N_TMDS_BUFFERS; ++i) {
#if DVI_MONOCHROME_TMDS
        void *tmdsbuf = malloc(((inst->timing->h_active_pixels + mask) & (~mask)) / DVI_SYMBOLS_PER_WORD * sizeof(uint32_t));
#else
        void *tmdsbuf = malloc(TMDS_CHANNELS * ((inst->timing->h_active_pixels + mask) & (~mask)) / DVI_SYMBOLS_PER_WORD * sizeof(uint32_t));
#endif
        if (!tmdsbuf) {
            panic("TMDS buffer allocation failed");
        }
        queue_add_blocking_u32(&inst->q_tmds_free, &tmdsbuf);
    }

    set_AVI_info_frame(&inst->avi_info_frame, UNDERSCAN, RGB, ITU601, PIC_ASPECT_RATIO_4_3, SAME_AS_PAR, FULL,
                       (inst->timing->h_active_pixels == 720) ? _720x576P50 : _640x480P60);
    /* 0x08 = game console (CEA-861 Source Device Information). */
    set_SPD_info_frame(&inst->spd_info_frame, "RGBlast", "RGBlast-SMS", 0x08);

}

// The IRQs will run on whichever core calls this function (this is why it's
// called separately from dvi_init)
void dvi_register_irqs_this_core(struct dvi_inst *inst, uint irq_num) {
    uint32_t mask_sync_channel = 1u << inst->dma_cfg[TMDS_SYNC_LANE].chan_data;
    uint32_t mask_all_channels = 0;
    for (int i = 0; i < N_TMDS_LANES; ++i)
        mask_all_channels |= 1u << inst->dma_cfg[i].chan_ctrl | 1u << inst->dma_cfg[i].chan_data;

    dma_hw->ints0 = mask_sync_channel;
    if (irq_num == DMA_IRQ_0) {
        hw_write_masked(&dma_hw->inte0, mask_sync_channel, mask_all_channels);
        dma_irq_privdata[0] = inst;
        irq_set_exclusive_handler(DMA_IRQ_0, dvi_dma0_irq);
    }
    else {
        hw_write_masked(&dma_hw->inte1, mask_sync_channel, mask_all_channels);
        dma_irq_privdata[1] = inst;
        irq_set_exclusive_handler(DMA_IRQ_1, dvi_dma1_irq);
    }
    irq_set_enabled(irq_num, true);
}

void dvi_unregister_irqs_this_core(struct dvi_inst *inst, uint irq_num) {
    irq_set_enabled(irq_num, false);
    if (irq_num == DMA_IRQ_0) {
         irq_remove_handler(DMA_IRQ_0, dvi_dma0_irq);
    } else {
         irq_remove_handler(DMA_IRQ_1, dvi_dma1_irq);
    }
    if (inst->tmds_buf_release[1]) {
        queue_try_add_u32(&inst->q_tmds_free, &inst->tmds_buf_release[1]);
    }
    if (inst->tmds_buf_release[0]) {
        queue_try_add_u32(&inst->q_tmds_free, &inst->tmds_buf_release[0]);
    }
    inst->tmds_buf_release[1] = NULL;
    inst->tmds_buf_release[0] = NULL;
}

// Set up control channels to make transfers to data channels' control
// registers (but don't trigger the control channels -- this is done either by
// data channel CHAIN_TO or an initial write to MULTI_CHAN_TRIGGER)
static inline void __attribute__((always_inline)) _dvi_load_dma_op(const struct dvi_lane_dma_cfg dma_cfg[], struct dvi_scanline_dma_list *l) {
    for (int i = 0; i < N_TMDS_LANES; ++i) {
        dma_channel_config cfg = dma_channel_get_default_config(dma_cfg[i].chan_ctrl);
        channel_config_set_ring(&cfg, true, 4); // 16-byte write wrap
        channel_config_set_read_increment(&cfg, true);
        channel_config_set_write_increment(&cfg, true);
        dma_channel_configure(
            dma_cfg[i].chan_ctrl,
            &cfg,
            &dma_hw->ch[dma_cfg[i].chan_data],
            dvi_lane_from_list(l, i),
            4, // Configure all 4 registers then halt until next CHAIN_TO
            false
        );
    }
}

// Setup first set of control block lists, configure the control channels, and
// trigger them. Control channels will subsequently be triggered only by DMA
// CHAIN_TO on data channel completion. IRQ handler *must* be prepared before
// calling this. (Hooked to DMA IRQ0)
void dvi_start(struct dvi_inst *inst) {
    if (inst->dvi_started) {
        return;
    }
    dvi_timing_state_init(&inst->timing_state);
    inst->tmds_buf_release[0] = NULL;
    inst->tmds_buf_release[1] = NULL;
    _dvi_load_dma_op(inst->dma_cfg, &inst->dma_list_vblank_nosync);
    dma_start_channel_mask(
        (1u << inst->dma_cfg[0].chan_ctrl) |
        (1u << inst->dma_cfg[1].chan_ctrl) |
        (1u << inst->dma_cfg[2].chan_ctrl));

    // We really don't want the FIFOs to bottom out, so wait for full before
    // starting the shift-out.
    for (int i = 0; i < N_TMDS_LANES; ++i)
        while (!pio_sm_is_tx_fifo_full(inst->ser_cfg.pio, inst->ser_cfg.sm_tmds[i]))
            tight_loop_contents();
    dvi_serialiser_enable(&inst->ser_cfg, true);
    inst->dvi_started = true;
}

void dvi_stop(struct dvi_inst *inst) {
    if (!inst->dvi_started) {
        return;
    }
    uint mask  = 0;
    for (int i = 0; i < N_TMDS_LANES; ++i) {
        dma_channel_config cfg = dma_channel_get_default_config(inst->dma_cfg[i].chan_ctrl);
        dma_channel_set_config(inst->dma_cfg[i].chan_ctrl, &cfg, false);
        cfg = dma_channel_get_default_config(inst->dma_cfg[i].chan_data);
        dma_channel_set_config(inst->dma_cfg[i].chan_data, &cfg, false);
        mask |= 1 << inst->dma_cfg[i].chan_data;
        mask |= 1 << inst->dma_cfg[i].chan_ctrl;
    }

    dma_channel_abort(mask);
    dma_irqn_acknowledge_channel(0, inst->dma_cfg[TMDS_SYNC_LANE].chan_data);
    dma_hw->ints0 = 1u << inst->dma_cfg[TMDS_SYNC_LANE].chan_data;

    dvi_serialiser_enable(&inst->ser_cfg, false);
    inst->dvi_started = false;
}

static inline void __dvi_func_x(_dvi_prepare_scanline_8bpp)(struct dvi_inst *inst, uint32_t *scanbuf) {
    uint32_t *tmdsbuf = NULL;
    queue_remove_blocking_u32(&inst->q_tmds_free, &tmdsbuf);
    uint pixwidth = inst->timing->h_active_pixels;
    uint words_per_channel = pixwidth / DVI_SYMBOLS_PER_WORD;
    // Scanline buffers are half-resolution; the functions take the number of *input* pixels as parameter.
    tmds_encode_data_channel_8bpp(scanbuf, tmdsbuf + 0 * words_per_channel, pixwidth / 2, DVI_8BPP_BLUE_MSB,  DVI_8BPP_BLUE_LSB );
    tmds_encode_data_channel_8bpp(scanbuf, tmdsbuf + 1 * words_per_channel, pixwidth / 2, DVI_8BPP_GREEN_MSB, DVI_8BPP_GREEN_LSB);
    tmds_encode_data_channel_8bpp(scanbuf, tmdsbuf + 2 * words_per_channel, pixwidth / 2, DVI_8BPP_RED_MSB,   DVI_8BPP_RED_LSB  );
    queue_add_blocking_u32(&inst->q_tmds_valid, &tmdsbuf);
}

static inline void __dvi_func_x(_dvi_prepare_scanline_16bpp)(struct dvi_inst *inst, uint32_t *scanbuf) {
    uint32_t *tmdsbuf = NULL;
    queue_remove_blocking_u32(&inst->q_tmds_free, &tmdsbuf);
    uint pixwidth = inst->timing->h_active_pixels;
    uint words_per_channel = pixwidth / DVI_SYMBOLS_PER_WORD;
    tmds_encode_data_channel_16bpp(scanbuf, tmdsbuf + 0 * words_per_channel, pixwidth / 2, DVI_16BPP_BLUE_MSB,  DVI_16BPP_BLUE_LSB );
    tmds_encode_data_channel_16bpp(scanbuf, tmdsbuf + 1 * words_per_channel, pixwidth / 2, DVI_16BPP_GREEN_MSB, DVI_16BPP_GREEN_LSB);
    tmds_encode_data_channel_16bpp(scanbuf, tmdsbuf + 2 * words_per_channel, pixwidth / 2, DVI_16BPP_RED_MSB,   DVI_16BPP_RED_LSB  );
    queue_add_blocking_u32(&inst->q_tmds_valid, &tmdsbuf);
}

static inline void __dvi_func_x(_dvi_prepare_scanline_12bpp)(struct dvi_inst *inst, uint32_t *scanbuf) {
	uint32_t *tmdsbuf;
	queue_remove_blocking_u32(&inst->q_tmds_free, &tmdsbuf);
	uint pixwidth = inst->timing->h_active_pixels;
	uint words_per_channel = pixwidth / DVI_SYMBOLS_PER_WORD;

	tmds_encode_data_channel_16bpp(scanbuf, tmdsbuf + 0 * words_per_channel, pixwidth / 2, DVI_12BPP_BLUE_MSB,  DVI_12BPP_BLUE_LSB );
	tmds_encode_data_channel_16bpp(scanbuf, tmdsbuf + 1 * words_per_channel, pixwidth / 2, DVI_12BPP_GREEN_MSB, DVI_12BPP_GREEN_LSB);
	tmds_encode_data_channel_16bpp(scanbuf, tmdsbuf + 2 * words_per_channel, pixwidth / 2, DVI_12BPP_RED_MSB,   DVI_12BPP_RED_LSB  );
    
	queue_add_blocking_u32(&inst->q_tmds_valid, &tmdsbuf);
}

//
//PICO GG LCD DVI Output
//

uint8_t empty_scanline[320] __attribute__((aligned(4)));
/* Line scratch only (full 16-bit FB overflows RAM). Dim modes 1-7 use
 * encode_line16 on core0. Bright uses RGB222->RGB332 LUT then 8bpp encode.
 */
static uint16_t encode_line16[320] __attribute__((aligned(4)));
/* Bright: RGB222 -> RGB332 scratch (keeps FB as RGB222). Dim Off reuses encode_line16
 * as uint8 scratch (modes 1-7 use encode_line16 as uint16; never concurrent). */
static uint8_t encode_line8[320] __attribute__((aligned(4)));
/* RGB222 index -> RGB332 byte for bright 8bpp encode (spare low bits of R/G for grades). */
static uint8_t bright_rgb332_lut[64];
/* All normal modes: RGB222 index -> uint16 RGB444 (DVI_12BPP_* packing). */
static uint16_t scanline_lut16_off[64]; /* mode 0 / mode7 expand: shifted RGB332->RGB444 */
/* Single intensity-dependent dim LUT (modes 1/2/5/6). Content rebuilt for active mode. */
static uint16_t scanline_lut_dim[64];
static uint scanline_lut_dim_mode = 1u; /* which mode scanline_lut_dim currently holds */
/* Mode 7: RGB222 50/30/20 blend computed inline (no 4 KiB blend_lut BSS). */
/* Mode 3 (Solid): flat RGB444; intensity=effect (100% black .. 0% white). Mode 4 legacy grey maps here. */
static uint16_t rgb444_scanline_flat;
static uint scanline_intensity_pct = 50u; /* 0..100 in 10% steps; default matches old hard 50% */
static struct dvi_inst *dim_job_inst;
static uint32_t *dim_tmdsbuf;
static volatile uint32_t dim_job_pending;
static volatile uint32_t dim_job_done;
static volatile uint32_t dim_job_id;
static volatile uint32_t dim_line_index;
/* Next-line RGB222 for mode 7; set with dim job (NULL = clamp to self). */
static const uint8_t *dim_pix_next;
volatile uint32_t dvi_pause_req;

static void __dvi_func(dvi_encode_rgb222_into)(const uint32_t *scanbuf, uint32_t *tmdsbuf, uint pixwidth)
{
	/* Legacy RGB222-in-low-6 / DVI_6BPP path (prepare_scanline_6bpp only; Off uses RGB332). */
	uint words_per_channel = pixwidth / DVI_SYMBOLS_PER_WORD;
	uint n_pix = pixwidth / 4u;
	tmds_encode_data_channel_8bpp(scanbuf, tmdsbuf + 0 * words_per_channel, n_pix, DVI_6BPP_BLUE_MSB,  DVI_6BPP_BLUE_LSB );
	tmds_encode_data_channel_8bpp(scanbuf, tmdsbuf + 1 * words_per_channel, n_pix, DVI_6BPP_GREEN_MSB, DVI_6BPP_GREEN_LSB);
	tmds_encode_data_channel_8bpp(scanbuf, tmdsbuf + 2 * words_per_channel, n_pix, DVI_6BPP_RED_MSB,   DVI_6BPP_RED_LSB  );
}

/* Bright probe: LUT RGB222->RGB332 then DVI_8BPP encode.
 * R/G: 2-bit channels expanded by bit replication into 3-bit RGB332 fields
 * (00->000, 01->010, 10->100, 11->111) => indices 0,2,4,7. B stays 2-bit
 * (DVI_8BPP_BLUE has no 3rd bit). Pack: (map[r]<<5)|(map[g]<<2)|b.
 * n_pix differs per channel: leftshift loops need pixwidth/4, non-leftshift pixwidth/2.
 */
static void __dvi_func(dvi_encode_rgb332_lut_into)(const uint8_t *pix, uint32_t *tmdsbuf, uint pixwidth, uint8_t *scratch)
{
	uint n = (uint)pixels_in_scanline;
	for (uint i = 0; i < n; i++) {
		scratch[i] = bright_rgb332_lut[pix[i]];
	}
	uint words_per_channel = pixwidth / DVI_SYMBOLS_PER_WORD;
	const uint32_t *scanbuf = (const uint32_t *)scratch;
	tmds_encode_data_channel_8bpp(scanbuf, tmdsbuf + 0 * words_per_channel, pixwidth / 4u, DVI_8BPP_BLUE_MSB,  DVI_8BPP_BLUE_LSB );
	tmds_encode_data_channel_8bpp(scanbuf, tmdsbuf + 1 * words_per_channel, pixwidth / 4u, DVI_8BPP_GREEN_MSB, DVI_8BPP_GREEN_LSB);
	tmds_encode_data_channel_8bpp(scanbuf, tmdsbuf + 2 * words_per_channel, pixwidth / 2u, DVI_8BPP_RED_MSB,   DVI_8BPP_RED_LSB  );
}

static void __dvi_func(dvi_tmds_encode_line16)(uint32_t *tmdsbuf, uint pixwidth, const uint16_t *line16)
{
	/* line16 already filled with RGB444; always 12bpp TMDS. */
	uint words_per_channel = pixwidth / DVI_SYMBOLS_PER_WORD;
	uint n_pix = pixwidth / 2u;
	const uint32_t *pixbuf = (const uint32_t *)line16;
	tmds_encode_data_channel_16bpp(pixbuf, tmdsbuf + 0 * words_per_channel, n_pix, DVI_12BPP_BLUE_MSB,  DVI_12BPP_BLUE_LSB );
	tmds_encode_data_channel_16bpp(pixbuf, tmdsbuf + 1 * words_per_channel, n_pix, DVI_12BPP_GREEN_MSB, DVI_12BPP_GREEN_LSB);
	tmds_encode_data_channel_16bpp(pixbuf, tmdsbuf + 2 * words_per_channel, n_pix, DVI_12BPP_RED_MSB,   DVI_12BPP_RED_LSB  );
}

static inline void fill_line16_from_lut(uint16_t *dst, const uint8_t *pix, const uint16_t *lut, uint n)
{
	for (uint i = 0; i < n; i++) {
		dst[i] = lut[pix[i]];
	}
}

static inline void fill_line16_const(uint16_t *dst, uint16_t rgb444, uint n)
{
	for (uint i = 0; i < n; i++) {
		dst[i] = rgb444;
	}
}

static uint32_t *__dvi_func(dvi_encode_rgb222_line)(struct dvi_inst *inst, const uint32_t *scanbuf)
{
	uint32_t *tmdsbuf = NULL;
	queue_remove_blocking_u32(&inst->q_tmds_free, &tmdsbuf);
	dvi_encode_rgb222_into(scanbuf, tmdsbuf, inst->timing->h_active_pixels);
	return tmdsbuf;
}

static uint32_t *__dvi_func(dvi_encode_prepared_line16)(struct dvi_inst *inst, const uint16_t *line16)
{
	uint32_t *tmdsbuf = NULL;
	queue_remove_blocking_u32(&inst->q_tmds_free, &tmdsbuf);
	dvi_tmds_encode_line16(tmdsbuf, inst->timing->h_active_pixels, line16);
	return tmdsbuf;
}

static inline void __dvi_func_x(_dvi_prepare_scanline_6bpp)(struct dvi_inst *inst, const uint32_t *scanbuf) {
	uint32_t *tmdsbuf = dvi_encode_rgb222_line(inst, scanbuf);
	queue_add_blocking_u32(&inst->q_tmds_valid, &tmdsbuf);
}


// "Worker threads" for TMDS encoding (core enters and never returns, but still handles IRQs)

// Version where each record in q_colour_valid is one scanline:
void __dvi_func(dvi_scanbuf_main_8bpp)(struct dvi_inst *inst) {
    while (1) {
        uint32_t *scanbuf = NULL;
        queue_remove_blocking_u32(&inst->q_colour_valid, &scanbuf);
        _dvi_prepare_scanline_8bpp(inst, scanbuf);
        queue_add_blocking_u32(&inst->q_colour_free, &scanbuf);
    }
    __builtin_unreachable();
}

// Ugh copy/paste but it lets us garbage collect the TMDS stuff that is not being used from .scratch_x
void __dvi_func(dvi_scanbuf_main_16bpp)(struct dvi_inst *inst) {
    while (1) {
        uint32_t *scanbuf = NULL;
        queue_remove_blocking_u32(&inst->q_colour_valid, &scanbuf);
        _dvi_prepare_scanline_16bpp(inst, scanbuf);
        queue_add_blocking_u32(&inst->q_colour_free, &scanbuf);
    }
    __builtin_unreachable();
}


// Ugh copy/paste but it lets us garbage collect the TMDS stuff that is not being used from .scratch_x
void __dvi_func(dvi_scanbuf_main_12bpp)(struct dvi_inst *inst) {
	uint y = 0;
	while (1) {
		uint32_t *scanbuf;
		queue_remove_blocking_u32(&inst->q_colour_valid, &scanbuf);
		_dvi_prepare_scanline_12bpp(inst, scanbuf);
		queue_add_blocking_u32(&inst->q_colour_free, &scanbuf);
		++y;
		if (y == inst->timing->v_active_lines) {
			y = 0;
		}
	}
	__builtin_unreachable();
}





/* Solid flat only: intensity 100% -> 0x0000, 70% -> ~0x0555 (old Grey), 0% -> 0x0FFF. */
static void scanline_update_flat(void)
{
	uint pct = scanline_intensity_pct;
	if (pct > 100u) {
		pct = 100u;
	}
	uint level = 100u - pct;
	uint flat = (15u * level + 50u) / 100u;
	if (flat > 15u) {
		flat = 15u;
	}
	rgb444_scanline_flat = (uint16_t)((flat << 8) | (flat << 4) | flat);
}

/* Same expand2to3 as bright_rgb332_lut: R/G {0,2,4,7}, B raw 2-bit.
 * RGB444 base = zero-pad LSBs so 12bpp TMDS indices match DVI_8BPP Off:
 *   R4 = map[r]<<1, G4 = map[g]<<1, B4 = b<<2  (not x5 = 0/5/10/15).
 */
static const uint8_t rgb332_expand2to3[4] = { 0u, 2u, 4u, 7u };

static inline uint16_t rgb444_from_rgb332_shift(uint r2, uint g2, uint b2)
{
	uint r4 = (uint)rgb332_expand2to3[r2 & 3u] << 1; /* 0,4,8,14 */
	uint g4 = (uint)rgb332_expand2to3[g2 & 3u] << 1;
	uint b4 = (b2 & 3u) << 2;                         /* 0,4,8,12 */
	return (uint16_t)((r4 << 8) | (g4 << 4) | b4);
}

/* Rebuild intensity-dependent dim LUT for the active mode only (saves 3x64 uint16 BSS). */
static void scanline_rebuild_intensity_luts(void)
{
	uint pct = scanline_intensity_pct;
	if (pct > 100u) {
		pct = 100u;
	}
	/* Dim-line brightness level (legacy LUT scale): invert effect strength. */
	uint level = 100u - pct;
	uint mode = scanline_lut_dim_mode;
	/* Modes that do not use scanline_lut_dim: leave table untouched. */
	if (mode != 1u && mode != 2u && mode != 5u && mode != 6u) {
		return;
	}

	for (uint p = 0; p < 64u; p++) {
		uint r = (p >> 4) & 3u;
		uint g = (p >> 2) & 3u;
		uint b = p & 3u;
		uint r4 = (uint)rgb332_expand2to3[r] << 1;
		uint g4 = (uint)rgb332_expand2to3[g] << 1;
		uint b4 = b << 2;
		uint16_t out;

		if (mode == 1u) {
			uint r_ch = (r * level) / 100u;
			uint g_ch = (g * level) / 100u;
			uint b_ch = (b * level) / 100u;
			if (r_ch > 3u) r_ch = 3u;
			if (g_ch > 3u) g_ch = 3u;
			if (b_ch > 3u) b_ch = 3u;
			out = rgb444_from_rgb332_shift(r_ch, g_ch, b_ch);
		} else if (mode == 2u) {
			uint y = 2u * r + 5u * g + b;
			uint r_l = 0, g_l = 0, b_l = 0;
			if (y != 0u) {
				uint y2 = (y * level) / 100u;
				r_l = (r * y2 + y / 2u) / y;
				g_l = (g * y2 + y / 2u) / y;
				b_l = (b * y2 + y / 2u) / y;
				if (r_l > 3u) r_l = 3u;
				if (g_l > 3u) g_l = 3u;
				if (b_l > 3u) b_l = 3u;
			}
			out = rgb444_from_rgb332_shift(r_l, g_l, b_l);
		} else if (mode == 5u) {
			uint r5 = (r4 * level) / 100u;
			uint g5 = (g4 * level) / 100u;
			uint b5 = (b4 * level) / 100u;
			if (r5 > 15u) r5 = 15u;
			if (g5 > 15u) g5 = 15u;
			if (b5 > 15u) b5 = 15u;
			out = (uint16_t)((r5 << 8) | (g5 << 4) | b5);
		} else { /* mode 6 */
			uint y4 = 2u * r4 + 5u * g4 + b4;
			uint r6 = 0, g6 = 0, b6 = 0;
			if (y4 != 0u) {
				uint y4d = (y4 * level) / 100u;
				r6 = (r4 * y4d + y4 / 2u) / y4;
				g6 = (g4 * y4d + y4 / 2u) / y4;
				b6 = (b4 * y4d + y4 / 2u) / y4;
				if (r6 > 15u) r6 = 15u;
				if (g6 > 15u) g6 = 15u;
				if (b6 > 15u) b6 = 15u;
			}
			out = (uint16_t)((r6 << 8) | (g6 << 4) | b6);
		}
		scanline_lut_dim[p] = out;
	}
}

void dvi_scanline_mode_changed(uint mode)
{
	scanline_lut_dim_mode = mode;
	if (mode == 1u || mode == 2u || mode == 5u || mode == 6u) {
		scanline_rebuild_intensity_luts();
	}
}

static void scanline_rebuild_static_luts(void)
{
	/* Off expand + bright RGB332 map: intensity-independent; once at init.
	 * Mode-7 blend is computed inline (no blend_lut BSS). */
	/* Bit-replicate 2->3 for R/G into rrrgggbb; B remains 2-bit (no 3rd bit). */
	for (uint p = 0; p < 64u; p++) {
		uint r = (p >> 4) & 3u;
		uint g = (p >> 2) & 3u;
		uint b = p & 3u;
		/* Off RGB444 = same shifted-RGB332 base as Dim/Luma at level 100. */
		scanline_lut16_off[p] = rgb444_from_rgb332_shift(r, g, b);
		bright_rgb332_lut[p] = (uint8_t)((rgb332_expand2to3[r] << 5) |
			(rgb332_expand2to3[g] << 2) | b);
	}
}

/* Mode 7: 50/30/20 weighted blend of RGB222 indices a (cur) and b (next). */
static inline uint8_t scanline_blend_rgb222(uint8_t a, uint8_t b)
{
	uint r = (((a >> 4) & 3u) * 5u + ((b >> 4) & 3u) * 3u) / 10u;
	uint g = (((a >> 2) & 3u) * 5u + ((b >> 2) & 3u) * 3u) / 10u;
	uint bl = ((a & 3u) * 5u + (b & 3u) * 3u) / 10u;
	return (uint8_t)((r << 4) | (g << 2) | bl);
}

static void scanline_lut_init(void)
{
	/* Full cold init: static tables + flat + intensity LUTs. */
	scanline_rebuild_static_luts();
	scanline_update_flat();
	scanline_rebuild_intensity_luts();
}

static uint clamp_snap_intensity_pct(uint pct)
{
	if (pct > 100u) {
		pct = 100u;
	}
	/* Snap to 10% steps (0,10,...,100). */
	return (pct / 10u) * 10u;
}

void dvi_set_scanline_intensity(uint pct)
{
	scanline_intensity_pct = clamp_snap_intensity_pct(pct);
	scanline_update_flat();
	scanline_rebuild_intensity_luts();
}

void dvi_set_scanline_intensity_live(uint pct)
{
	/* Menu L/R hotspot: pct + Solid flat only. Dim/Luma LUTs deferred. */
	scanline_intensity_pct = clamp_snap_intensity_pct(pct);
	scanline_update_flat();
}

void dvi_rebuild_scanline_intensity_luts(void)
{
	scanline_rebuild_intensity_luts();
}

uint dvi_get_scanline_intensity(void)
{
	return scanline_intensity_pct;
}

/* Stay a RAM function (called from main); __force_inline would pull body into flash TU. */
void __not_in_flash_func(dvi_poll_dim_encode)(uint8_t *scanbuf1)
{
	if (!dim_job_pending) {
		return;
	}

	/* Claim dim TMDS buf BEFORE clearing pending. Blocking claim after clear
	 * deadlocks prefill when free is empty (core1 waits on dim_job_done). */
	uint32_t *buf = NULL;
	if (!queue_try_remove_u32(&dim_job_inst->q_tmds_free, &buf)) {
		return;
	}

	uint32_t mode = dim_job_inst->scanline_mode;
	uint8_t *line = scanbuf1 +
			(uint32_t)dim_line_index * (uint32_t)pixels_in_scanline;
	const uint8_t *pix = line;

	/* Dim: modes 1-7 use RGB444 LUT -> 12bpp TMDS. Mode 0 Off uses RGB332/8bpp
	 * (match bright). Boot logo uses legacy RGB222/6bpp to avoid underrun under
	 * composite load. Status/menu OSD is core1 bright-path only; dim stays bare. */
	uint32_t id = dim_job_id;
	dim_job_pending = 0;

	if (boot_logo_is_active()) {
		/* Logo splash: legacy RGB222/6bpp. Composite + dual RGB332 underruns; grade match N/A. */
		dvi_encode_rgb222_into((const uint32_t *)pix, buf, dim_job_inst->timing->h_active_pixels);
	} else if (mode == 0) {
		/* Off: RGB332 LUT + 8bpp so TMDS matches bright (Off/0% grade). */
		dvi_encode_rgb332_lut_into(pix, buf, dim_job_inst->timing->h_active_pixels, (uint8_t *)encode_line16);
	} else {
		if (mode == 1 || mode == 2 || mode == 5 || mode == 6) {
			/* Never rebuild LUTs mid-active (menu L/R). Stale table for <=1 frame
			 * until vblank dvi_rebuild_scanline_intensity_luts / mode_changed. */
			fill_line16_from_lut(encode_line16, pix, scanline_lut_dim, (uint)pixels_in_scanline);
		} else if (mode == 3 || mode == 4) {
			/* 3=Solid (intensity flat); 4=legacy Grey -> same flat path after migration. */
			fill_line16_const(encode_line16, rgb444_scanline_flat, (uint)pixels_in_scanline);
		} else if (mode == 7) {
			const uint8_t *nbr = dim_pix_next ? dim_pix_next : pix;
			for (uint i = 0; i < (uint)pixels_in_scanline; i++) {
				encode_line16[i] = scanline_lut16_off[scanline_blend_rgb222(pix[i], nbr[i])];
			}
		} else {
			fill_line16_from_lut(encode_line16, pix, scanline_lut16_off, (uint)pixels_in_scanline);
		}
		dvi_tmds_encode_line16(buf, dim_job_inst->timing->h_active_pixels, encode_line16);
	}
	__dmb();
	if (id != dim_job_id) {
		queue_add_blocking_u32(&dim_job_inst->q_tmds_free, &buf);
		return;
	}
	dim_tmdsbuf = buf;
	__dmb();
	dim_job_done = 1;
}

static void dvi_recycle_tmds_buffers(struct dvi_inst *inst)
{
	uint32_t *buf;
	while (queue_try_remove_u32(&inst->q_tmds_valid, &buf)) {
		(void)queue_try_add_u32(&inst->q_tmds_free, &buf);
	}
	if (inst->tmds_buf_release[0]) {
		(void)queue_try_add_u32(&inst->q_tmds_free, &inst->tmds_buf_release[0]);
		inst->tmds_buf_release[0] = NULL;
	}
	if (inst->tmds_buf_release[1]) {
		(void)queue_try_add_u32(&inst->q_tmds_free, &inst->tmds_buf_release[1]);
		inst->tmds_buf_release[1] = NULL;
	}
	dim_job_id++;
	__dmb();
	dim_job_pending = 0;
	dim_job_done = 0;
}


static void __dvi_func(dvi_sms_queue_line)(struct dvi_inst *inst, const uint8_t *pix, const uint8_t *pix_next)
{
	/* Dual-core hybrid: bright RGB332-LUT/8bpp on core1 (logo: legacy RGB222);
	 * dim Off also RGB332/8bpp (logo: RGB222); other dim modes LUT16/12bpp on core0.
	 * FW-update UI: core1-only + vertical_repeat=2 (no dim_job / no core0 starve). */
	uint32_t *bright;

	if (dvi_pause_req == 1) {
		return;
	}

	dim_job_inst = inst;
	dim_pix_next = pix_next;

	bright = NULL;
	while (!queue_try_remove_u32(&inst->q_tmds_free, &bright)) {
		if (dvi_pause_req == 1) {
			return;
		}
		tight_loop_contents();
	}


	/* Claim bright TMDS buf BEFORE signaling core0. Old order set dim_job_pending
	 * first; core0 could steal the last free buf for dim while core1 still needed
	 * bright — permanent deadlock during prefill (no DMA recycle yet). */
	dim_job_done = 0;
	dim_job_id++;
	__dmb();
	dim_job_pending = 1;
	if (boot_logo_is_active()) {
		/* Logo: cheap RGB222/6bpp (matches dim logo path; avoids RGB332 LUT underrun). */
		dvi_encode_rgb222_into((const uint32_t *)pix, bright, inst->timing->h_active_pixels);
	} else {
		/* Bright: RGB332 LUT. OSD already composited as RGB222 into empty_scanline. */
		dvi_encode_rgb332_lut_into(pix, bright, inst->timing->h_active_pixels, encode_line8);
	}
	if (dvi_pause_req == 1) {
		queue_try_add_u32(&inst->q_tmds_free, &bright);
		dim_job_id++;
		__dmb();
		dim_job_pending = 0;
		return;
	}
	while (!queue_try_add_u32(&inst->q_tmds_valid, &bright)) {
		if (dvi_pause_req == 1) {
			queue_try_add_u32(&inst->q_tmds_free, &bright);
			dim_job_id++;
			__dmb();
			dim_job_pending = 0;
			return;
		}
		tight_loop_contents();
	}

	while (!dim_job_done) {
		if (dvi_pause_req == 1) {
			dim_job_id++;
			__dmb();
			dim_job_pending = 0;
			return;
		}
		tight_loop_contents();
	}
    
	if (dvi_pause_req == 1) {
		return;
	}
	while (!queue_try_add_u32(&inst->q_tmds_valid, &dim_tmdsbuf)) {
		if (dvi_pause_req == 1) {
			return;
		}
		tight_loop_contents();
	}
}


void dvi_sms_prefill(struct dvi_inst *inst, uint8_t *fb, uint n_lines)
{
	for (uint y = 0; y < n_lines; y++) {
		const uint8_t *pix = fb + y * (uint)pixels_in_scanline;
		const uint8_t *pix_next = (y + 1u < (uint)sms_pixel_height)
			? fb + (y + 1u) * (uint)pixels_in_scanline
			: NULL;
		{
			/* Logo/OSD: composite into empty_scanline for bright only; dim reads bare FB. */
			const bool logo = boot_logo_is_active()
				&& (uint16_t)y >= (uint16_t)BOOT_LOGO_MARGIN_Y
				&& (uint16_t)y < (uint16_t)(BOOT_LOGO_MARGIN_Y + BOOT_LOGO_PNG_MAX_H);
			const bool osd = status_osd_is_active()
				&& (uint16_t)y >= (uint16_t)STATUS_OSD_Y
				&& (uint16_t)y < (uint16_t)(STATUS_OSD_Y + BOOT_LOGO_BADGE_H);
			if (logo || osd) {
				memcpy(empty_scanline, pix, pixels_in_scanline);
				if (logo) {
					boot_logo_composite_scanline(empty_scanline, (uint16_t)y, sms_pixel_width);
				}
				if (osd) {
					status_osd_composite_scanline(empty_scanline, (uint16_t)y, sms_pixel_width);
				}
				pix = empty_scanline;
			}
		}
		dim_line_index = y;
		dvi_sms_queue_line(inst, pix, pix_next);
	}
}
/*
// Ugh copy/paste but it lets us garbage collect the TMDS stuff that is not being used from .scratch_x
void __dvi_func(dvi_scanbuf_main_12bpp_noqueue_gg)(struct dvi_inst *inst, uint16_t *scanbuf1, uint16_t *scanbuf2, uint32_t dma_chan_fb1, uint32_t dma_chan_fb2) 
{
	uint16_t y = 0;
	uint16_t * curr_framebuffer;

	bool frame_tail = false;
    uint16_t t1,t2,t3,t4;
    uint16_t buf;
    
    uint16_t h_pixels = inst->timing->h_active_pixels / DVI_SYMBOLS_PER_WORD;

    //DVI_VERTICAL_REPEAT set to 3 so triple line scaling!!!
    uint16_t v_lines = inst->timing->v_active_lines / inst->vertical_repeat; //DVI_VERTICAL_REPEAT; 

    uint16_t output_width = gg_pixel_width * 2;

    uint16_t header_scanlines = ((v_lines - gg_pixel_height) / 2);
    uint16_t pixels_border = (h_pixels - output_width) / 2;

    uint16_t footer_lines_start = header_scanlines + gg_pixel_height + 1;

    uint16_t y_base_offset =(gg_v_lines_to_skip * pixels_in_scanline) + gg_pixel_x_offset_dvi + (pixels_in_scanline - gg_pixel_width) * 0.5;

    //wait for a vblank to start with, should be good after this, right??
    while(dma_channel_is_busy(dma_chan_fb1) || dma_channel_is_busy(dma_chan_fb2)){tight_loop_contents();};

    if(dma_channel_is_busy(dma_chan_fb1)) curr_framebuffer = scanbuf2;
    else curr_framebuffer = scanbuf1;

    uint32_t scanbuf_pointer = y_base_offset;

	while (1) {
        

        if(y > header_scanlines && y < footer_lines_start) {

            static uint32_t c = 0;

            for(c = 0; c < pixels_border; c++) 
            {
                empty_scanline[c] = 0;
            }

            //repeats each pixel twice. this gets doubled again by libdvi for total 4x horizontal scaling
            for(c = pixels_border; c < pixels_border + output_width; c+=2) 
			{
                empty_scanline[c] = curr_framebuffer[scanbuf_pointer];
                empty_scanline[c+1] = curr_framebuffer[scanbuf_pointer];

                scanbuf_pointer++;
			}
            for(c = pixels_border + output_width; c < h_pixels-1; c++)
            {
                empty_scanline[c] = 0;
            }
            
	    
            //scanbuf_pointer = y_base_offset + ((y>>1) * pixels_in_scanline);
            scanbuf_pointer = y_base_offset + ((y-header_scanlines) * pixels_in_scanline);
            
            frame_tail = false;
		}
		else {
			if(!frame_tail)
			{
				for(uint32_t c = 0; c < h_pixels; c++) {
					empty_scanline[c] = 0;
				}
				frame_tail = true;
			}
		}

		_dvi_prepare_scanline_12bpp(inst, (uint32_t *) &empty_scanline[0]);

		++y;
		if (y == v_lines) 
        {
            //not in gg mode anymore, return so we can switch to sms
            if(!last_gg) return;

			y = 0;
            scanbuf_pointer = y_base_offset;
			frame_tail = false;
            
            if(dma_channel_is_busy(dma_chan_fb1)) curr_framebuffer = scanbuf2;
            else curr_framebuffer = scanbuf1;
		}
    }
    __builtin_unreachable();
}
*/
// FB: 320x240 RGB222 bytes; 16bpp uses encode_line16 scratch (full uint16 FB OOM).
void __dvi_func(dvi_scanbuf_main_12bpp_noqueue_sms)(struct dvi_inst *inst, uint8_t *scanbuf1)
{
	uint16_t y = 3; /* dvi_sms_prefill already queued lines 0..2 */
	uint8_t *curr_framebuffer = scanbuf1;
	uint8_t hpd_lost = 0;
	const uint16_t src_lines = sms_pixel_height;

	while (1) {
		/* Pause as soon as core0 asks -- do not wait for y==0 if we were blocked mid-frame. */
		if (dvi_pause_req == 1) {
			printf("dvi: pause ack stop (req 1->2)\n");
			dvi_stop(inst);
			dvi_recycle_tmds_buffers(inst);
			__dmb();
			dvi_pause_req = 2;
			__dmb();
			while (dvi_pause_req != 3) {
				tight_loop_contents();
			}
			printf("dvi: pause resume (req 3) prefill+start\n");
			dvi_sms_prefill(inst, curr_framebuffer, 3);
			dvi_start(inst);
			__dmb();
			dvi_pause_req = 0;
			__dmb();
			printf("dvi: pause clear (req=0)\n");
			y = 3;
			continue;
		}

		uint8_t *line = curr_framebuffer +
			(uint32_t)y * (uint32_t)pixels_in_scanline;
		const uint8_t *pix = line;
		const uint8_t *pix_next = ((uint32_t)y + 1u < (uint32_t)src_lines)
			? curr_framebuffer + ((uint32_t)y + 1u) * (uint32_t)pixels_in_scanline
			: NULL;
		{
			/* Logo/OSD: composite into empty_scanline for bright only; dim reads bare FB. */
			const bool logo = boot_logo_is_active()
				&& y >= (uint16_t)BOOT_LOGO_MARGIN_Y
				&& y < (uint16_t)(BOOT_LOGO_MARGIN_Y + BOOT_LOGO_PNG_MAX_H);
			const bool osd = status_osd_is_active()
				&& y >= (uint16_t)STATUS_OSD_Y
				&& y < (uint16_t)(STATUS_OSD_Y + BOOT_LOGO_BADGE_H);
			if (logo || osd) {
				memcpy(empty_scanline, line, pixels_in_scanline);
				if (logo) {
					boot_logo_composite_scanline(empty_scanline, y, sms_pixel_width);
				}
				if (osd) {
					status_osd_composite_scanline(empty_scanline, y, sms_pixel_width);
				}
				pix = empty_scanline;
			}
		}

		dim_line_index = y;
		dvi_sms_queue_line(inst, pix, pix_next);

		++y;
		if (y == src_lines) {
			y = 0;
			if (gpio_get(HPD_PIN)) {
				hpd_lost = 0;
			} else if (++hpd_lost >= 3) {
				return;
			}
		}
	}
}

static void __dvi_func(dvi_dma_irq_handler)(struct dvi_inst *inst) {
    // Every fourth interrupt marks the start of the horizontal active region. We
    // now have until the end of this region to generate DMA blocklist for next
    // scanline.
    dvi_timing_state_advance(inst->timing, &inst->timing_state);

    // Make sure all three channels have definitely loaded their last block
    // (should be within a few cycles of one another)
    for (int i = 0; i < N_TMDS_LANES; ++i) {
        while (dma_debug_hw->ch[inst->dma_cfg[i].chan_data].dbg_tcr != inst->timing->h_active_pixels / DVI_SYMBOLS_PER_WORD) {
            tight_loop_contents();
        }
    }

    if (inst->tmds_buf_release[1] && !queue_try_add_u32(&inst->q_tmds_free, &inst->tmds_buf_release[1])) {
        panic("TMDS free queue full in IRQ!");
    }
    inst->tmds_buf_release[1] = inst->tmds_buf_release[0];
    inst->tmds_buf_release[0] = NULL;

    uint32_t *tmdsbuf = NULL;
    while (inst->late_scanline_ctr > 0 && queue_try_remove_u32(&inst->q_tmds_valid, &tmdsbuf)) {
        // If we displayed this buffer then it would be in the wrong vertical
        // position on-screen. Just pass it back.
        queue_add_blocking_u32(&inst->q_tmds_free, &tmdsbuf);
        --inst->late_scanline_ctr;
    }

    struct dvi_scanline_dma_list *dma_list_selected = &inst->dma_list_vblank_nosync;
    switch (inst->timing_state.v_state) {
        case DVI_STATE_ACTIVE:
        {
            bool is_blank_line = false;
            if ((int)(inst->timing_state.v_ctr) < inst->blank_settings.top ||
                inst->timing_state.v_ctr >= (inst->timing->v_active_lines - inst->blank_settings.bottom)) {
                // Is a Blank Line
                is_blank_line = true;
            } else {
                if (queue_try_peek_u32(&inst->q_tmds_valid, &tmdsbuf)) {
                    if (inst->timing_state.v_ctr % inst->vertical_repeat == inst->vertical_repeat - 1) {
                        queue_remove_blocking_u32(&inst->q_tmds_valid, &tmdsbuf);
                        inst->tmds_buf_release[0] = tmdsbuf;
                    }
                } else {
                    // No valid scanline was ready (solid underrun colour; default red, see dvi_set_underrun_rgb)
                    tmdsbuf = NULL;
                    if (inst->timing_state.v_ctr % inst->vertical_repeat == inst->vertical_repeat - 1) {
                        ++inst->late_scanline_ctr;
                    }
                }
            }

            if (is_blank_line) {
                dma_list_selected = &inst->dma_list_active_blank;
            } else if (tmdsbuf) {
                dvi_update_scanline_data_dma(inst->timing, tmdsbuf, &inst->dma_list_active, inst->data_island_is_enabled);
                dma_list_selected =  &inst->dma_list_active;
            } else {
                dma_list_selected = &inst->dma_list_error;
            }

            if (inst->scanline_callback && inst->timing_state.v_ctr % inst->vertical_repeat == inst->vertical_repeat - 1) {
                inst->scanline_callback(inst->timing_state.v_ctr / inst->vertical_repeat);
            }
        }
        break;

        case DVI_STATE_SYNC:
            dma_list_selected = &inst->dma_list_vblank_sync;
            if (inst->timing_state.v_ctr == 0) {
                ++inst->dvi_frame_count;
            }
            break;
        default: break;
    }
    _dvi_load_dma_op(inst->dma_cfg, dma_list_selected);

    if (inst->data_island_is_enabled) {
        dvi_update_data_packet(inst);
    }
}

static void __dvi_func(dvi_dma0_irq)() {
    struct dvi_inst *inst = dma_irq_privdata[0];
    dma_hw->ints0 = 1u << inst->dma_cfg[TMDS_SYNC_LANE].chan_data;
    dvi_dma_irq_handler(inst);
}

static void __dvi_func(dvi_dma1_irq)() {
    struct dvi_inst *inst = dma_irq_privdata[1];
    dma_hw->ints1 = 1u << inst->dma_cfg[TMDS_SYNC_LANE].chan_data;
    dvi_dma_irq_handler(inst);
}

// DVI Data island related
void dvi_audio_init(struct dvi_inst *inst) {
    inst->data_island_is_enabled = false;
    inst->scanline_mode = 0;
    inst->audio_freq = 0;
    inst->samples_per_frame = 0;
    inst->samples_per_line24 = 0;
    inst->audio_sample_pos = 0;
    inst->audio_frame_count = 0;
}

void dvi_enable_data_island(struct dvi_inst *inst) {
    inst->data_island_is_enabled  = true;

    dvi_setup_scanline_for_vblank_with_audio(inst->timing, inst->dma_cfg, true, &inst->dma_list_vblank_sync);
    dvi_setup_scanline_for_vblank_with_audio(inst->timing, inst->dma_cfg, false, &inst->dma_list_vblank_nosync);
    dvi_setup_scanline_for_active_with_audio(inst->timing, inst->dma_cfg, (void*)SRAM_BASE, &inst->dma_list_active, 0);
    dvi_setup_scanline_for_active_with_audio(inst->timing, inst->dma_cfg, NULL, &inst->dma_list_error, 0);
    dvi_setup_scanline_for_active_with_audio(inst->timing, inst->dma_cfg, NULL, &inst->dma_list_active_blank, 1);
    dvi_setup_scanline_for_active_with_audio(inst->timing, inst->dma_cfg, NULL, &inst->dma_list_scanline, 2);

    // Setup internal Data Packet streams
    dvi_update_data_island_ptr(&inst->dma_list_vblank_sync,   &inst->next_data_stream);
    dvi_update_data_island_ptr(&inst->dma_list_vblank_nosync, &inst->next_data_stream);
    dvi_update_data_island_ptr(&inst->dma_list_active,        &inst->next_data_stream);
    dvi_update_data_island_ptr(&inst->dma_list_error,         &inst->next_data_stream);
    dvi_update_data_island_ptr(&inst->dma_list_active_blank,  &inst->next_data_stream);
    dvi_update_data_island_ptr(&inst->dma_list_scanline,      &inst->next_data_stream);
}

void dvi_update_data_island_ptr(struct dvi_scanline_dma_list *dma_list, data_island_stream_t *stream) {
    for (int i = 0; i < N_TMDS_LANES; ++i) {
        dma_cb_t *cblist = dvi_lane_from_list(dma_list, i);
        uint32_t *src = stream->data[i];

        if (i == TMDS_SYNC_LANE) {
            cblist[1].read_addr = src;
        } else {
            cblist[2].read_addr = src;
        }
    }
}

void dvi_audio_sample_buffer_set(struct dvi_inst *inst, audio_sample_t *buffer, int size) {
    audio_ring_set(&inst->audio_ring, buffer, size);
}

// video_freq: video sampling frequency
// audio_freq: audio sampling frequency
// CTS: Cycle Time Stamp
// N: HDMI Constant
// 128 * audio_freq = video_freq * N / CTS
// e.g.: video_freq = 23495525, audio_freq = 44100 , CTS = 28000, N = 6727
void dvi_set_audio_freq(struct dvi_inst *inst, int audio_freq, int cts, int n) {
    inst->audio_freq = audio_freq;
    set_audio_clock_regeneration(&inst->audio_clock_regeneration, cts, n);
    set_audio_info_frame(&inst->audio_info_frame, audio_freq);
    uint pixelClock =   dvi_timing_get_pixel_clock(inst->timing);
    uint64_t nPixPerFrame = dvi_timing_get_pixels_per_frame(inst->timing);
    uint64_t nPixPerLine =  dvi_timing_get_pixels_per_line(inst->timing);
    inst->samples_per_frame  = (uint64_t)(audio_freq) * nPixPerFrame / pixelClock;
    uint64_t t = audio_freq * nPixPerLine * (uint64_t)0x1000000;
    inst->samples_per_line24 = t / pixelClock;
    dvi_enable_data_island(inst);
}


void dvi_set_spd_info_frame(struct dvi_inst *inst, const char *vendor, const char *product, uint8_t sdi) {
    set_SPD_info_frame(&inst->spd_info_frame, vendor, product, sdi);
}

void dvi_wait_for_valid_line(struct dvi_inst *inst) {
    uint32_t *tmdsbuf = NULL;
    queue_peek_blocking_u32(&inst->q_colour_valid, &tmdsbuf);
}

bool __dvi_func(dvi_update_data_packet_)(struct dvi_inst *inst, data_packet_t *packet) {
    if (inst->samples_per_frame == 0) {
        return false;
    }

    inst->audio_sample_pos += inst->samples_per_line24;
    if (inst->timing_state.v_state == DVI_STATE_FRONT_PORCH) {
        if (inst->timing_state.v_ctr == 0) {
            if (inst->dvi_frame_count & 1) {
                *packet = inst->avi_info_frame;
            } else {
                *packet = inst->audio_info_frame;
            }
            return true;
        } else if (inst->timing_state.v_ctr == 1) {
            *packet = inst->audio_clock_regeneration;
            return true;
        } else if (inst->timing_state.v_ctr == 2) {
            /* SPD on a spare front-porch line -- does not displace AVI/audio/ACR. */
            *packet = inst->spd_info_frame;
            return true;
        }
    }
    const int sample_pos_24 = inst->audio_sample_pos >> 24;
    const int n = MIN(4, sample_pos_24);
    if (n)
    {
        inst->audio_sample_pos -= (n << 24);
        inst->audio_frame_count = set_audio_sample(packet, &inst->audio_ring, n, inst->audio_frame_count);
        return true;
    }

    return false;
}
