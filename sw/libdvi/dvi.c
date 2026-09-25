#include <stdlib.h>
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
static uint8_t dim_scanline[320] __attribute__((aligned(4)));
/* Line scratch only (full 16-bit FB overflows RAM). */
static uint16_t encode_line16[320] __attribute__((aligned(4)));
static uint8_t scanline_lut[64];
static uint8_t scanline_lut_luma[64];
/* Modes 5/6: RGB222 -> dimmed RGB444 in low 12 bits (DVI_12BPP_*). */
static uint16_t scanline_lut16[64];
static uint16_t scanline_lut16_luma[64];
/* Mode 7: RGB222 50/30/20 blend of (a,b,black); blend_lut[a][b]. */
static uint8_t blend_lut[64][64];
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
	/* Bright line: stock RGB222 8bpp (leftshift double, n_pix = pixwidth/4). */
	uint words_per_channel = pixwidth / DVI_SYMBOLS_PER_WORD;
	uint n_pix = pixwidth / 4u;
	tmds_encode_data_channel_8bpp(scanbuf, tmdsbuf + 0 * words_per_channel, n_pix, DVI_6BPP_BLUE_MSB,  DVI_6BPP_BLUE_LSB );
	tmds_encode_data_channel_8bpp(scanbuf, tmdsbuf + 1 * words_per_channel, n_pix, DVI_6BPP_GREEN_MSB, DVI_6BPP_GREEN_LSB);
	tmds_encode_data_channel_8bpp(scanbuf, tmdsbuf + 2 * words_per_channel, n_pix, DVI_6BPP_RED_MSB,   DVI_6BPP_RED_LSB  );
}

static void __dvi_func(dvi_tmds_encode_line16)(uint32_t *tmdsbuf, uint pixwidth, uint rgb444)
{
	/* encode_line16 already filled; rgb444 uses DVI_12BPP_*, else RGB222 in low bits + DVI_6BPP_*. */
	uint words_per_channel = pixwidth / DVI_SYMBOLS_PER_WORD;
	uint n_pix = pixwidth / 2u;
	const uint32_t *pixbuf = (const uint32_t *)encode_line16;
	if (rgb444) {
		tmds_encode_data_channel_16bpp(pixbuf, tmdsbuf + 0 * words_per_channel, n_pix, DVI_12BPP_BLUE_MSB,  DVI_12BPP_BLUE_LSB );
		tmds_encode_data_channel_16bpp(pixbuf, tmdsbuf + 1 * words_per_channel, n_pix, DVI_12BPP_GREEN_MSB, DVI_12BPP_GREEN_LSB);
		tmds_encode_data_channel_16bpp(pixbuf, tmdsbuf + 2 * words_per_channel, n_pix, DVI_12BPP_RED_MSB,   DVI_12BPP_RED_LSB  );
	} else {
		tmds_encode_data_channel_16bpp(pixbuf, tmdsbuf + 0 * words_per_channel, n_pix, DVI_6BPP_BLUE_MSB,  DVI_6BPP_BLUE_LSB );
		tmds_encode_data_channel_16bpp(pixbuf, tmdsbuf + 1 * words_per_channel, n_pix, DVI_6BPP_GREEN_MSB, DVI_6BPP_GREEN_LSB);
		tmds_encode_data_channel_16bpp(pixbuf, tmdsbuf + 2 * words_per_channel, n_pix, DVI_6BPP_RED_MSB,   DVI_6BPP_RED_LSB  );
	}
}

static void __dvi_func(dvi_encode_rgb222_dim16_into)(const uint32_t *scanbuf, uint32_t *tmdsbuf, uint pixwidth)
{
	/* Modes 0-4: zero-extend RGB222 bytes into encode_line16, encode with 6BPP masks. */
	const uint8_t *src = (const uint8_t *)scanbuf;
	for (uint i = 0; i < 320u; i++) {
		encode_line16[i] = (uint16_t)src[i];
	}
	dvi_tmds_encode_line16(tmdsbuf, pixwidth, 0);
}

static uint32_t *__dvi_func(dvi_encode_rgb222_line)(struct dvi_inst *inst, const uint32_t *scanbuf)
{
	uint32_t *tmdsbuf = NULL;
	queue_remove_blocking_u32(&inst->q_tmds_free, &tmdsbuf);
	dvi_encode_rgb222_into(scanbuf, tmdsbuf, inst->timing->h_active_pixels);
	return tmdsbuf;
}

static uint32_t *__dvi_func(dvi_encode_rgb222_dim16_line)(struct dvi_inst *inst, const uint32_t *scanbuf)
{
	uint32_t *tmdsbuf = NULL;
	queue_remove_blocking_u32(&inst->q_tmds_free, &tmdsbuf);
	dvi_encode_rgb222_dim16_into(scanbuf, tmdsbuf, inst->timing->h_active_pixels);
	return tmdsbuf;
}

static uint32_t *__dvi_func(dvi_encode_prepared_line16)(struct dvi_inst *inst, uint rgb444)
{
	uint32_t *tmdsbuf = NULL;
	queue_remove_blocking_u32(&inst->q_tmds_free, &tmdsbuf);
	dvi_tmds_encode_line16(tmdsbuf, inst->timing->h_active_pixels, rgb444);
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





static void scanline_lut_init(void)
{
	for (uint p = 0; p < 64u; p++) {
		uint r = (p >> 4) & 3u;
		uint g = (p >> 2) & 3u;
		uint b = p & 3u;

		/* Mode 1: per-channel ~70% (1 collapses to 0). */
		uint r_ch = (r * 7u) / 10u;
		uint g_ch = (g * 7u) / 10u;
		uint b_ch = (b * 7u) / 10u;
		scanline_lut[p] = (uint8_t)((r_ch << 4) | (g_ch << 2) | b_ch);

		/* Mode 2: ~70% luma, then scale RGB to keep ratios (green-weighted). */
		uint y = 2u * r + 5u * g + b; /* 0..24 */
		uint r_l = 0, g_l = 0, b_l = 0;
		if (y != 0u) {
			uint y2 = (y * 7u) / 10u;
			r_l = (r * y2 + y / 2u) / y;
			g_l = (g * y2 + y / 2u) / y;
			b_l = (b * y2 + y / 2u) / y;
			if (r_l > 3u) r_l = 3u;
			if (g_l > 3u) g_l = 3u;
			if (b_l > 3u) b_l = 3u;
		}
		scanline_lut_luma[p] = (uint8_t)((r_l << 4) | (g_l << 2) | b_l);

		/* Modes 5/6: expand RGB222 -> RGB444 (*5), dim in 4-bit space, pack 12bpp. */
		uint r4 = r * 5u;
		uint g4 = g * 5u;
		uint b4 = b * 5u;

		uint r5 = (r4 * 7u) / 10u;
		uint g5 = (g4 * 7u) / 10u;
		uint b5 = (b4 * 7u) / 10u;
		scanline_lut16[p] = (uint16_t)((r5 << 8) | (g5 << 4) | b5);

		uint y4 = 2u * r4 + 5u * g4 + b4; /* 0..120 */
		uint r6 = 0, g6 = 0, b6 = 0;
		if (y4 != 0u) {
			uint y4d = (y4 * 7u) / 10u;
			r6 = (r4 * y4d + y4 / 2u) / y4;
			g6 = (g4 * y4d + y4 / 2u) / y4;
			b6 = (b4 * y4d + y4 / 2u) / y4;
			if (r6 > 15u) r6 = 15u;
			if (g6 > 15u) g6 = 15u;
			if (b6 > 15u) b6 = 15u;
		}
		scanline_lut16_luma[p] = (uint16_t)((r6 << 8) | (g6 << 4) | b6);
	}

	/* Mode 7: precompute RGB222 50/30/20 blend of (a,b) toward black. */
	for (uint a = 0; a < 64u; a++) {
		for (uint b = 0; b < 64u; b++) {
			uint r = (((a >> 4) & 3u) * 5u + ((b >> 4) & 3u) * 3u) / 10u;
			uint g = (((a >> 2) & 3u) * 5u + ((b >> 2) & 3u) * 3u) / 10u;
			uint bl = ((a & 3u) * 5u + (b & 3u) * 3u) / 10u;
			blend_lut[a][b] = (uint8_t)((r << 4) | (g << 2) | bl);
		}
	}
}

void inline __dvi_func(dvi_poll_dim_encode)(uint8_t *scanbuf1)
{
	if (!dim_job_pending) {
		return;
	}


	uint32_t mode = dim_job_inst->scanline_mode;

	uint8_t *curr_framebuffer = scanbuf1;

    uint8_t *line = curr_framebuffer +
			(uint32_t)dim_line_index * (uint32_t)pixels_in_scanline;
    const uint8_t *pix = line;

	uint use_12bpp = 0;
	uint use_prepared6 = 0;
	if (boot_logo_is_active()) {
		memcpy(dim_scanline, pix, pixels_in_scanline);
	} else if (mode == 1) {
		for (uint i = 0; i < (uint)pixels_in_scanline; i++) {
			dim_scanline[i] = scanline_lut[pix[i] & 0x3fu];
		}
	} else if (mode == 2) {
		for (uint i = 0; i < (uint)pixels_in_scanline; i++) {
			dim_scanline[i] = scanline_lut_luma[pix[i] & 0x3fu];
		}
	} else if (mode == 3) {
		memset(dim_scanline, 0x00, pixels_in_scanline);
	} else if (mode == 4) {
		memset(dim_scanline, 0x15, pixels_in_scanline);
	} else if (mode == 5) {
		/* 16-bit linear ~70% dim LUT -> encode_line16 (RGB444). */
		for (uint i = 0; i < (uint)pixels_in_scanline; i++) {
			encode_line16[i] = scanline_lut16[pix[i] & 0x3fu];
		}
		use_12bpp = 1;
	} else if (mode == 6) {
		/* 16-bit luma ~70% dim LUT -> encode_line16 (RGB444). */
		for (uint i = 0; i < (uint)pixels_in_scanline; i++) {
			encode_line16[i] = scanline_lut16_luma[pix[i] & 0x3fu];
		}
		use_12bpp = 1;
	} else if (mode == 7) {
		/* Blend fused into encode_line16; skip dim OSD like modes 5/6. */
		const uint8_t *nbr = dim_pix_next ? dim_pix_next : pix;
		for (uint i = 0; i < (uint)pixels_in_scanline; i++) {
			encode_line16[i] = blend_lut[pix[i] & 0x3fu][nbr[i] & 0x3fu];
		}
		use_prepared6 = 1;
	} else {
		memcpy(dim_scanline, pix, pixels_in_scanline);
	}

	/* Dim OSD: stamp 8bpp dims only. Modes 5/6/7 already spend the line on
	 * LUT/prepared-line16 prep + encode; the RGB222->RGB444 badge convert
	 * tipped TMDS underrun (solid red). Bright-path stamp still shows the badge. */
	if (status_osd_is_active() && !use_12bpp && !use_prepared6) {
		status_osd_composite_scanline(dim_scanline, (uint16_t)dim_line_index,
			(uint16_t)pixels_in_scanline);
	}

	uint32_t id = dim_job_id;
	dim_job_pending = 0;
	static uint32_t *buf;
	if (use_12bpp) {
		buf = dvi_encode_prepared_line16(dim_job_inst, 1);
	} else if (use_prepared6) {
		buf = dvi_encode_prepared_line16(dim_job_inst, 0);
	} else {
		buf = dvi_encode_rgb222_dim16_line(dim_job_inst, (const uint32_t *)dim_scanline);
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


static void inline __dvi_func(dvi_sms_queue_line)(struct dvi_inst *inst, const uint8_t *pix, const uint8_t *pix_next)
{
	/* Dual-core hybrid retest: bright 8bpp on core1, dim 16bpp on core0 when
	 * scanlines on; handoff wait capped at ~40us (~1 HDMI line). */
	uint32_t *bright;
	uint32_t *tmdsbuf;
	uint32_t mode = inst->scanline_mode;

	if (dvi_pause_req == 1) {
		return;
	}

	dim_job_inst = inst;
	dim_pix_next = pix_next;
	dim_job_done = 0;
	dim_job_id++;
	__dmb();
	dim_job_pending = 1;

	bright = NULL;
	while (!queue_try_remove_u32(&inst->q_tmds_free, &bright)) {
		if (dvi_pause_req == 1) {
			dim_job_id++;
			__dmb();
			dim_job_pending = 0;
			return;
		}
		tight_loop_contents();
	}
	dvi_encode_rgb222_into((const uint32_t *)pix, bright, inst->timing->h_active_pixels);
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

	uint32_t t0 = time_us_32();
	while (!dim_job_done) {
		if (dvi_pause_req == 1) {
			dim_job_id++;
			__dmb();
			dim_job_pending = 0;
			return;
		}
		/* ~1 HDMI line @480p; 250us was ~8 lines and digs a deep underrun hole */
		/*if ((uint32_t)(time_us_32() - t0) > 50u) 
        {
			dim_job_id++;
			__dmb();
			dim_job_pending = 0;
			tmdsbuf = NULL;
			while (!queue_try_remove_u32(&inst->q_tmds_free, &tmdsbuf)) {
				if (dvi_pause_req == 1) {
					return;
				}
				tight_loop_contents();
			}
			//if (mode == 0) {
			//	dvi_encode_rgb222_into((const uint32_t *)dim_scanline, tmdsbuf, inst->timing->h_active_pixels);
			//} else {
			//	dvi_encode_rgb222_dim16_into((const uint32_t *)dim_scanline, tmdsbuf, inst->timing->h_active_pixels);
			//}
			//dim_tmdsbuf = tmdsbuf;
			break;
		}*/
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
		if (boot_logo_is_active() || status_osd_is_active()) {
			memcpy(empty_scanline, pix, pixels_in_scanline);
			if (boot_logo_is_active()) {
				boot_logo_composite_scanline(empty_scanline, (uint16_t)y, sms_pixel_width);
			}
			if (status_osd_is_active()) {
				status_osd_composite_scanline(empty_scanline, (uint16_t)y, sms_pixel_width);
			}
			pix = empty_scanline;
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
		/* Pause as soon as core0 asks — do not wait for y==0 if we were blocked mid-frame. */
		if (dvi_pause_req == 1) {
			dvi_stop(inst);
			dvi_recycle_tmds_buffers(inst);
			__dmb();
			dvi_pause_req = 2;
			__dmb();
			while (dvi_pause_req != 3) {
				tight_loop_contents();
			}
			dvi_sms_prefill(inst, curr_framebuffer, 3);
			dvi_start(inst);
			__dmb();
			dvi_pause_req = 0;
			__dmb();
			y = 3;
			continue;
		}

		uint8_t *line = curr_framebuffer +
			(uint32_t)y * (uint32_t)pixels_in_scanline;
		const uint8_t *pix = line;
		const uint8_t *pix_next = ((uint32_t)y + 1u < (uint32_t)src_lines)
			? curr_framebuffer + ((uint32_t)y + 1u) * (uint32_t)pixels_in_scanline
			: NULL;
		if (boot_logo_is_active() || status_osd_is_active()) {
			memcpy(empty_scanline, line, pixels_in_scanline);
			if (boot_logo_is_active()) {
				boot_logo_composite_scanline(empty_scanline, y, sms_pixel_width);
			}
			if (status_osd_is_active()) {
				status_osd_composite_scanline(empty_scanline, y, sms_pixel_width);
			}
			pix = empty_scanline;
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
                    // No valid scanline was ready (generates solid red scanline)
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
            /* SPD on a spare front-porch line — does not displace AVI/audio/ACR. */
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
