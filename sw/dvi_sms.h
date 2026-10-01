#ifndef DVI_SMS_H
#define DVI_SMS_H

/* SMS scanline encode and the HDMI SPD packet. Kept outside libdvi so
 * dvi.c / dvi.h can be updated from the DVI library without a merge. */

#include "libdvi/dvi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 320x240 RGB222, one byte per pixel. */
void dvi_scanbuf_main_12bpp_noqueue_sms(struct dvi_inst *inst, uint8_t *scanbuf1);
void dvi_sms_prefill(struct dvi_inst *inst, uint8_t *fb, uint n_lines);

/* dvi_start plus a timing rewind. Needed after stop (pause or HPD). */
void dvi_sms_start(struct dvi_inst *inst);

/* Core 0 dim-line encode. One call per main-loop iteration. */
void dvi_poll_dim_encode(uint8_t *scanbuf1);

/* After FatFS underrun storm: pause/recycle/clear late/prefill/resume. */
bool dvi_sms_recover_after_flash(struct dvi_inst *inst, uint8_t *fb);


/* 0=run, 1=core0 wants pause, 2=core1 stopped, 3=core0 finished save */
extern volatile uint32_t dvi_pause_req;

void dvi_scanline_mode_changed(uint mode);

/* Boot: store mode and rebuild the dim LUT now. */
void dvi_set_scanline(struct dvi_inst *inst, uint32_t mode);
/* Menu hotspot: store mode only. Dim LUT rebuild waits for vblank. */
void dvi_set_scanline_live(struct dvi_inst *inst, uint32_t mode);
uint32_t dvi_get_scanline_mode(void);

/* Effect strength 0..100 in 10% steps (100=darkest, 0=none). Default 50. */
void dvi_set_scanline_intensity(uint pct);
void dvi_set_scanline_intensity_live(uint pct);
void dvi_rebuild_scanline_intensity_luts(void);
uint dvi_get_scanline_intensity(void);

/* SPD vendor<=8, product<=16; sdi e.g. 0x08 = game console.
 * Queued on front-porch line 2 by dvi_sms_extra_data_packet. */
void dvi_set_spd_info_frame(struct dvi_inst *inst, const char *vendor, const char *product, uint8_t sdi);

/* Late-scanline colour. Non-zero = full, zero = black per channel.
 * Default is red. dma_list_error points at the words this rewrites. */
void dvi_set_underrun_rgb(uint8_t r, uint8_t g, uint8_t b);

/* Dump underrun OSD: precomputed Saving... TMDS strips on red.
 * Armed while screenshot FatFS runs so late lines still show text over red.
 * dvi_sms_underrun_osd_tmds() is IRQ-safe (RAM); NULL => solid empty_scanline_tmds. */
void dvi_sms_underrun_osd_arm(void);
void dvi_sms_underrun_osd_disarm(void);
const uint32_t *dvi_sms_underrun_osd_tmds(uint v_ctr);

bool dvi_sms_extra_data_packet(struct dvi_inst *inst, data_packet_t *packet);

#ifdef __cplusplus
}
#endif

#endif
