#ifndef CONSOLE_MD
#error "md_capture.c is only built for the Mega Drive targets"
#endif

#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/stdio_uart.h"
#include "pico/multicore.h"
#include "hardware/uart.h"
#include "hardware/clocks.h"
#include "hardware/vreg.h"
#include "hardware/pio.h"
#include "hardware/dma.h"
#include "hardware/pwm.h"
#include "hardware/gpio.h"

#include "libdvi/dvi.h"
#include "libdvi/dvi_serialiser.h"
#include "libdvi/dvi_timing.h"
#include "main.h"
#include "boot_logo.h"
#include "osd_menu.h"
#include "md_bt.h"

#include "vsync_detector_md.pio.h"
#include "pio_8bit_color_read.pio.h"

/* rgb-capture-test / SpotPear. SMS pin constants in main.c stay as they are. */
static const uint SYNC_IN_PIN = 34;
static const uint CSYNC_THRESH_PWM_PIN = 22;
static const uint FLASH_THRESH_PWM_PIN_1 = 32;
static const uint FLASH_THRESH_PWM_PIN_2 = 33;
static const uint FLASH_THRESH_PWM_PIN_3 = 46;
#define FLASH_ADC_NUM_THRESH 3

static const uint RED_ADC_IN_PIN = 23;
static const uint NTSC_PAL_PIN = 36;
static const uint PAUSE_PIN = 35;
static const uint SWITCH_R_PIN = 9;
static const uint ADC_CLK_PIN = 47;
static const uint MD_LED_PIN = 20;

#define VDP_NTSC_MODE 1
#define VDP_PAL_MODE 0

#define dvi_d2_pins_base 12
#define dvi_d1_pins_base 16
#define dvi_d0_pins_base 18
#define dvi_clk_pins_base 14
#define dvi_pio pio1
#define dvi_tmds_sm_0 1
#define dvi_tmds_sm_1 2
#define dvi_tmds_sm_2 3

#define DVI_TIMING dvi_timing_640x480p_60hz
#define DVI_DMA_IRQ DMA_IRQ_0
#define DVI_AUDIO_CTS 28000
#define DVI_AUDIO_BUFFER_SIZE 256
#define AUDIO_SAMPLE_RATE 44100

extern struct dvi_inst dvi0;

/* main.c: GPIO44 (ADC input 4) -> DMA ring -> 1 ms copy into dvi0.audio_ring.
 * Right is mirrored until AUDIO_RIGHT_PIN_VALID. */
void config_audio(void);

static struct dvi_serialiser_cfg md_dvi_conf = {
	.pio = dvi_pio,
	.sm_tmds = {dvi_tmds_sm_0, dvi_tmds_sm_1, dvi_tmds_sm_2},
	.pins_tmds = {dvi_d0_pins_base, dvi_d1_pins_base, dvi_d2_pins_base},
	.pins_clk = dvi_clk_pins_base,
	.invert_diffpairs = false
};

static audio_sample_t md_audio_buffer[DVI_AUDIO_BUFFER_SIZE];

static PIO vidPIO = pio0;
static uint sm_sync = 0;
static uint sm_pixels = 1;
static PIO muxPIO = pio2;
static uint sm_rgbmux_switcher = 0;

static uint offset_sync;
static uint offset_pixels;
static uint offset_rgbmux;

/* R in 23:16, G in 15:8, B in 7:0. Bits 31:24 stay 0. */
static uint32_t md_image[md_image_pixels];
static uint32_t *md_image_address = md_image;

static int dma_chan_write_capture;
static int dma_chan_write_reset;

#define pwm_wrap_target 1024
#define pwm_min_level 0
#define pwm_clk_div 5
#define PWM_REF_MV_FULL_SCALE 3300

#define CSYNC_CALIB_DEFAULT_MV 1650
#define CSYNC_PWM_MIN_MV 500
#define PWM_REF_SETTLE_US 20000
#define CSYNC_ACTIVITY_WINDOW_US 3000
#define CSYNC_ACTIVITY_MIN_EDGES 20
#define CSYNC_CALIB_PWM_STEP 32
#define CSYNC_LEVEL_PCT 30

/* Same constants as the working md-RP2350 boot.
 * black 700 mV + 200 mV steps, capped at black + 700 mV: rungs 900 / 1100 / 1300 mV. */
#define FLASH_ADC_STEP_MV 200
#define FLASH_ADC_WHITE_PP_MV 700
#define FLASH_REF_BLACK_MV 700

typedef struct {
	uint gpio;
	uint slice;
	uint chan;
	uint16_t level;
} pwm_ref_t;

static pwm_ref_t flash_thresh_pwm[FLASH_ADC_NUM_THRESH];
static pwm_ref_t csync_thresh_pwm;

static uint16_t clamp_pwm_level(uint32_t level)
{
	if (level < pwm_min_level) {
		return (uint16_t)pwm_min_level;
	}
	if (level > pwm_wrap_target) {
		return (uint16_t)pwm_wrap_target;
	}
	return (uint16_t)level;
}

static uint16_t mv_to_pwm_level(uint32_t mv)
{
	if (mv > PWM_REF_MV_FULL_SCALE) {
		mv = PWM_REF_MV_FULL_SCALE;
	}
	uint32_t level = (mv * (uint32_t)pwm_wrap_target + (PWM_REF_MV_FULL_SCALE / 2)) / PWM_REF_MV_FULL_SCALE;
	return clamp_pwm_level(level);
}

static uint32_t pwm_level_to_mv(uint16_t level)
{
	return ((uint32_t)level * (uint32_t)PWM_REF_MV_FULL_SCALE + (pwm_wrap_target / 2))
	       / (uint32_t)pwm_wrap_target;
}

static void set_pwm_ref(pwm_ref_t *ref, uint16_t level)
{
	level = clamp_pwm_level(level);
	if (ref->level == level) {
		return;
	}
	ref->level = level;
	pwm_set_chan_level(ref->slice, ref->chan, level);
}

static void apply_flash_adc_ref_pwms(uint32_t black_mv)
{
	printf("%s: flash refs from black %u mV, step %u mV\n",
	       __func__, (unsigned)black_mv, (unsigned)FLASH_ADC_STEP_MV);

	for (uint i = 0; i < FLASH_ADC_NUM_THRESH; i++) {
		uint32_t thresh_mv = black_mv + (uint32_t)FLASH_ADC_STEP_MV * (i + 1);
		if (thresh_mv > black_mv + FLASH_ADC_WHITE_PP_MV) {
			thresh_mv = black_mv + FLASH_ADC_WHITE_PP_MV;
		}
		uint16_t lvl = mv_to_pwm_level(thresh_mv);
		set_pwm_ref(&flash_thresh_pwm[i], lvl);
		printf("%s:  PWM_%u GPIO%u = %u mV (pwm %u)\n",
		       __func__, i + 1, flash_thresh_pwm[i].gpio,
		       (unsigned)thresh_mv, (unsigned)lvl);
	}
}

static void init_pwm_ref_gpio(pwm_ref_t *ref, uint gpio)
{
	ref->gpio = gpio;
	ref->slice = pwm_gpio_to_slice_num(gpio);
	ref->chan = pwm_gpio_to_channel(gpio);
	ref->level = 0xFFFF;

	gpio_init(gpio);
	gpio_set_dir(gpio, GPIO_OUT);
	gpio_set_function(gpio, GPIO_FUNC_PWM);
	gpio_set_drive_strength(gpio, GPIO_DRIVE_STRENGTH_12MA);
}

static void init_pwm_ref_slice(uint slice)
{
	pwm_config config = pwm_get_default_config();
	pwm_config_set_phase_correct(&config, false);
	pwm_config_set_clkdiv_int(&config, pwm_clk_div);
	pwm_config_set_clkdiv_mode(&config, PWM_DIV_FREE_RUNNING);
	pwm_config_set_wrap(&config, pwm_wrap_target);
	pwm_init(slice, &config, true);
}

static uint32_t count_csync_falling_edges(uint32_t window_us)
{
	absolute_time_t deadline = make_timeout_time_us(window_us);
	bool prev = gpio_get(SYNC_IN_PIN);
	uint32_t edges = 0;
	while (!time_reached(deadline)) {
		bool cur = gpio_get(SYNC_IN_PIN);
		if (prev && !cur) {
			edges++;
		}
		prev = cur;
		tight_loop_contents();
	}
	return edges;
}

static void calibrate_csync_threshold_digital(void)
{
	printf("%s: Calibrating CSYNC threshold on GPIO%u via GPIO%u...\n",
	       __func__, CSYNC_THRESH_PWM_PIN, SYNC_IN_PIN);

	int32_t pwm_lo = -1;
	int32_t pwm_hi = -1;
	uint32_t best_edges = 0;
	const uint16_t csync_pwm_min = mv_to_pwm_level(CSYNC_PWM_MIN_MV);

	for (uint32_t lvl = csync_pwm_min; lvl <= (uint32_t)pwm_wrap_target; lvl += CSYNC_CALIB_PWM_STEP) {
		set_pwm_ref(&csync_thresh_pwm, (uint16_t)lvl);
		busy_wait_us(PWM_REF_SETTLE_US);

		uint32_t edges = count_csync_falling_edges(CSYNC_ACTIVITY_WINDOW_US);
		bool active = edges >= CSYNC_ACTIVITY_MIN_EDGES;
		if (active) {
			if (pwm_lo < 0) {
				pwm_lo = (int32_t)lvl;
			}
			pwm_hi = (int32_t)lvl;
			if (edges > best_edges) {
				best_edges = edges;
			}
		} else if (pwm_lo >= 0) {
			break;
		}
	}

	uint16_t chosen;
	if (pwm_lo < 0 || pwm_hi < 0) {
		chosen = mv_to_pwm_level(CSYNC_CALIB_DEFAULT_MV);
		printf("%s: no CSYNC activity band, using default %u mV (pwm %u)\n",
		       __func__, (unsigned)CSYNC_CALIB_DEFAULT_MV, (unsigned)chosen);
	} else {
		uint32_t span = (uint32_t)(pwm_hi - pwm_lo);
		chosen = clamp_pwm_level((uint32_t)pwm_lo + (span * CSYNC_LEVEL_PCT) / 100u);
		if (chosen < csync_pwm_min) {
			chosen = csync_pwm_min;
		}
		printf("%s: activity pwm_lo=%ld pwm_hi=%ld edges~%lu -> pwm %u (~%u mV)\n",
		       __func__, (long)pwm_lo, (long)pwm_hi, (unsigned long)best_edges,
		       (unsigned)chosen, (unsigned)pwm_level_to_mv(chosen));
	}

	set_pwm_ref(&csync_thresh_pwm, chosen);
	busy_wait_us(PWM_REF_SETTLE_US);
	sleep_ms(20);
}

static void config_ref_pwms(uint32_t csync_mid_mv, uint32_t black_mv)
{
	const uint flash_pins[FLASH_ADC_NUM_THRESH] = {
		FLASH_THRESH_PWM_PIN_1,
		FLASH_THRESH_PWM_PIN_2,
		FLASH_THRESH_PWM_PIN_3,
	};

	for (uint i = 0; i < FLASH_ADC_NUM_THRESH; i++) {
		init_pwm_ref_gpio(&flash_thresh_pwm[i], flash_pins[i]);
	}
	init_pwm_ref_gpio(&csync_thresh_pwm, CSYNC_THRESH_PWM_PIN);

	pwm_ref_t *all_refs[FLASH_ADC_NUM_THRESH + 1] = {
		&flash_thresh_pwm[0],
		&flash_thresh_pwm[1],
		&flash_thresh_pwm[2],
		&csync_thresh_pwm,
	};
	const uint n_refs = FLASH_ADC_NUM_THRESH + 1;

	uint slices[FLASH_ADC_NUM_THRESH + 1];
	uint n_slices = 0;
	for (uint i = 0; i < n_refs; i++) {
		uint s = all_refs[i]->slice;
		bool seen = false;
		for (uint j = 0; j < n_slices; j++) {
			if (slices[j] == s) {
				seen = true;
				break;
			}
		}
		if (!seen) {
			slices[n_slices++] = s;
		}
	}
	for (uint i = 0; i < n_slices; i++) {
		init_pwm_ref_slice(slices[i]);
	}

	apply_flash_adc_ref_pwms(black_mv);
	set_pwm_ref(&csync_thresh_pwm, mv_to_pwm_level(csync_mid_mv));
	sleep_ms(20);
}

/* Eight columns, same order as the 15-bit bars: white, yellow, cyan, green,
 * magenta, red, blue, black. Level ramps 255 at the top to 0 at the bottom. */
static void fill_framebuffer_with_test_pattern_24bit(void)
{
	uint32_t test_divs = md_pixels_in_scanline / 8;
	uint32_t lines = md_scanlines_in_active_area;
	if (lines < 2) {
		lines = 2;
	}
	if (test_divs == 0) {
		test_divs = 1;
	}

	for (uint32_t y = 0; y < md_scanlines_in_active_area; y++) {
		uint8_t level = (uint8_t)(255u - ((y * 255u) / (lines - 1u)));
		for (uint32_t x = 0; x < md_pixels_in_scanline; x++) {
			uint32_t col = x / test_divs;
			uint8_t r = 0;
			uint8_t g = 0;
			uint8_t b = 0;
			if (col > 7) {
				col = 7;
			}
			if (col == 0 || col == 1 || col == 4 || col == 5) {
				r = level;
			}
			if (col == 0 || col == 1 || col == 2 || col == 3) {
				g = level;
			}
			if (col == 0 || col == 2 || col == 4 || col == 6) {
				b = level;
			}
			md_image[x + (y * md_pixels_in_scanline)] =
				((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
		}
	}
}

static void vsync_detector_program_init(PIO pio, uint sm, uint offset, uint syncInPin)
{
	pio_gpio_init(pio, syncInPin);

	pio_sm_config c = vsync_detector_program_get_default_config(offset);
	sm_config_set_in_pins(&c, syncInPin);
	pio_sm_set_consecutive_pindirs(pio, sm, syncInPin, 1, false);
	sm_config_set_jmp_pin(&c, syncInPin);
	sm_config_set_clkdiv(&c, 1);

	pio_sm_init(pio, sm, offset, &c);
	pio_sm_set_jmp_pin(pio, sm, syncInPin);
}

static void pio_8bit_color_read_program_init(PIO pio, uint sm, uint offset, uint startPin)
{
	pio_sm_config c = pio_8bit_color_read_program_get_default_config(offset);

	/* RP2350 pads boot isolated. PIO reads 0 until the input buffer is on.
	 * GPIO23-30 are ADC0-ADC7. Shift left, autopush at 24: R, G, then B. */
	for (uint pin = startPin; pin < startPin + 8; pin++) {
		pio_gpio_init(pio, pin);
		gpio_set_pulls(pin, false, false);
	}
	sm_config_set_in_pins(&c, startPin);
	pio_sm_set_consecutive_pindirs(pio, sm, startPin, 8, false);
	sm_config_set_in_shift(&c, false, true, 24);

	pio_gpio_init(pio, ADC_CLK_PIN);
	pio_sm_set_consecutive_pindirs(pio, sm, ADC_CLK_PIN, 1, true);
	sm_config_set_sideset_pins(&c, ADC_CLK_PIN);

	float clockdiv = (float)(DVI_TIMING.bit_clk_khz / sms_clock_khz) / 2.f;
	sm_config_set_clkdiv(&c, clockdiv);
	printf("%s: Pixel ClockDiv: %f\n", __func__, clockdiv);

	pio_sm_init(pio, sm, offset, &c);
}

static void pio_rgbmux_switcher_program_init(PIO pio, uint sm, uint offset, uint firstSwitchPin)
{
	pio_sm_config c = pio_rgbmux_switcher_program_get_default_config(offset);

	pio_gpio_init(pio, firstSwitchPin);
	pio_gpio_init(pio, firstSwitchPin + 1);
	pio_gpio_init(pio, firstSwitchPin + 2);
	pio_sm_set_consecutive_pindirs(pio, sm, firstSwitchPin, 3, true);
	sm_config_set_sideset_pins(&c, firstSwitchPin);
	sm_config_set_clkdiv(&c, 1.0f);

	int sm_rc = pio_sm_init(pio, sm, offset, &c);
	if (sm_rc != PICO_OK) {
		printf("%s: pio_sm_init failed %d (sideset base %u)\n", __func__, sm_rc, firstSwitchPin);
	}
}

static void claim_pio_sm(void)
{
	pio_sm_claim(vidPIO, sm_sync);
	pio_sm_claim(vidPIO, sm_pixels);
	pio_sm_claim(muxPIO, sm_rgbmux_switcher);
}

static void config_pio(void)
{
	/* ADC data, CSYNC (GPIO34) and ADC clock (GPIO47) need pio0's 16-47 window.
	 * The RGB mux is GPIO9-11, so that SM stays on pio2 and waits on pio0 IRQ 2.
	 * Set the base before any program is added. */
	int gpio_base_rc = pio_set_gpio_base(vidPIO, 16);
	if (gpio_base_rc != PICO_OK) {
		printf("%s: pio_set_gpio_base(pio0, 16) failed %d\n", __func__, gpio_base_rc);
	}

	int sync_off = pio_add_program(vidPIO, &vsync_detector_program);
	if (sync_off < 0) {
		printf("%s: vsync pio_add_program failed %d\n", __func__, sync_off);
		sync_off = 0;
	}
	offset_sync = (uint)sync_off;

	gpio_set_input_enabled(SYNC_IN_PIN, true);

	offset_pixels = pio_add_program(vidPIO, &pio_8bit_color_read_program);
	int mux_off = pio_add_program(muxPIO, &pio_rgbmux_switcher_program);
	if (mux_off < 0) {
		printf("%s: rgbmux pio_add_program failed %d\n", __func__, mux_off);
		mux_off = 0;
	}
	offset_rgbmux = (uint)mux_off;

	pio_sm_put_blocking(vidPIO, sm_sync, md_scanlines_in_active_area - 1);
	pio_sm_exec_wait_blocking(vidPIO, sm_sync, pio_encode_pull(false, true));
	pio_sm_exec_wait_blocking(vidPIO, sm_sync, pio_encode_mov(pio_y, pio_osr));

	pio_sm_put_blocking(vidPIO, sm_pixels, md_pixels_in_scanline - 1);
	pio_sm_exec_wait_blocking(vidPIO, sm_pixels, pio_encode_pull(false, true));
	pio_sm_exec_wait_blocking(vidPIO, sm_pixels, pio_encode_mov(pio_y, pio_osr));

	pio_8bit_color_read_program_init(vidPIO, sm_pixels, offset_pixels, RED_ADC_IN_PIN);
	pio_rgbmux_switcher_program_init(muxPIO, sm_rgbmux_switcher, offset_rgbmux, SWITCH_R_PIN);
	vsync_detector_program_init(vidPIO, sm_sync, offset_sync, SYNC_IN_PIN);
}

static void claim_dma(void)
{
	for (uint32_t c = 0; c < 12; c++) {
		dma_channel_cleanup(c);
		dma_channel_unclaim(c);
	}

	dma_chan_write_capture = dma_claim_unused_channel(true);
	dma_chan_write_reset = dma_claim_unused_channel(true);
	printf("%s: dma_chan_write_capture: %d\n", __func__, dma_chan_write_capture);
	printf("%s: dma_chan_write_reset: %d\n", __func__, dma_chan_write_reset);
}

static void config_dma_value(void)
{
	dma_channel_config c = dma_channel_get_default_config(dma_chan_write_capture);
	channel_config_set_transfer_data_size(&c, DMA_SIZE_32);
	channel_config_set_read_increment(&c, false);
	channel_config_set_write_increment(&c, true);
	channel_config_set_dreq(&c, pio_get_dreq(vidPIO, sm_pixels, false));
	channel_config_set_chain_to(&c, dma_chan_write_reset);
	channel_config_set_enable(&c, true);
	dma_channel_configure(
		dma_chan_write_capture,
		&c,
		md_image,
		&vidPIO->rxf[sm_pixels],
		md_image_pixels,
		false);

	dma_channel_config c2 = dma_channel_get_default_config(dma_chan_write_reset);
	channel_config_set_transfer_data_size(&c2, DMA_SIZE_32);
	channel_config_set_read_increment(&c2, false);
	channel_config_set_write_increment(&c2, false);
	channel_config_set_chain_to(&c2, dma_chan_write_capture);
	channel_config_set_enable(&c2, true);
	dma_channel_configure(
		dma_chan_write_reset,
		&c2,
		&(dma_hw->ch[dma_chan_write_capture].write_addr),
		&md_image_address,
		1,
		false);

	dma_channel_start(dma_chan_write_capture);
}

static void pio_start(void)
{
	/* Mux first, so it is already waiting when the pixel SM raises IRQ 2. */
	pio_sm_set_enabled(muxPIO, sm_rgbmux_switcher, true);
	pio_sm_set_enabled(vidPIO, sm_pixels, true);
	pio_sm_set_enabled(vidPIO, sm_sync, true);
}

/* RGB222 badge pixel: R in bits 5:4, G in 3:2, B in 1:0. Expand each 2-bit
 * channel to 00/55/AA/FF so it matches an 8-bit TMDS level. */
static inline uint8_t pix6_to_u8(uint8_t pix, unsigned shift)
{
	return (uint8_t)(((pix >> shift) & 3u) * 0x55u);
}

static uint32_t md_osd_line[320];

/* Called every HDMI line from the RAM scanout. Keep the copy here so it does
 * not call a flash memcpy on the menu rows. */
const uint32_t *__not_in_flash_func(md_osd_prepare_line)(const uint32_t *src, uint16_t vis_y, uint16_t width)
{
	uint16_t row;
	uint16_t lo;
	uint16_t hi;
	uint16_t n;
	const uint8_t *badge;
	uint32_t *out;

	if (!menu_osd_active || vis_y < STATUS_OSD_Y) {
		return src;
	}
	row = (uint16_t)(vis_y - STATUS_OSD_Y);
	if (row >= BOOT_LOGO_BADGE_H) {
		return src;
	}
	if (width > 320u) {
		width = 320u;
	}
	for (uint16_t i = 0; i < width; i++) {
		md_osd_line[i] = src[i];
	}

	if (BOOT_LOGO_MARGIN_X >= width) {
		return md_osd_line;
	}
	lo = menu_osd_chamfer_lo(row);
	hi = (uint16_t)(BOOT_LOGO_BADGE_W - lo);
	if (hi <= lo) {
		return md_osd_line;
	}
	n = (uint16_t)(hi - lo);
	if ((uint32_t)BOOT_LOGO_MARGIN_X + lo + n > width) {
		if ((uint32_t)BOOT_LOGO_MARGIN_X + lo >= width) {
			return md_osd_line;
		}
		n = (uint16_t)(width - BOOT_LOGO_MARGIN_X - lo);
	}
	badge = menu_badge[row] + lo;
	out = md_osd_line + BOOT_LOGO_MARGIN_X + lo;
	for (uint16_t i = 0; i < n; i++) {
		uint8_t p = badge[i];
		if (p == BOOT_LOGO_TRANSPARENT) {
			continue;
		}
		out[i] = ((uint32_t)pix6_to_u8(p, 4) << 16)
			| ((uint32_t)pix6_to_u8(p, 2) << 8)
			| pix6_to_u8(p, 0);
	}
	return md_osd_line;
}

static void core1_main(void)
{
	md_osd_prepare_line_fn = md_osd_prepare_line;
	printf("boot: core1 dvi_init\n");
	stdio_flush();
	dvi0.timing = &DVI_TIMING;
	dvi0.ser_cfg = md_dvi_conf;
	dvi0.vertical_repeat = DVI_VERTICAL_REPEAT_SMS;
	dvi_init(&dvi0, next_striped_spin_lock_num(), next_striped_spin_lock_num());

	for (uint32_t i = 0; i < DVI_AUDIO_BUFFER_SIZE; i++) {
		md_audio_buffer[i].channels[0] = 0;
		md_audio_buffer[i].channels[1] = 0;
	}
	dvi_get_blank_settings(&dvi0)->top = 0;
	dvi_get_blank_settings(&dvi0)->bottom = 0;
	dvi_audio_sample_buffer_set(&dvi0, md_audio_buffer, DVI_AUDIO_BUFFER_SIZE);
	dvi_set_audio_freq(&dvi0, AUDIO_SAMPLE_RATE, DVI_AUDIO_CTS, 6272);
	/* After dvi_init so TMDS DMA has already claimed its channels.
	 * Video capture holds 0/1; this takes 10/11. The 1 ms fill stays on core0. */
	config_audio();

	dvi0.vertical_repeat = DVI_VERTICAL_REPEAT_SMS;
	dvi_register_irqs_this_core(&dvi0, DVI_DMA_IRQ);
	printf("boot: core1 dvi_start\n");
	stdio_flush();
	dvi_start(&dvi0);
	printf("%s: starting direct 24bpp scanout\n", __func__);
	stdio_flush();
	dvi_scanbuf_main_24bpp_noqueue_md(&dvi0, md_image,
		md_pixels_in_scanline, md_v_lines_to_skip, md_pixel_width,
		md_pixel_height, md_pixel_x_offset_dvi);
}

void md_capture_run(void)
{
	vreg_set_voltage(VREG_VOLTAGE_1_20);
	sleep_ms(10);
	set_sys_clock_khz(DVI_TIMING.bit_clk_khz, true);

	sleep_ms(100);
	/* TX only. GPIO1 stays free; a floating RX would spam the UART IRQ. */
	stdio_uart_init_full(uart0, 115200, 0, -1);
	stdio_usb_init();
	printf("---------------\n");
	printf("RGBlast Genesis\n");
	printf("UART0 TX GPIO0 115200\n");
	printf("24bpp capture, direct TMDS\n");
	stdio_flush();
	sleep_ms(1500);
	printf("boot: after usb wait\n");

	gpio_init(MD_LED_PIN);
	gpio_set_dir(MD_LED_PIN, GPIO_OUT);
	gpio_put(MD_LED_PIN, 1);

	gpio_init(NTSC_PAL_PIN);
	gpio_set_dir(NTSC_PAL_PIN, GPIO_OUT);
#if defined(VIDEO_MODE_PAL)
	gpio_put(NTSC_PAL_PIN, VDP_PAL_MODE);
	printf("%s: NTSC/PAL pin = PAL\n", __func__);
#else
	gpio_put(NTSC_PAL_PIN, VDP_NTSC_MODE);
	printf("%s: NTSC/PAL pin = NTSC\n", __func__);
#endif

	gpio_init(PAUSE_PIN);
	gpio_set_pulls(PAUSE_PIN, true, false);
	gpio_set_dir(PAUSE_PIN, GPIO_IN);

	for (uint p = 0; p < 9; p++) {
		/* GPIO0 is UART0 TX. GPIO4-7 are the CYW43439 bus. GPIO8 is the pair switch. */
		if (p == 0 || (p >= 4 && p <= 8)) {
			continue;
		}
		gpio_set_pulls(p, false, true);
	}

	sleep_ms(10);
	fill_framebuffer_with_test_pattern_24bit();

	gpio_put(MD_LED_PIN, 0);
	printf("%s: Configuring digital CSYNC input GPIO%u\n", __func__, SYNC_IN_PIN);
	gpio_init(SYNC_IN_PIN);
	gpio_set_dir(SYNC_IN_PIN, GPIO_IN);
	gpio_set_pulls(SYNC_IN_PIN, false, false);
	gpio_set_input_hysteresis_enabled(SYNC_IN_PIN, false);

	config_ref_pwms(CSYNC_CALIB_DEFAULT_MV, FLASH_REF_BLACK_MV);
	calibrate_csync_threshold_digital();
	gpio_put(MD_LED_PIN, 1);

	claim_pio_sm();
	config_pio();
	claim_dma();
	config_dma_value();

	sleep_ms(10);
	pio_start();
	sleep_ms(10);

	printf("boot: capture running\n");
	stdio_flush();

	/* Splash stays off. First menu row stays on the bottom of the picture. */
	config_apply_defaults();
	printf("boot: config defaults\n");
	stdio_flush();
	osd_menu_pin_open();
	printf("%s: OSD menu pinned\n", __func__);
	stdio_flush();

	printf("boot: launching core1\n");
	stdio_flush();
	multicore_reset_core1();
	multicore_launch_core1(core1_main);
	printf("boot: core0 bluepad32\n");
	stdio_flush();

	gpio_put(MD_LED_PIN, 1);
	md_bt_start();
	printf("boot: core0 idle\n");
	stdio_flush();
	while (1) {
		tight_loop_contents();
	}
}
