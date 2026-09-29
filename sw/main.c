#include <stdio.h>
#include <string.h>

#include <stdlib.h>
#include <malloc.h>
#include "pico/stdlib.h"
#include "pico/multicore.h"
#include "pico/time.h"
#include "pico/flash.h"

#include "hardware/adc.h"
#include "hardware/pio.h"
#include "hardware/dma.h"
#include "hardware/irq.h"
#include "hardware/vreg.h"
#include "hardware/clocks.h"
#include "hardware/flash.h"

#include "hardware/structs/pwm.h"
#include "hardware/pwm.h"

#include "vsync_detector.pio.h"
#include "pio_6bpp_color_read.pio.h"
#include "pio_therm_map.pio.h"
//#include "flash_adc.pio.h"

#include "libdvi/dvi.h"
#include "libdvi/dvi_serialiser.h"
#include "libdvi/dvi_timing.h"
#include "dvi_sms.h"

#include "main.h"
#include "tusb.h"
#include "usb_mode.h"
#include "flash_fat.h"
#include "ff.h"
#include "boot_logo.h"

/*
#include "pico/mutex.h"
static mutex_t printf_mutex;

void safe_printf(const char* format, ...)
{
    va_list args;
    va_start(args, format);
    
    mutex_enter_blocking(&printf_mutex);
    vprintf(format, args);
    //printf(format, args);
    mutex_exit(&printf_mutex);
    
    va_end(args);
}
*/


#include "pico/util/queue.h"

#define LOG_QUEUE_LENGTH 16

typedef struct {
    char msg[80];
} log_entry_t;

static queue_t log_queue;

/*
// ====================== Initialization (on Core 0) ======================
void init_logging(void) {
    queue_init(&log_queue, sizeof(log_entry_t), LOG_QUEUE_LENGTH);
}


// ====================== Safe logging from Core 1 ======================
void log_from_core1(const char* format, ...) {
    log_entry_t entry;
    va_list args;
    va_start(args, format);
    vsnprintf(entry.msg, sizeof(entry.msg), format, args);
    va_end(args);
    
    queue_try_add(&log_queue, &entry);   // non-blocking
}

// ====================== Process logs on Core 0 (in main loop) ======================
void process_logs(void) {
    log_entry_t entry;
    while (queue_try_remove(&log_queue, &entry)) {
        printf("%s", entry.msg);
        stdio_flush();        // optional but helpful
    }
}
*/

#define IMAGE_SIZE_PIXELS (pixels_in_scanline * scanlines_in_active_area)
#define IMAGE_SIZE_BYTES  IMAGE_SIZE_PIXELS
// One DMA word per channel sample (R,G,B) from capture -' map TX.
#define CAPTURE_SAMPLES_PER_FRAME (IMAGE_SIZE_PIXELS * 3u)

PIO vidPIO = pio0;
// Map on pio1 SM0 (DVI serialiser uses pio1 SM1 -3 @ IM origin 0; map @ origin 2).
// Frees pio0 IM so vsync can raise irq 1 for V-locked DMA frame arm.
PIO mapPIO = pio1;
uint sm_vsync = 0;
//uint sm_hsync = 1;
// Line+pixel merged into sm_read (was sm_read line + sm_read_pixel).
uint sm_read = 1;
// 3-'2 map SM: capture RX --DMA--> map TX; map RX --DMA--> FB.
//uint sm_map = 2; // old: map on vidPIO/pio0 when 12+9+11 fit one PIO
uint sm_map = 0;
//uint sm_read_line = 2;
//uint sm_read_pixel = 2; //3;


uint offset_vsync_program;
//uint offset_hsync_program;
uint offset_read_program;
uint offset_map_program;
//uint offset_read_line_program;
//uint offset_read_pixel_program;

uint32_t vsync_detector_pio_delay_us = 8; //anything from 20us to 150us


/* RGB222: one byte per pixel (R2<<4)|(G2<<2)|B2 in bits 5:0.
 * aligned(8) so each row (320 bytes) stays 8-aligned for the RGB332 expand. */
uint8_t IMAGE_DATA[IMAGE_SIZE_BYTES] __attribute__((aligned(8)));
uint8_t *IMAGE_DATA_ADDRESS = IMAGE_DATA;
// Relay DMA reloader count (kept for commented chain-reload path / undo).
// static uint32_t map_in_transfer_count = CAPTURE_SAMPLES_PER_FRAME;

// Incremented each accepted-V frame arm (loose-GND recovery playtest).
volatile uint32_t frame_arm_count = 0;

static inline void fb_set_pix6(uint8_t *fb, uint32_t pixel_index, uint8_t pix6) {
	fb[pixel_index] = pix6 & 0x3fu;
}

// --- previous 3- - 9 therm pack helpers (undo) ---
// static inline uint32_t fb_therm_shift(uint32_t phase /*0..2*/) {
// 	return 18u - phase * 9u;
// }
// static inline void fb_set_therm9(uint32_t *fb, uint32_t pixel_index, uint16_t therm) {
// 	uint32_t wi = pixel_index / 3u;
// 	uint32_t sh = fb_therm_shift(pixel_index % 3u);
// 	uint32_t mask = 0x1ffu << sh;
// 	fb[wi] = (fb[wi] & ~mask) | (((uint32_t)therm & 0x1ffu) << sh);
// }

// DMA: capture RX -' map TX (one-shot/frame); map RX -' FB (one-shot/frame).
// Rearmed on each accepted V (PIO irq 1), not by end-of-count chain.
int dma_chan_map_in;
//int dma_chan_map_in_reset; // old count-chain reloader
int dma_chan_capture; // map RX -' FB (name kept: -capture into framebuffer-)
//int dma_chan_reset; // old write_addr chain reloader


bool frameReady;

//PIO adcPIO = pio0; //pio1;
//uint sm_flashadc_red = 0;

// sync reading
// const uint SYNC_OUT_PIN = 22; // this will have to be disabled with FTDI, not enough pins
// Digital CSYNC: comparator output (threshold from CSYNC_THRESH_PWM_PIN R/C).
const uint SYNC_IN_PIN = 12; //25;
// Analog CSYNC into the comparator (no longer ADC-sampled for calib).
//const uint CSYNC_ANALOG_PIN = 27; // was ADC1; free for other use once unrouted
// R/C-filtered PWM -' comparator threshold for CSYNC slicing.
// GPIO7 = PWM slice 3B (shares slice with FLASH_THRESH_PWM_PIN_3 / GPIO6 = 3A).
const uint CSYNC_THRESH_PWM_PIN = 23; //7;
// GP18 reclaimed for 74HC165 /PL (vsync PIO set-pins debug unused).

// pixel reading
// const uint RGB_IN_STATUS_OUT_PIN = 28;  // this will have to be disabled with FTDI, not enough pins
//const uint RGB_IN_START_PIN = 6; //9; // 9 10 b, 11 12 g, 13 14 r

//const uint BLUE_ADC_IN_PIN = 27; //16; // 16, 17, 18
//const uint BLUE_ADC_OUT_PIN = 6; //9;

//const uint GREEN_ADC_IN_PIN = 20; //19; // 19, 20, 21
//const uint GREEN_ADC_OUT_PIN = 8; //11;

const uint RED_ADC_IN_PIN = 5; //12; //0; //26; // 26, 27, 28
//const uint RED_ADC_OUT_PIN = 10; //13;

/*
const uint RED_NOT_ENABLE_PIN = 20;
const uint GREEN_NOT_ENABLE_PIN = 21;
const uint BLUE_NOT_ENABLE_PIN = 22;
*/
const uint ADC_PIN_COUNT = 3;

const uint NTSC_PAL_PIN = 28; //5; //28;
const uint PAUSE_PIN = 27; //6;


//const uint SWITCH_DRAIN_PIN = 4;


// Flash-ADC threshold PWMs (R/C filtered) - replace resistor ladder rungs.
// V[i] = Vblack + (i+1)*FLASH_ADC_STEP_MV  for i = 0..2  (~200 mV steps in ~700 mV white).
// Black pedestal is found digitally via GPIO0 on CSYNC-low porch (no ADC).
// GPIO4/5 share PWM slice 2 (A/B); GPIO6 is slice 3A.
const uint FLASH_THRESH_PWM_PIN_1 = 10; //9; //4; // black + 1*step
const uint FLASH_THRESH_PWM_PIN_2 = 11; //8; //5; // black + 2*step
const uint FLASH_THRESH_PWM_PIN_3 = 22; //10; //6; // black + 3*step
// Lowest flash-ADC comparator output (thermometer bit 0) - used for black calib.
const uint FLASH_ADC_BIT0_PIN = 5; //12; //0; // same as RED_ADC_IN_PIN base

#define FLASH_ADC_NUM_THRESH 3
#define FLASH_ADC_STEP_MV 200
#define FLASH_ADC_WHITE_PP_MV 700

const uint SWITCH_R_PIN = 2; //9;
//const uint SWITCH_GB_PIN = 3; //10;
const uint SWITCH_G_PIN = 3; //10;
const uint SWITCH_B_PIN = 4; //11;




// SN74HC165 pad mux (parallel-in / serial-out). Pause stays on PAUSE_PIN.
// Parallel: B=Up C=Down D=Left E=Right F=Btn1 G=Btn2 (A,H unused). Pressed=low.
const uint PAD_PL_PIN = 18; // /PL load, active low; idle high
const uint PAD_CP_PIN = 24; // CP clock; idle low, rising edge shifts
const uint PAD_QH_PIN = 25; // QH serial out via 220R; no pulls

#define VDP_NTSC_MODE 1
#define VDP_PAL_MODE 0


//libdvi output
#define dvi_d2_pins_base 13 //26 //22
#define dvi_d1_pins_base 15 //22 //20
#define dvi_d0_pins_base 20 //15 //13
#define dvi_clk_pins_base 8 //20 //15

//
//libdvi config
//

#define dvi_pio pio1
#define dvi_tmds_sm_0 1
#define dvi_tmds_sm_1 2
#define dvi_tmds_sm_2 3

// DVDD 1.2V (1.1V seems ok too)
//#define FRAME_WIDTH 320
//#define FRAME_HEIGHT 240
#define VREG_VSEL VREG_VOLTAGE_1_20

#define DVI_TIMING dvi_timing_640x480p_60hz

struct dvi_inst dvi0;

static struct dvi_serialiser_cfg pico_sms_rgb_conf = {
	.pio = dvi_pio,
	.sm_tmds = {dvi_tmds_sm_0, dvi_tmds_sm_1, dvi_tmds_sm_2},
	.pins_tmds = {dvi_d0_pins_base, dvi_d1_pins_base, dvi_d2_pins_base},
	.pins_clk = dvi_clk_pins_base,
	.invert_diffpairs = false
};

#define DVI_DMA_IRQ DMA_IRQ_0

#define DVI_AUDIO_CTS 28000
#define DVI_AUDIO_BUFFER_SIZE 256
audio_sample_t dvi_audio_buffer[DVI_AUDIO_BUFFER_SIZE];


//
// ADC stereo audio capture (no black-ref).
// When AUDIO_RIGHT_PIN_VALID: robin [L, R, L, R, ...] at 2 * 44.1 kHz total.
// Until right pin is confirmed: sample L only and mirror to R for DVI stereo.
//
#define AUDIO_SAMPLE_RATE 44100
#if AUDIO_RIGHT_PIN_VALID
#define AUDIO_CHANNEL_COUNT 2
#define ADC_ROUND_ROBIN_MASK ((1u << AUDIO_ADC_LEFT_INPUT) | (1u << AUDIO_ADC_RIGHT_INPUT))
#else
#define AUDIO_CHANNEL_COUNT 1
#define ADC_ROUND_ROBIN_MASK (1u << AUDIO_ADC_LEFT_INPUT)
#endif
// 256 samples was 512B ring; keep modest so heap can fit 2- -  TMDS (~7.7KB) after 16-bit FB.
#define AUDIO_BUFFER_BITS 7
#define AUDIO_BUFFER_SIZE (1 << AUDIO_BUFFER_BITS)
// uint16 samples -' ring wraps on byte address; must be power-of-2 bytes and naturally aligned.
#define AUDIO_BUFFER_BYTES (AUDIO_BUFFER_SIZE * sizeof(uint16_t))
#define AUDIO_DMA_RING_BITS (AUDIO_BUFFER_BITS + 1) // log2(AUDIO_BUFFER_BYTES)

// IMPORTANT: channel_config_set_ring(..., write, n) wraps the lower n address bits
// (1<<n bytes). The buffer MUST be aligned to that size. A previous build used
// aligned(1<<AUDIO_BUFFER_BITS)=256 while the ring was 512 bytes, so DMA wrote
// into the 256 bytes *below* the buffer. With .time_critical.ram that stomped
// executable code (including dvi_audio_timer_callback_dma) - a classic layout-
// sensitive Heisenbug that "went away" with stack guards / queue_init padding.
_Static_assert((AUDIO_BUFFER_BYTES & (AUDIO_BUFFER_BYTES - 1)) == 0,
               "audio DMA ring size must be power of 2");
_Static_assert(AUDIO_DMA_RING_BITS == (AUDIO_BUFFER_BITS + 1),
               "AUDIO_DMA_RING_BITS must be log2(AUDIO_BUFFER_BYTES)");

static uint16_t audio_buffer[AUDIO_BUFFER_SIZE]
    __attribute__((aligned(AUDIO_BUFFER_BYTES)));

static const uint32_t audio_buffer_addr = (uint32_t)audio_buffer;


static volatile bool scanline_cfg_dirty;
static bool core1_dvi_inited;
static uint32_t scanline_cfg_dirty_at;


//
//draws a pattern of colour bars vertically with varying intensity horizontally
//fills the frame buffer which is larger than the lcd, appears clipped in the output is normal
//
void fill_framebuffer_with_test_pattern() {
	uint16_t test_divs = pixels_in_scanline / 8;	
	uint16_t row_size = scanlines_in_active_area / 3;
	// Display level 0..3 as 2-bit channel values.
	static const uint8_t level_to_2bit[4] = { 0, 1, 2, 3 };

	for(uint32_t y = 0; y < scanlines_in_active_area; y++) {
		unsigned char row_val = (y / row_size);
		row_val = 3 - row_val;
		if (row_val > 3) {
			row_val = 3;
		}
		uint8_t t = level_to_2bit[row_val];

		for(uint32_t x = 0; x < pixels_in_scanline; x++) {
			// 6bpp: (R2<<4)|(G2<<2)|B2, one byte per pixel
			uint8_t r = 0, g = 0, b = 0;

			if(x < test_divs)
			{
				//white
				r = g = b = t;
			}
			else if (x < test_divs * 2)
			{
				//yellow
				r = g = t;
			}
			else if (x < test_divs * 3)
			{
				//teal
				g = b = t;
			}
			else if (x < test_divs * 4)
			{
				//green
				g = t;
			}
			else if (x < test_divs * 5)
			{
				//purple
				r = b = t;
			}
			else if (x < test_divs * 6)
			{
				//red
				r = t;
			}
			else if (x < test_divs * 7)
			{
				//blue
				b = t;
			}

			fb_set_pix6(IMAGE_DATA, x + (y * pixels_in_scanline),
				(uint8_t)((r << 4) | (g << 2) | b));
		}
	}

	//draws an outline around the rendered portion, in theory
	/*if(gg_now)
	{
		draw_rectangle_empty(framebuffer, gg_pixel_x_offset + 45, gg_v_lines_to_skip, gg_pixel_width, gg_pixel_height, 0xFFF);
		draw_rectangle_empty(framebuffer2, gg_pixel_x_offset + 45, gg_v_lines_to_skip, gg_pixel_width, gg_pixel_height, 0xFFF);
	}
	else
	{
		draw_rectangle_empty(framebuffer, sms_pixel_x_offset, sms_v_lines_to_skip, sms_pixel_width, sms_pixel_height, 0xFFF);
		draw_rectangle_empty(framebuffer2, sms_pixel_x_offset, sms_v_lines_to_skip, sms_pixel_width, sms_pixel_height, 0xFFF);
	}*/

}

// --- Boot splash overlay (composited in DVI, not written into capture FB) ---
// 0xFF = transparent; else 6bpp (R2<<4)|(G2<<2)|B2. Lives in RAM; DVI blits each line.
struct repeating_timer adc_timer;
struct repeating_timer dvi_audio_timer;
volatile uint16_t audio_write_pos = 0;
volatile uint16_t audio_read_pos = 0;

volatile int64_t accum_l = 0;
volatile int64_t accum_r = 0;
volatile uint16_t decimate = 0;
static int16_t prev_l = 0;

static const uint16_t audio_bias_midpoint = 2048; //ADC is 0-4095 2048 is 1.65v midpoint of 3.3v
//uint16_t audio_bias_midpoint = 1900; //1.53v
//static const int16_t audio_bias_midpoint = 1948; //1.57v
//uint16_t audio_bias_midpoint = 1775; //1.43v
//uint16_t audio_bias_midpoint = 1737; //1.40v
//uint16_t audio_bias_midpoint = 1514; //1.22v
//uint16_t audio_bias_midpoint = 1365; //1365 is midpoint of 1.1v
//uint16_t audio_bias_midpoint = 1340; //1.08v
//uint16_t audio_bias_midpoint = 1290; //1.04v
//uint16_t audio_bias_midpoint = 1240; //1.0v


int adc_dma_chan_sample = -1;
int adc_dma_chan_control = -1;

// Digital CSYNC: HIGH = active video + back porch, LOW = H/V sync tip.
// Black calib must sample the back porch (after H rises), not the sync tip  -
// SMS RGB is ~0 V during the tip, which made rungs sit at 200 mV and the
// picture clip to white.
#define BLACK_REF_PORCH_SETTLE_US 2
#define BLACK_REF_H_HIGH_TIMEOUT_US 20
#define BLACK_REF_EDGE_TIMEOUT_US 200
#define BLACK_REF_CALIB_DEFAULT_MV 200
// Raise black (and thus all flash rungs) after digital always-0 finds the transition.
// PWM-'R/C open-loop voltage runs a bit low vs. the commanded duty, so the ladder sits
// under the real video levels unless we lift. Tune up if darks still crush; too high
// reintroduces black noise. (Old ADC path used a signed fudge on black_mv; this is +lift.)
/* Legacy fixed lift was 100; config black_ref_lift_mv is an OFFSET (-100..+100).
 * Effective lift = BLACK_REF_LIFT_MV_LEGACY + offset (default 0 -> 100 mV; -100 -> 0 mV). */
#define BLACK_REF_LIFT_MV_LEGACY 100
// PWM full-scale - 3.3 V after R/C filter.
#define PWM_REF_MV_FULL_SCALE 3300

bool __not_in_flash_func(dvi_audio_timer_callback_dma)(struct repeating_timer *t)
{
	// How many stereo frames the DVI ring can take.
	int size = get_write_size(&dvi0.audio_ring, true);
	if (size <= 0) return true;
	if (size >= DVI_AUDIO_BUFFER_SIZE) {
		size = DVI_AUDIO_BUFFER_SIZE;
	}

	audio_sample_t *audio_ptr = get_write_pointer(&dvi0.audio_ring);
	audio_sample_t sample;

	// DMA transfer_count counts ADC samples remaining in this pass of the ring.
	uint32_t current_trans_count = dma_hw->ch[adc_dma_chan_sample].transfer_count;
	uint32_t samples_written = AUDIO_BUFFER_SIZE - current_trans_count;
	// Align write pos to a full L[,R] group.
	audio_write_pos = samples_written - (samples_written % AUDIO_CHANNEL_COUNT);

#if AUDIO_RIGHT_PIN_VALID
	// Keep read_pos on an L (even) slot of [L, R, ...].
	if (audio_read_pos & 1) {
		audio_read_pos = (audio_read_pos + 1) % AUDIO_BUFFER_SIZE;
	}
#endif

	for (int cnt = 0; cnt < size; cnt++) {
		uint16_t avail;
		if (audio_write_pos >= audio_read_pos) {
			avail = (uint16_t)(audio_write_pos - audio_read_pos);
		} else {
			avail = (uint16_t)(AUDIO_BUFFER_SIZE - audio_read_pos + audio_write_pos);
		}
		if (avail < AUDIO_CHANNEL_COUNT) {
			sample.channels[0] = 0;
			sample.channels[1] = 0;
		} else {
			uint16_t left_s = audio_buffer[audio_read_pos];
			sample.channels[0] = (int16_t)left_s - (int16_t)audio_bias_midpoint;
#if AUDIO_RIGHT_PIN_VALID
			uint16_t right_s = audio_buffer[(audio_read_pos + 1) % AUDIO_BUFFER_SIZE];
			sample.channels[1] = (int16_t)right_s - (int16_t)audio_bias_midpoint;
#else
			// Right pin not confirmed yet - mirror left into both DVI channels.
			sample.channels[1] = sample.channels[0];
#endif
			audio_read_pos = (uint16_t)((audio_read_pos + AUDIO_CHANNEL_COUNT) % AUDIO_BUFFER_SIZE);
		}

		*audio_ptr++ = sample;
		increase_write_pointer(&dvi0.audio_ring, 1);
		audio_ptr = get_write_pointer(&dvi0.audio_ring);
	}

	return true;
}

/*
bool __not_in_flash_func(adc_callback_test)(struct repeating_timer *t)
{
    adc_select_input(sms_audio_pin);
    uint16_t adc_value = adc_read();
    printf("adc_value: %d\n", adc_value);
    
    return true;
}
*/

// ADC capture + 1ms fill timer. Call from core1 after dvi audio ring is set up.
// Uses the default alarm pool (core0) so the fill callback does not IRQ into libdvi encode.
// No printf here - USB stdio is not multicore-safe.
void config_audio(void)
{
	for (uint32_t i = 0; i < AUDIO_BUFFER_SIZE; i++) {
		audio_buffer[i] = 0;
	}

	adc_init();
	adc_gpio_init(sms_audio_pin);
#if AUDIO_RIGHT_PIN_VALID
	adc_gpio_init(sms_audio_right_pin);
#endif
	adc_set_temp_sensor_enabled(false);
	// Stereo when AUDIO_RIGHT_PIN_VALID: [L, R, ...]. Else left only (mirrored in callback).
	adc_select_input(AUDIO_ADC_LEFT_INPUT);
	adc_set_round_robin(ADC_ROUND_ROBIN_MASK);

	float clk_div = (48 * 1000 * 1000) / (AUDIO_SAMPLE_RATE * (AUDIO_CHANNEL_COUNT));
	adc_set_clkdiv(clk_div - 1.0f);
	// DREQ when >= N samples in ADC FIFO (was 1). Higher N = fewer DMA wakeups and less
	// bus contention with video capture. Continuous ADC DMA at thresh 1 was enough to stall
	// the pixel SM RX path and drop irq ticks -' intermittent -1 px H shift; disabling
	// dma_channel_start below made video rock-solid.
	// ADC FIFO is 4 deep - use 4 so DREQ asserts when full and DMA can burst-drain.
	adc_fifo_setup(true, true, 4, false, false);

	// RP2040: when two DMA channels are ready, the *lower channel number* wins.
	// Prefer high numbers for audio so video lookup/write (claimed earlier, low #) win.
	// Fall back to claim_unused if 10/11 already taken.
	if (!dma_channel_is_claimed(10) && !dma_channel_is_claimed(11)) {
		dma_channel_claim(10);
		dma_channel_claim(11);
		adc_dma_chan_sample = 10;
		adc_dma_chan_control = 11;
	} else {
		adc_dma_chan_sample = dma_claim_unused_channel(true);
		adc_dma_chan_control = dma_claim_unused_channel(true);
	}

    printf("%s: adc_dma_chan_sample: %d\n", __func__, adc_dma_chan_sample);
    printf("%s: adc_dma_chan_control: %d\n", __func__, adc_dma_chan_control);

	dma_channel_config adc_dma_config_sample = dma_channel_get_default_config(adc_dma_chan_sample);
	channel_config_set_transfer_data_size(&adc_dma_config_sample, DMA_SIZE_16);
	channel_config_set_read_increment(&adc_dma_config_sample, false);
	channel_config_set_write_increment(&adc_dma_config_sample, true);
	channel_config_set_dreq(&adc_dma_config_sample, DREQ_ADC);
	// Ring size = 1<<AUDIO_DMA_RING_BITS bytes == sizeof(audio_buffer); see buffer align.
	channel_config_set_ring(&adc_dma_config_sample, true, AUDIO_DMA_RING_BITS);
	channel_config_set_chain_to(&adc_dma_config_sample, adc_dma_chan_control);
	channel_config_set_enable(&adc_dma_config_sample, true);

	dma_channel_configure(adc_dma_chan_sample,
		&adc_dma_config_sample,
		audio_buffer,
		&adc_hw->fifo,
		AUDIO_BUFFER_SIZE,
		false);

	dma_channel_config adc_dma_config_control = dma_channel_get_default_config(adc_dma_chan_control);
	channel_config_set_transfer_data_size(&adc_dma_config_control, DMA_SIZE_32);
	channel_config_set_read_increment(&adc_dma_config_control, false);
	channel_config_set_write_increment(&adc_dma_config_control, false);
	channel_config_set_dreq(&adc_dma_config_control, DREQ_FORCE);
	channel_config_set_chain_to(&adc_dma_config_control, adc_dma_chan_sample);
	channel_config_set_enable(&adc_dma_config_control, true);

	dma_channel_configure(adc_dma_chan_control,
		&adc_dma_config_control,
		&dma_hw->ch[adc_dma_chan_sample].al2_write_addr_trig,
		&audio_buffer_addr,
		1,
		false);

	dma_channel_start(adc_dma_chan_control);

	// Default alarm pool is on core0 (from early sleep_ms). Do not create a core1 pool  -
	// soft-timer IRQs on the DVI encode core break libdvi.
	add_repeating_timer_ms(1, dvi_audio_timer_callback_dma, NULL, &dvi_audio_timer);

	adc_run(true);
}


//
//secondary dvi output loop
//
void core1_main()
{
	printf("core1_main: start\n");
	fflush(stdout);

	if (!core1_dvi_inited) {
		printf("core1_main: dvi_init before\n");
		fflush(stdout);
		dvi0.timing = &DVI_TIMING;
		dvi0.ser_cfg = pico_sms_rgb_conf;
		dvi0.vertical_repeat = DVI_VERTICAL_REPEAT_DEFAULT;
		dvi_init(&dvi0, next_striped_spin_lock_num(), next_striped_spin_lock_num());

		for (uint32_t i = 0; i < DVI_AUDIO_BUFFER_SIZE; i++) {
			dvi_audio_buffer[i].channels[0] = 0;
			dvi_audio_buffer[i].channels[1] = 0;
		}

		dvi_get_blank_settings(&dvi0)->top = 0;
		dvi_get_blank_settings(&dvi0)->bottom = 0;
		dvi_audio_sample_buffer_set(&dvi0, dvi_audio_buffer, DVI_AUDIO_BUFFER_SIZE);
		dvi_set_audio_freq(&dvi0, AUDIO_SAMPLE_RATE, DVI_AUDIO_CTS, 6272);
		config_audio();
		dvi_register_irqs_this_core(&dvi0, DVI_DMA_IRQ);
		core1_dvi_inited = true;
		printf("core1_main: dvi_init after\n");
		fflush(stdout);
	}

	dvi0.vertical_repeat = 1; /* bright line16/12bpp identity*5 + dim LUT16/12bpp (dual-core) */
	dvi_set_scanline_intensity((uint)current_config.intensity);
	dvi_set_scanline(&dvi0, current_config.scanlines);

	while (true) {
		printf("core1_main: HPD wait start\n");
		fflush(stdout);
		while (!gpio_get(HPD_PIN)) {
			tight_loop_contents();
		}
		sleep_ms(50);
		if (!gpio_get(HPD_PIN)) {
			continue;
		}
		printf("core1_main: HPD wait done\n");
		fflush(stdout);

		fill_framebuffer_with_test_pattern();
		boot_logo_init(current_config.boot_logo_enable != 0u);
		printf("core1_main: prefill+dvi_start\n");
		fflush(stdout);
		dvi_sms_prefill(&dvi0, IMAGE_DATA, 3);
		dvi_sms_start(&dvi0);
		printf("core1_main: dvi_is_started=%d enter scanbuf\n", (int)dvi_is_started(&dvi0));
		fflush(stdout);
		dvi_scanbuf_main_12bpp_noqueue_sms(&dvi0, IMAGE_DATA);
		dvi_stop(&dvi0);
	}
}


/*
static inline void flash_adc_program_init(PIO pio, uint sm, uint offset, uint sampleInPin, uint bitsOutPin) {
    pio_sm_config c = flash_adc_program_get_default_config(offset);
    sm_config_set_in_pins(&c, sampleInPin);
    sm_config_set_out_pins(&c, bitsOutPin, 2);
    sm_config_set_set_pins(&c, bitsOutPin, 2);
    pio_gpio_init(pio, bitsOutPin);
    pio_gpio_init(pio, bitsOutPin+1);
    pio_sm_set_consecutive_pindirs(pio, sm, bitsOutPin, 2, true);
    //pio_sm_set_consecutive_pindirs(pio, sm, sampleInPin, 3, false);
    pio_sm_set_consecutive_pindirs(pio, sm, sampleInPin, 3, false);
    //sm_config_set_in_shift(&c, false, false, 3);
    sm_config_set_in_shift(&c, false, false, 2);
    // Initialize and enable the state machine.
    pio_sm_init(pio, sm, offset, &c);
    pio_sm_set_enabled(pio, sm, true);
}
*/

static inline void vsync_detector_program_init(PIO pio, uint sm, uint offset, uint syncInPin) {
    // syncInPin only - vsync_detector.pio SET-pin debug lines are commented out;
    // do not claim a debug GPIO (GP18 is 74HC165 /PL).
    pio_gpio_init(pio, syncInPin);

    pio_sm_config c = vsync_detector_program_get_default_config(offset);
    sm_config_set_in_pins(&c, syncInPin);
    pio_sm_set_consecutive_pindirs(pio, sm, syncInPin, 1, false);
    sm_config_set_jmp_pin(&c, syncInPin);

    sm_config_set_clkdiv(&c, 1);

    // Initialize and enable the state machine.
    pio_sm_init(pio, sm, offset, &c);

    pio_sm_set_jmp_pin(pio, sm, syncInPin);
    
    //pio_sm_set_enabled(pio, sm, true);
}

/*
static inline void hsync_handler_program_init(PIO pio, uint sm, uint offset, uint syncInPin) {


    pio_gpio_init(pio, syncInPin);
    

    pio_sm_config c = hsync_handler_program_get_default_config(offset);
    //sm_config_set_set_pins(&c, outPin, 1);
    //sm_config_set_out_pins(&c, outPin, 1);
    sm_config_set_in_pins(&c, syncInPin);
    //pio_gpio_init(pio, outPin);
    //pio_sm_set_consecutive_pindirs(pio, sm, outPin, 1, true);
    pio_sm_set_consecutive_pindirs(pio, sm, syncInPin, 1, false);
    //sm_config_set_jmp_pin(&c, syncInPin);
    //sm_config_set_clkdiv(&c, 2); // 133/2 = 66.5MHz
    //sm_config_set_clkdiv(&c, 3); 
    //sm_config_set_clkdiv(&c, (DVI_TIMING.bit_clk_khz / sms_clock_pal_khz));
    //sm_config_set_clkdiv(&c, (DVI_TIMING.bit_clk_khz / sms_clock_khz));
    
    sm_config_set_clkdiv(&c, 1);

    //sm_config_set_clkdiv(&c, 1);
    
    // Initialize and enable the state machine.
    pio_sm_init(pio, sm, offset, &c);

    //pio_sm_set_jmp_pin(pio, sm, syncInPin);
    //pio_sm_set_enabled(pio, sm, true);
}
*/

// Merged line+pixel capture (sample + SET mux + old line free-run clkdiv).
static inline void pio_6bpp_color_read_program_init(PIO pio, uint sm, uint offset, uint startPin, uint countPins) {
    pio_sm_config c = pio_6bpp_color_read_program_get_default_config(offset);
    sm_config_set_in_pins(&c, startPin);
    pio_sm_set_consecutive_pindirs(pio, sm, startPin, countPins, false);

    // Left-shift: one 3-bit thermo per channel. Autopush @3 -' DMA -' map SM.
    // (Was autopush @27 packing 3- - 9 therm for core1 LUT.)
    sm_config_set_in_shift(&c, false, true, 3);

    // SPDT mux on SET (3 consecutive GPIOs from SWITCH_R_PIN).
    pio_gpio_init(pio, SWITCH_R_PIN);
    pio_gpio_init(pio, SWITCH_G_PIN);
    pio_gpio_init(pio, SWITCH_B_PIN);
    pio_sm_set_consecutive_pindirs(pio, sm, SWITCH_R_PIN, 3, true);
    sm_config_set_set_pins(&c, SWITCH_R_PIN, 3);

    // Same free-run timebase as the old line SM (pixel SM was clkdiv 1, paced by irq [18]).
    //float clockdiv = (float)(DVI_TIMING.bit_clk_khz / sms_clock_pal_khz) / 2.f;
    float clockdiv = (float)(DVI_TIMING.bit_clk_khz / sms_clock_khz) / 2.f;
    sm_config_set_clkdiv(&c, clockdiv);
    printf("%s: Capture ClockDiv: %f\n", __func__, clockdiv);

    // Do NOT FJOIN_RX here: config_pio preloads Y via TX put+pull.
    // RX join is applied after that preload (see config_pio).
    //sm_config_set_fifo_join(&c, PIO_FIFO_JOIN_RX);

    pio_sm_init(pio, sm, offset, &c);

    // Idle with blue path selected (end of each pixel body).
    pio_sm_exec(pio, sm, pio_encode_set(pio_pins, 0b001));
}

/*
// --- old line-only init (for undo) ---
// static inline void pio_6bpp_color_read_program_init(PIO pio, uint sm, uint offset, uint startPin) {
//     pio_sm_config c = pio_6bpp_color_read_program_get_default_config(offset);
//     //sm_config_set_in_pins(&c, startPin);
//     //pio_sm_set_consecutive_pindirs(pio, sm, startPin, 6, false);
//     //sm_config_set_in_shift(&c, false, true, 6);
//     //sm_config_set_clkdiv(&c, 1);
//     //sm_config_set_clkdiv(&c, (DVI_TIMING.bit_clk_khz / sms_clock_pal_khz));
//     //pio_gpio_init(pio, SWITCH_DRAIN_PIN);
//     //pio_sm_set_consecutive_pindirs(pio, sm, SWITCH_DRAIN_PIN, 1, true);
//     //sm_config_set_set_pins(&c, SWITCH_DRAIN_PIN, 1);
//     //float clockdiv = (float)(DVI_TIMING.bit_clk_khz / sms_clock_pal_khz) / 2.f;
//     float clockdiv = (float)(DVI_TIMING.bit_clk_khz / sms_clock_khz) / 2.f;
//     sm_config_set_clkdiv(&c, clockdiv);
//     printf("%s: Pixel ClockDiv: %f\n", __func__, clockdiv);
//     pio_sm_init(pio, sm, offset, &c);
//     //pio_sm_set_set_pins(pio, sm, SWITCH_DRAIN_PIN, 1);
// }
*/

/*
static inline void pio_6bpp_color_read_line_program_init(PIO pio, uint sm, uint offset) {
    pio_sm_config c = pio_6bpp_color_read_line_program_get_default_config(offset);

    sm_config_set_clkdiv(&c, 1);

    // Initialize and enable the state machine.
    pio_sm_init(pio, sm, offset, &c);

}
*/

/*
// --- old separate pixel SM init (program removed from .pio; kept for undo) ---
static inline void pio_6bpp_color_read_pixel_program_init(PIO pio, uint sm, uint offset, uint startPin, uint countPins) {
    pio_sm_config c = pio_6bpp_color_read_pixel_program_get_default_config(offset);
    sm_config_set_in_pins(&c, startPin);
    pio_sm_set_consecutive_pindirs(pio, sm, startPin, countPins, false);
    sm_config_set_in_shift(&c, false, true, 27);
    pio_gpio_init(pio, SWITCH_R_PIN);
    pio_gpio_init(pio, SWITCH_G_PIN);
    pio_gpio_init(pio, SWITCH_B_PIN);
    pio_sm_set_consecutive_pindirs(pio, sm, SWITCH_R_PIN, 3, true);
    sm_config_set_set_pins(&c, SWITCH_R_PIN, 3);
    sm_config_set_clkdiv(&c, 1.0f);
    sm_config_set_fifo_join(&c, PIO_FIFO_JOIN_RX);
    pio_sm_init(pio, sm, offset, &c);
    pio_sm_exec(pio, sm, pio_encode_set(pio_pins, 0b001));
}
*/


void claim_pio_sm()
{
	pio_sm_claim(vidPIO, sm_vsync);
	//pio_sm_claim(vidPIO, sm_hsync);
    pio_sm_claim(vidPIO, sm_read);
    //pio_sm_claim(vidPIO, sm_map); // old: map on pio0
    pio_sm_claim(mapPIO, sm_map);
    //pio_sm_claim(vidPIO, sm_read_line);
    //pio_sm_claim(vidPIO, sm_read_pixel);
}

void config_pio()
{

    offset_vsync_program = pio_add_program(vidPIO, &vsync_detector_program);
    //offset_hsync_program = pio_add_program(vidPIO, &hsync_handler_program);
    //uint sm_sync = pio_claim_unused_sm(vidPIO, true);
    

    gpio_set_input_enabled(SYNC_IN_PIN, true);

    // PIO pixelReadPIO = pio1;
    offset_read_program = pio_add_program(vidPIO, &pio_6bpp_color_read_program);
    // Map on pio1 @ .origin 2 (DVI serialiser takes pio1 IM 0 -1 later on core1).
    //offset_map_program = pio_add_program(vidPIO, &pio_therm_map_program);
    offset_map_program = pio_add_program(mapPIO, &pio_therm_map_program);
    

    //offset_read_line_program = pio_add_program(vidPIO, &pio_6bpp_color_read_line_program);
    //offset_read_pixel_program = pio_add_program(vidPIO, &pio_6bpp_color_read_pixel_program);

    /*for (uint i=0; i<6; i++) {
        gpio_set_input_enabled(RGB_IN_START_PIN+i, true);
    }*/

    // gpio / program inits first - pio_sm_init clears X/Y/ISR, so preloads must come *after*.
    //pio_6bpp_color_read_pixel_program_init(vidPIO, sm_read_pixel, offset_read_pixel_program, RED_ADC_IN_PIN, ADC_PIN_COUNT);
    //pio_6bpp_color_read_line_program_init(vidPIO, sm_read_line, offset_read_line_program);
    //pio_6bpp_color_read_program_init(vidPIO, sm_read, offset_read_program, RED_ADC_IN_PIN); // old line-only
    pio_6bpp_color_read_program_init(vidPIO, sm_read, offset_read_program, RED_ADC_IN_PIN, ADC_PIN_COUNT);
    //pio_therm_map_program_init(vidPIO, sm_map, offset_map_program);
    pio_therm_map_program_init(mapPIO, sm_map, offset_map_program);

    //hsync_handler_program_init(vidPIO, sm_hsync, offset_hsync_program, SYNC_IN_PIN);
    vsync_detector_program_init(vidPIO, sm_vsync, offset_vsync_program, SYNC_IN_PIN);

    // vsync_detector: ISR = skip-1 (sticky), Y = active lines-1.
    // jmp x-- runs (N+1) times when X starts at N.
    pio_sm_put_blocking(vidPIO, sm_vsync, sms_v_lines_to_skip - 1);
    pio_sm_exec_wait_blocking(vidPIO, sm_vsync, pio_encode_pull(false, true));
    pio_sm_exec_wait_blocking(vidPIO, sm_vsync, pio_encode_mov(pio_isr, pio_osr));
    pio_sm_put_blocking(vidPIO, sm_vsync, scanlines_in_active_area - 1);
    pio_sm_exec_wait_blocking(vidPIO, sm_vsync, pio_encode_pull(false, true));
    pio_sm_exec_wait_blocking(vidPIO, sm_vsync, pio_encode_mov(pio_y, pio_osr));

    // Capture SM: Y = pixels per line - 1 (mov x,y each line; was line SM only)
    // Must preload while TX FIFO still exists (FJOIN_RX steals TX -' put would hang).
    pio_sm_put_blocking(vidPIO, sm_read, pixels_in_scanline - 1);
    pio_sm_exec_wait_blocking(vidPIO, sm_read, pio_encode_pull(false, true));
    pio_sm_exec_wait_blocking(vidPIO, sm_read, pio_encode_mov(pio_y, pio_osr));

    // Now steal TX for deeper RX (old pixel SM had join from init; line SM did the put).
    hw_set_bits(&vidPIO->sm[sm_read].shiftctrl, PIO_SM0_SHIFTCTRL_FJOIN_RX_BITS);
    pio_sm_clear_fifos(vidPIO, sm_read);

    // Map SM: autopull feeds OSR from TX; no preload.
    pio_sm_clear_fifos(mapPIO, sm_map);

    //PIO adcPIO = pio1;
    //uint offset_flashadc = pio_add_program(adcPIO, &flash_adc_program);

 /*   uint sm_flashadc_blue = pio_claim_unused_sm(adcPIO, true);

    flash_adc_program_init(adcPIO, sm_flashadc_blue, offset_flashadc, BLUE_ADC_IN_PIN, BLUE_ADC_OUT_PIN);
    gpio_set_input_enabled(BLUE_ADC_IN_PIN, true);
    gpio_set_input_enabled(BLUE_ADC_IN_PIN+1, true);
    gpio_set_input_enabled(BLUE_ADC_IN_PIN+2, true);

    uint sm_flashadc_grn = pio_claim_unused_sm(adcPIO, true);
    flash_adc_program_init(adcPIO, sm_flashadc_grn, offset_flashadc, GREEN_ADC_IN_PIN, GREEN_ADC_OUT_PIN);
    gpio_set_input_enabled(GREEN_ADC_IN_PIN, true);
    gpio_set_input_enabled(GREEN_ADC_IN_PIN+1, true);
    gpio_set_input_enabled(GREEN_ADC_IN_PIN+2, true);*/
    
    /*pio_sm_claim(adcPIO, sm_flashadc_red);
    flash_adc_program_init(adcPIO, sm_flashadc_red, offset_flashadc, RED_ADC_IN_PIN+1, RED_ADC_OUT_PIN);
    gpio_set_input_enabled(RED_ADC_IN_PIN, true);
    gpio_set_input_enabled(RED_ADC_IN_PIN+1, true);
    gpio_set_input_enabled(RED_ADC_IN_PIN+2, true);*/

}




void claim_dma()
{
	for(uint32_t c = 0; c < 12; c++) {
		dma_channel_cleanup(c);
    	dma_channel_unclaim(c);
	}

	// DVI / audio claim later via claim_unused. Prefer low numbers for video (higher prio).
	// Order: map_in (capture drain) first, then FB fill - lower ch # = higher bus prio.
    dma_chan_map_in = dma_claim_unused_channel(true);
    //dma_chan_map_in_reset = dma_claim_unused_channel(true); // old count-chain reloader
    dma_chan_capture = dma_claim_unused_channel(true);
    //dma_chan_reset = dma_claim_unused_channel(true); // old write_addr chain reloader
    
    printf("%s: dma_chan_map_in: %d\n", __func__, dma_chan_map_in);
    //printf("%s: dma_chan_map_in_reset: %d\n", __func__, dma_chan_map_in_reset);
    printf("%s: dma_chan_capture (FB): %d\n", __func__, dma_chan_capture);
    //printf("%s: dma_chan_reset: %d\n", __func__, dma_chan_reset);
}

void config_dma()
{
    // Path: capture RX --map_in--> map TX; map RX --capture--> IMAGE_DATA (1 byte/pixel).
    //
    // Policy A: one-shot per field. No end-of-count chain reload.
    // Each accepted V (PIO irq 1) aborts + rearms both channels from IMAGE_DATA base.
    //
    // --- previous count-chain reload (undo) ---
    // TRANS_COUNT writes set RELOAD; reloaders re-triggered via al1/al2 aliases.
    // Do NOT use multi-word control transfers with address increment.

    // --- Relay: capture RX -' map TX ---
    // PIO RX/TX FIFOs are always 32-bit entries (autopush@3 still pushes a full
    // word with data in the low bits). DMA_SIZE_8 would NOT match FIFO access.
    // Counts: CAPTURE_SAMPLES_PER_FRAME = pixels*3; FB bytes = pixels.
    dma_channel_config c_in = dma_channel_get_default_config(dma_chan_map_in);
    channel_config_set_transfer_data_size(&c_in, DMA_SIZE_32);
    channel_config_set_read_increment(&c_in, false);
    channel_config_set_write_increment(&c_in, false);
    channel_config_set_dreq(&c_in, pio_get_dreq(vidPIO, sm_read, false));
    // channel_config_set_chain_to(&c_in, dma_chan_map_in_reset); // old continuous wrap
    channel_config_set_chain_to(&c_in, dma_chan_map_in); // self = no chain (one-shot)
    channel_config_set_enable(&c_in, true);
    dma_channel_configure(
        dma_chan_map_in,
        &c_in,
        &mapPIO->txf[sm_map],
        &vidPIO->rxf[sm_read],
        CAPTURE_SAMPLES_PER_FRAME,
        false
    );

    // --- old map_in count reloader (undo) ---
    // dma_channel_config c_in_rst = dma_channel_get_default_config(dma_chan_map_in_reset);
    // ... writes al1_transfer_count_trig from map_in_transfer_count ...

    // --- FB: map RX -> IMAGE_DATA (8-bit pixels; each PIO FIFO pop is 32-bit with data in [5:0]) ---
    dma_channel_config c = dma_channel_get_default_config(dma_chan_capture);
    channel_config_set_transfer_data_size(&c, DMA_SIZE_8);
    channel_config_set_read_increment(&c, false);
    channel_config_set_write_increment(&c, true);
    channel_config_set_dreq(&c, pio_get_dreq(mapPIO, sm_map, false));
    channel_config_set_chain_to(&c, dma_chan_capture); // self = no chain (one-shot)
    channel_config_set_enable(&c, true);
    dma_channel_configure(
        dma_chan_capture,
        &c,
        IMAGE_DATA,
        &mapPIO->rxf[sm_map],
        IMAGE_SIZE_BYTES,
        false
    );

    // --- old FB write_addr reloader (undo) ---
    // dma_channel_config c_reset = ... al2_write_addr_trig from IMAGE_DATA_ADDRESS ...
}

// V-locked frame arm: accepted CSYNC V (vsync SM irq 1) -' rebase DMA + clear pack state.
// Must finish before first line samples (rest of V tip + first H - tens of -s).
static void __not_in_flash_func(frame_arm_isr)(void)
{
    if (!pio_interrupt_get(vidPIO, 1)) {
        return;
    }
    pio_interrupt_clear(vidPIO, 1);
    // Drop any stale line start from a previous partial field.
    pio_interrupt_clear(vidPIO, 0);

    // SM is on wait-1-gpio after V; stuff skip into sticky ISR before skiplines.
    pio_sm_put(vidPIO, sm_vsync, (uint32_t)sms_v_lines_to_skip - 1u);
    pio_sm_exec(vidPIO, sm_vsync, pio_encode_pull(false, false));
    pio_sm_exec(vidPIO, sm_vsync, pio_encode_mov(pio_isr, pio_osr));

    // Stop sample traffic while FIFOs / shift state are reset.
    pio_sm_set_enabled(vidPIO, sm_read, false);
    pio_sm_set_enabled(mapPIO, sm_map, false);

    dma_channel_abort(dma_chan_map_in);
    dma_channel_abort(dma_chan_capture);

    // Capture: clear partial autopush ISR; keep Y (pixels-1); PC -' wait irq 0.
    pio_sm_restart(vidPIO, sm_read);
    pio_sm_clear_fifos(vidPIO, sm_read);
    pio_sm_exec(vidPIO, sm_read, pio_encode_jmp(offset_read_program));

    // Map: full re-init so 6-bit pixel phase is clean (partial frame must not stick).
    pio_therm_map_program_init(mapPIO, sm_map, offset_map_program);
    pio_sm_clear_fifos(mapPIO, sm_map);

    // One-shot full-frame transfers from IMAGE_DATA[0].
    dma_channel_set_trans_count(dma_chan_map_in, CAPTURE_SAMPLES_PER_FRAME, true);
    dma_channel_set_write_addr(dma_chan_capture, IMAGE_DATA, false);
    dma_channel_set_trans_count(dma_chan_capture, IMAGE_SIZE_BYTES, true);

    // Map before capture so TX is already pulling when samples arrive.
    pio_sm_set_enabled(mapPIO, sm_map, true);
    pio_sm_set_enabled(vidPIO, sm_read, true);

    frame_arm_count++;
}

void frame_arm_irq_init(void)
{
    // irq set 1 in vsync_detector -' pis_interrupt1 -' PIO0_IRQ_0
    pio_set_irq0_source_enabled(vidPIO, pis_interrupt1, true);
    irq_set_exclusive_handler(PIO0_IRQ_0, frame_arm_isr);
    irq_set_enabled(PIO0_IRQ_0, true);
}


/*
// FLASH stuff lifted from pico examples
// This function will be called when it's safe to call flash_range_erase
static void call_flash_range_erase(void *param) {
    uint32_t offset = (uint32_t)param;
    
    //printf("erasing %08X\n", offset);
    flash_range_erase(offset, FLASH_SECTOR_SIZE);
}

// This function will be called when it's safe to call flash_range_program
static void call_flash_range_program(void *param) {
    uint32_t offset = ((uintptr_t*)param)[0];
    const uint8_t *data = (const uint8_t *)((uintptr_t*)param)[1];
    
    //printf("programming %08X\n", offset);
    flash_range_program(offset, data, FLASH_PAGE_SIZE);
}

void read_flash()
{
    memcpy(config, nvdata, FLASH_PAGE_SIZE);
    //printf("read flash\n");
}

void write_flash()
{
    //printf("writing flash\n");

    uint32_t ints = save_and_disable_interrupts();

    int rc; 
    rc = flash_safe_execute(call_flash_range_erase, (void*)FLASH_TARGET_OFFSET, UINT32_MAX);
    hard_assert(rc == PICO_OK);
    
    //printf("erased flash\n");

    uintptr_t params[] = { FLASH_TARGET_OFFSET, (uintptr_t)config};
    rc = flash_safe_execute(call_flash_range_program, params, UINT32_MAX);
    hard_assert(rc == PICO_OK);

    //printf("programmed flash\n");
    
    restore_interrupts(ints);
}
*/

struct erase_params {
    uint32_t offset;
    uint32_t len;
};

struct program_params {
    uint32_t offset;
    //const uint8_t *data;
    void *data;
    uint32_t len;
};

static void safe_erase_callback(void * param)
{
    struct erase_params *e = (struct erase_params*) param;
    //printf("Safetly erasing %u bytes from 0x%08X\n", e->len, e->offset);
    flash_range_erase(e->offset, e->len);
}

static void safe_program_callback(void * param)
{
    struct program_params *p = (struct program_params *) param;

    //printf("Safetly copying %u bytes from 0x%08X\n", p->len, p->offset);
    flash_range_program(p->offset, p->data, p->len);
}


Config current_config;

#define CONFIG_TXT_PATH "0:/config.txt"
#define CONFIG_TXT_MAX  1536

static bool config_intensity_from_file;

static uint32_t clamp_intensity_pct(uint32_t v)
{
	if (v > 100u) {
		v = 100u;
	}
	/* Snap down to 10% steps (0,10,...,100). */
	return (v / 10u) * 10u;
}

/* Signed mV adj for flash-ADC step offset / black-ref lift: -100..+100, step 10. */
static int32_t clamp_mv_adj(int32_t v)
{
	if (v > 100) {
		v = 100;
	} else if (v < -100) {
		v = -100;
	}
	if (v >= 0) {
		return (v / 10) * 10;
	}
	return -((-v / 10) * 10);
}

static uint32_t clamp_sync_level_pct(uint32_t v)
{
	if (v > 100u) {
		v = 100u;
	}
	return (v / 5u) * 5u;
}

static uint32_t clamp_boot_logo_enable(uint32_t v)
{
	return v ? 1u : 0u;
}

/* Base FLASH_ADC_STEP_MV (200) + config offset; keep a sane positive step. */
static int32_t flash_adc_effective_step_mv(void)
{
	int32_t step = (int32_t)FLASH_ADC_STEP_MV + current_config.flash_adc_step_mv;
	if (step < 10) {
		step = 10;
	}
	if (step > 400) {
		step = 400;
	}
	return step;
}

/* Base BLACK_REF_LIFT_MV_LEGACY (100) + config offset. */
static int32_t black_ref_effective_lift_mv(void)
{
	return (int32_t)BLACK_REF_LIFT_MV_LEGACY + current_config.black_ref_lift_mv;
}

static void config_migrate_grey_mode(void)
{
	/* Legacy mode 4=Grey: Solid + intensity 70 (flat ~0x0555). No invert. */
	if (current_config.scanlines == 4u) {
		current_config.scanlines = 3u;
		if (!config_intensity_from_file) {
			current_config.intensity = 70u;
		}
	}
}

static void config_apply_defaults(void)
{
	memset(&current_config, 0, sizeof(Config));
	current_config.identifier = (uint32_t)CONFIG_IDENTIFIER;
	current_config.version = (uint32_t)CONFIG_VERSION;
	/* Boot default: PAL60/NTSC builds => 60Hz; PAL => 50Hz. */
#if defined(VIDEO_MODE_PAL)
	current_config.ntsc_pal_toggle = 0u;
#else
	current_config.ntsc_pal_toggle = 1u;
#endif
	current_config.scanlines = 0; /* off */
	current_config.intensity = 50u; /* medium effect strength */
	current_config.flash_adc_step_mv = 0;
	current_config.black_ref_lift_mv = 0;
	current_config.sync_level_pct = 30u;
	current_config.boot_logo_enable = 1u;
	config_intensity_from_file = false;
}

static void config_clamp_values(void)
{
	config_migrate_grey_mode();
	if (current_config.scanlines > 7u) {
		current_config.scanlines = 0u;
	}
	current_config.ntsc_pal_toggle = current_config.ntsc_pal_toggle ? 1u : 0u;
	current_config.intensity = clamp_intensity_pct(current_config.intensity);
	current_config.flash_adc_step_mv = clamp_mv_adj(current_config.flash_adc_step_mv);
	current_config.black_ref_lift_mv = clamp_mv_adj(current_config.black_ref_lift_mv);
	current_config.sync_level_pct = clamp_sync_level_pct(current_config.sync_level_pct);
	current_config.boot_logo_enable = clamp_boot_logo_enable(current_config.boot_logo_enable);
}

/* Trim in place; returns pointer into buf. */
static char *config_trim(char *s)
{
	while (*s == ' ' || *s == '\t' || *s == '\r') {
		s++;
	}
	char *end = s + strlen(s);
	while (end > s && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n')) {
		*--end = '\0';
	}
	return s;
}

static void config_apply_key(const char *key, const char *val)
{
	if (strcmp(key, "scanlines") == 0) {
		unsigned long v = strtoul(val, NULL, 10);
		if (v <= 7u) {
			current_config.scanlines = (uint32_t)v;
		}
		return;
	}
	if (strcmp(key, "intensity") == 0) {
		unsigned long v = strtoul(val, NULL, 10);
		current_config.intensity = clamp_intensity_pct((uint32_t)v);
		config_intensity_from_file = true;
		return;
	}
	/* cfg_ver: ignored if present in older config.txt (no gating). */
	if (strcmp(key, "cfg_ver") == 0) {
		return;
	}
	if (strcmp(key, "rate") == 0) {
		unsigned long v = strtoul(val, NULL, 10);
		if (v == 50u) {
			current_config.ntsc_pal_toggle = 0u;
		} else if (v == 60u) {
			current_config.ntsc_pal_toggle = 1u;
		}
		return;
	}
	if (strcmp(key, "ntsc_pal") == 0 || strcmp(key, "ntsc_pal_toggle") == 0) {
		unsigned long v = strtoul(val, NULL, 10);
		current_config.ntsc_pal_toggle = v ? 1u : 0u;
		return;
	}
	if (strcmp(key, "flash_adc_step_mv") == 0) {
		current_config.flash_adc_step_mv = clamp_mv_adj((int32_t)strtol(val, NULL, 10));
		return;
	}
	if (strcmp(key, "black_ref_lift_mv") == 0) {
		current_config.black_ref_lift_mv = clamp_mv_adj((int32_t)strtol(val, NULL, 10));
		return;
	}
	if (strcmp(key, "sync_level_pct") == 0 || strcmp(key, "sync_level") == 0) {
		current_config.sync_level_pct = clamp_sync_level_pct((uint32_t)strtoul(val, NULL, 10));
		return;
	}
	if (strcmp(key, "boot_logo") == 0 || strcmp(key, "boot_logo_enable") == 0) {
		current_config.boot_logo_enable = clamp_boot_logo_enable((uint32_t)strtoul(val, NULL, 10));
		return;
	}
	/* Unknown keys ignored. */
}

static void config_parse_buffer(char *buf)
{
	char *line = buf;
	while (line && *line) {
		char *nl = strchr(line, '\n');
		if (nl) {
			*nl = '\0';
		}
		char *s = config_trim(line);
		if (*s && *s != '#') {
			char *eq = strchr(s, '=');
			if (eq) {
				*eq = '\0';
				char *key = config_trim(s);
				char *val = config_trim(eq + 1);
				/* Strip optional trailing comment on value. */
				char *hash = strchr(val, '#');
				if (hash) {
					*hash = '\0';
					val = config_trim(val);
				}
				if (*key) {
					config_apply_key(key, val);
				}
			}
		}
		line = nl ? (nl + 1) : NULL;
	}
}

static bool config_read_file(void)
{
	FIL fil;
	FRESULT fr = f_open(&fil, CONFIG_TXT_PATH, FA_READ);
	if (fr != FR_OK) {
		printf("load_config: config.txt open failed (%d)\n", (int)fr);
		return false;
	}

	char buf[CONFIG_TXT_MAX];
	UINT br = 0;
	fr = f_read(&fil, buf, sizeof(buf) - 1u, &br);
	f_close(&fil);
	if (fr != FR_OK) {
		printf("load_config: config.txt read failed (%d)\n", (int)fr);
		return false;
	}
	buf[br] = '\0';
	config_parse_buffer(buf);
	config_clamp_values();
	return true;
}

static bool config_write_file(void)
{
	FIL fil;
	FRESULT fr = f_open(&fil, CONFIG_TXT_PATH, FA_WRITE | FA_CREATE_ALWAYS);
	if (fr != FR_OK) {
		printf("save_config: config.txt open failed (%d)\n", (int)fr);
		return false;
	}

	char out[CONFIG_TXT_MAX];
	int n = snprintf(out, sizeof(out),
		"# RGBlast SMS settings\n"
		"# Edit on the USB drive.\n"
		"# scanlines: 0=Off 1=RGB6 Dim 2=RGB6 Luma 3=Solid 5=RGB12 Dim 6=RGB12 Luma 7=Blend\n"
		"# (legacy 4=Grey -> Solid + intensity 70)\n"
		"scanlines=%lu\n"
		"# intensity: effect strength 0..100 step 10 (100=darkest, 0=no effect; Solid: black..white)\n"
		"intensity=%lu\n"
		"# rate: 50 or 60  (also accepts ntsc_pal=0|1)\n"
		"rate=%u\n"
		"# flash_adc_step_mv: offset to base 200 mV flash-ADC step; -100..+100 step 10 (default 0)\n"
		"flash_adc_step_mv=%ld\n"
		"# black_ref_lift_mv: offset to base 100 mV black lift; -100..+100 step 10 (default 0 -> 100 mV)\n"
		"black_ref_lift_mv=%ld\n"
		"# sync_level_pct: CSYNC comparator PWM position lo->hi band; 0..100 step 5 (default 30)\n"
		"sync_level_pct=%u\n"
		"# boot_logo: 1=show splash on HDMI connect, 0=skip (default 1)\n"
		"boot_logo=%u\n",
		(unsigned long)current_config.scanlines,
		(unsigned long)current_config.intensity,
		current_config.ntsc_pal_toggle ? 60u : 50u,
		(long)current_config.flash_adc_step_mv,
		(long)current_config.black_ref_lift_mv,
		(unsigned)current_config.sync_level_pct,
		(unsigned)current_config.boot_logo_enable);
	if (n <= 0 || (size_t)n >= sizeof(out)) {
		f_close(&fil);
		printf("save_config: format failed\n");
		return false;
	}

	UINT bw = 0;
	fr = f_write(&fil, out, (UINT)n, &bw);
	FRESULT fc = f_close(&fil);
	if (fr != FR_OK || bw != (UINT)n || fc != FR_OK) {
		printf("save_config: config.txt write failed (fr=%d bw=%u/%d fc=%d)\n",
			(int)fr, (unsigned)bw, n, (int)fc);
		return false;
	}
	return true;
}

static bool config_mount_writable(void)
{
	if (flash_fat_is_mounted()) {
		flash_fat_set_writable(true);
		return true;
	}
	if (flash_fat_mount(true)) {
		return true;
	}
	printf("load_config: FatFS mount failed - trying format\n");
	return flash_fat_ensure_formatted();
}

/* Boot / non-paused save: FatFS via flash_safe_execute (core1 not up yet). */
bool save_config(void)
{
	printf("%s: Saving Config -> config.txt\n", __func__);
	bool owned = !flash_fat_is_mounted();
	if (owned && !config_mount_writable()) {
		printf("%s: FatFS unavailable\n", __func__);
		return false;
	}
	bool ok = config_write_file();
	if (owned) {
		flash_fat_unmount();
	}
	if (ok) {
		printf("%s: Config Saved: scanlines=%lu intensity=%lu rate=%u\n",
			__func__,
			(unsigned long)current_config.scanlines,
			(unsigned long)current_config.intensity,
			current_config.ntsc_pal_toggle ? 60u : 50u);
	}
	return ok;
}

/* Core1 already parked in RAM tight_loop (pause state 2). Do NOT use
 * flash_safe_execute - core1 has no flash_safe_execute_core_init (breaks audio).
 * FatFS writes use flash_fat_set_direct_program (IRQ-masked flash_range_*). */
bool save_config_dvi_paused(void)
{
	printf("%s: Saving Config (dvi stopped) -> config.txt\n", __func__);
	flash_fat_set_direct_program(true);

	bool owned = !flash_fat_is_mounted();
	bool ok = false;
	if (owned) {
		ok = flash_fat_mount(true);
		if (!ok) {
			printf("%s: FatFS mount failed - trying format\n", __func__);
			ok = flash_fat_ensure_formatted();
		}
	} else {
		flash_fat_set_writable(true);
		ok = true;
	}

	if (ok) {
		ok = config_write_file();
		if (owned) {
			flash_fat_unmount();
		}
	}

	flash_fat_set_direct_program(false);

	if (ok) {
		printf("%s: Config Saved: scanlines=%lu intensity=%lu rate=%u\n",
			__func__,
			(unsigned long)current_config.scanlines,
			(unsigned long)current_config.intensity,
			current_config.ntsc_pal_toggle ? 60u : 50u);
	} else {
		printf("%s: Failed to save config.txt\n", __func__);
	}
	return ok;
}

#ifdef VIDEO_MODE_NTSC
bool current_ntsc = true;
#endif
#ifdef VIDEO_MODE_PAL
bool current_ntsc = false;
#endif
#ifdef VIDEO_MODE_PAL60
bool current_ntsc = true;
#endif

volatile uint16_t sms_v_lines_to_skip =
#ifdef VIDEO_MODE_PAL
    sms_v_lines_to_skip_pal;
#else
    sms_v_lines_to_skip_ntsc;
#endif


void load_config(void)
{
	config_apply_defaults();

	bool owned = !flash_fat_is_mounted();
	bool mounted = true;
	if (owned) {
		mounted = config_mount_writable();
	} else {
		flash_fat_set_writable(true);
	}

	if (!mounted) {
		printf("load_config: FatFS unavailable - using defaults (scanlines=%lu intensity=%lu rate=%u)\n",
			(unsigned long)current_config.scanlines,
			(unsigned long)current_config.intensity,
			current_config.ntsc_pal_toggle ? 60u : 50u);
		return;
	}

	if (config_read_file()) {
		printf("load_config: loaded config.txt scanlines=%lu intensity=%lu rate=%u\n",
			(unsigned long)current_config.scanlines,
			(unsigned long)current_config.intensity,
			current_config.ntsc_pal_toggle ? 60u : 50u);
		if (owned) {
			flash_fat_unmount();
		}
		return;
	}

	/* Missing/corrupt config.txt: keep apply_defaults (scanlines=0) and write a fresh file. */
	printf("load_config: no config.txt - defaults scanlines=%lu intensity=%lu rate=%u\n",
		(unsigned long)current_config.scanlines,
		(unsigned long)current_config.intensity,
		current_config.ntsc_pal_toggle ? 60u : 50u);

	if (config_write_file()) {
		printf("load_config: wrote config.txt scanlines=%lu intensity=%lu rate=%u\n",
			(unsigned long)current_config.scanlines,
			(unsigned long)current_config.intensity,
			current_config.ntsc_pal_toggle ? 60u : 50u);
	} else {
		printf("load_config: failed to write config.txt\n");
	}

	if (owned) {
		flash_fat_unmount();
	}
}

void dma_start()
{
    // V-locked: first accepted V (frame_arm_isr) starts both channels.
    // dma_channel_start(dma_chan_map_in);
    // dma_channel_start(dma_chan_capture);
}

void dma_stop()
{
    dma_channel_abort(dma_chan_map_in);
    //dma_channel_abort(dma_chan_map_in_reset);
    dma_channel_abort(dma_chan_capture);
    //dma_channel_abort(dma_chan_reset);
}

void pio_start()
{
    //pio_sm_set_enabled(vidPIO, sm_hsync, true);
    // Map before capture so TX is already pulling when samples arrive.
    //pio_sm_set_enabled(vidPIO, sm_map, true);
    pio_sm_set_enabled(mapPIO, sm_map, true);
    pio_sm_set_enabled(vidPIO, sm_vsync, true);

    //pio_sm_set_enabled(vidPIO, sm_read_pixel, true);
    //pio_sm_set_enabled(vidPIO, sm_read_line, true);
    pio_sm_set_enabled(vidPIO, sm_read, true);
}

void pio_stop()
{

	//stop and reset pios
	pio_set_sm_mask_enabled(vidPIO, 0b1111, false);
	pio_sm_set_enabled(mapPIO, sm_map, false);

	pio_clear_instruction_memory(vidPIO);
	// Do not clear all of pio1 - DVI serialiser lives there. Only remove map.
    
	pio_interrupt_clear(vidPIO, 0);
	pio_interrupt_clear(vidPIO, 1);
	pio_interrupt_clear(vidPIO, 2);
	pio_interrupt_clear(vidPIO, 3);
	pio_interrupt_clear(vidPIO, 4);
	pio_interrupt_clear(vidPIO, 5);
	pio_interrupt_clear(vidPIO, 6);	
	pio_interrupt_clear(vidPIO, 7);

    
	//pio_sm_clear_fifos(vidPIO, sm_read_pixel);
	//pio_sm_clear_fifos(vidPIO, sm_read_line);
	pio_sm_clear_fifos(vidPIO, sm_read);
	pio_sm_clear_fifos(mapPIO, sm_map);
	//pio_sm_clear_fifos(vidPIO, sm_hsync);
	pio_sm_clear_fifos(vidPIO, sm_vsync);

	//pio_remove_program(vidPIO, &pio_6bpp_color_read_pixel_program, offset_read_pixel_program);
	//pio_remove_program(vidPIO, &pio_6bpp_color_read_line_program, offset_read_line_program);
	pio_remove_program(vidPIO, &pio_6bpp_color_read_program, offset_read_program);
	//pio_remove_program(vidPIO, &pio_therm_map_program, offset_map_program);
	pio_remove_program(mapPIO, &pio_therm_map_program, offset_map_program);
	//pio_remove_program(vidPIO, &hsync_handler_program, offset_hsync_program);
	pio_remove_program(vidPIO, &vsync_detector_program, offset_vsync_program);

}




static void apply_video_rate(bool ntsc, bool mark_dirty)
{
    current_ntsc = ntsc;
    current_config.ntsc_pal_toggle = current_ntsc;
    /* Live L/R: pin + skip only; no printf on the dim-encode critical path. */
    if (current_ntsc) {
        gpio_put(NTSC_PAL_PIN, VDP_NTSC_MODE);
        sms_v_lines_to_skip = sms_v_lines_to_skip_ntsc;
    } else {
        gpio_put(NTSC_PAL_PIN, VDP_PAL_MODE);
        sms_v_lines_to_skip = sms_v_lines_to_skip_pal;
    }
    if (mark_dirty) {
        scanline_cfg_dirty = true;
        scanline_cfg_dirty_at = time_us_32();
        printf("video: rate %s\n", current_ntsc ? "60Hz" : "50Hz");
    }
}

void toggle_ntsc_pal_mode()
{
    apply_video_rate(!current_ntsc, true);
}

/* Menu cycle: Off, RGB6 Dim, RGB6 Luma, Solid, RGB12 Dim, RGB12 Luma, Blend. */
static const uint8_t scanline_menu_modes[] = { 0u, 1u, 2u, 3u, 5u, 6u, 7u };
#define SCANLINE_MENU_MODE_COUNT (sizeof(scanline_menu_modes) / sizeof(scanline_menu_modes[0]))

static uint32_t scanline_menu_index(uint32_t mode)
{
	for (uint i = 0; i < SCANLINE_MENU_MODE_COUNT; i++) {
		if (scanline_menu_modes[i] == mode) {
			return i;
		}
	}
	/* Legacy Grey (4) sits where Solid is; unknown -> Off. */
	if (mode == 4u) {
		return 3u;
	}
	return 0u;
}

static uint32_t scanline_cycle_mode(uint32_t mode, int dir)
{
	uint32_t idx = scanline_menu_index(mode);
	int n = (int)SCANLINE_MENU_MODE_COUNT;
	int next = ((int)idx + dir) % n;
	if (next < 0) {
		next += n;
	}
	return scanline_menu_modes[next];
}

static const char *scanline_mode_name(uint32_t mode)
{
    switch (mode) {
    case 1: return "RGB6 Dim";
    case 2: return "RGB6 Luma";
    case 3: return "Solid";
    case 4: return "Solid"; /* legacy Grey label suppressed */
    case 5: return "RGB12 Dim";
    case 6: return "RGB12 Luma";
    case 7: return "Blend";
    default: return "Off";
    }
}

static void scanline_badge_text(uint32_t mode, char *buf, size_t buf_len)
{
    snprintf(buf, buf_len, "Scanline: < %s >", scanline_mode_name(mode));
}

static void show_scanline_badge(uint32_t mode, bool menu)
{
    char text[BOOT_LOGO_NCHARS + 1];
    scanline_badge_text(mode, text, sizeof(text));
    if (menu) {
        status_osd_show_menu(text);
    } else {
        status_osd_show(text);
    }
}
#define MENU_IDX_SCANLINE   0u
#define MENU_IDX_INTENSITY  1u
#ifdef VIDEO_MODE_PAL60
#define MENU_IDX_FRAMERATE  2u
#define MENU_IDX_FLASH_ADC  3u
#define MENU_IDX_BLACK_LIFT 4u
#define MENU_IDX_SYNC_LEVEL 5u
#define MENU_IDX_BOOT_LOGO  6u
#define MENU_IDX_RESET      7u
#define MENU_ITEM_COUNT     8u
#else
#define MENU_IDX_FLASH_ADC  2u
#define MENU_IDX_BLACK_LIFT 3u
#define MENU_IDX_SYNC_LEVEL 4u
#define MENU_IDX_BOOT_LOGO  5u
#define MENU_IDX_RESET      6u
#define MENU_ITEM_COUNT     7u
#endif

static void format_mv_adj(int32_t v, char *buf, size_t buflen)
{
	/* Always show sign: +0mV / +20mV / -10mV */
	if (v >= 0) {
		snprintf(buf, buflen, "+%ldmV", (long)v);
	} else {
		snprintf(buf, buflen, "-%ldmV", (long)(-v));
	}
}

static void format_menu_item(uint32_t item, uint32_t scanline, uint32_t intensity,
                             bool ntsc, char *text, size_t text_len)
{
	char mvbuf[12];
	if (item == MENU_IDX_INTENSITY) {
		snprintf(text, text_len, "Intensity: < %lu%% >", (unsigned long)intensity);
	}
#ifdef VIDEO_MODE_PAL60
	else if (item == MENU_IDX_FRAMERATE) {
		snprintf(text, text_len, "Framerate: < %s >", ntsc ? "60Hz" : "50Hz");
	}
#endif
	else if (item == MENU_IDX_FLASH_ADC) {
		format_mv_adj(current_config.flash_adc_step_mv, mvbuf, sizeof(mvbuf));
		snprintf(text, text_len, "ADC Step: < %s >", mvbuf);
	} else if (item == MENU_IDX_BLACK_LIFT) {
		format_mv_adj(current_config.black_ref_lift_mv, mvbuf, sizeof(mvbuf));
		snprintf(text, text_len, "Black Lift: < %s >", mvbuf);
	} else if (item == MENU_IDX_SYNC_LEVEL) {
		snprintf(text, text_len, "Sync Level: < %u%% >",
			(unsigned)current_config.sync_level_pct);
	} else if (item == MENU_IDX_BOOT_LOGO) {
		snprintf(text, text_len, "Boot Logo: < %s >",
			current_config.boot_logo_enable ? "On" : "Off");
	} else if (item == MENU_IDX_RESET) {
		snprintf(text, text_len, "Reset To Default");
	} else {
		snprintf(text, text_len, "Scanline: < %s >", scanline_mode_name(scanline));
	}
}

/* Last formatted menu body (no ^ prefix) - skip Up/Down OSD work if unchanged. */
static char menu_osd_body_last[BOOT_LOGO_NCHARS + 1];

static bool menu_osd_body_eq(const char *text)
{
    const char *a = text ? text : "";
    const char *b = menu_osd_body_last;
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static void menu_osd_body_store(const char *text)
{
    size_t i = 0;
    if (!text) {
        menu_osd_body_last[0] = 0;
        return;
    }
    for (; text[i] && i < BOOT_LOGO_NCHARS; i++) {
        menu_osd_body_last[i] = text[i];
    }
    menu_osd_body_last[i] = 0;
}

static void show_menu_item(uint32_t item, uint32_t scanline, uint32_t intensity, bool ntsc)
{
    char text[BOOT_LOGO_NCHARS + 1];
    format_menu_item(item, scanline, intensity, ntsc, text, sizeof(text));
    /* Skip unchanged: avoids glyph rewrite starving encode when L/R lands on same label. */
    if (menu_osd_body_eq(text)) {
        return;
    }
    menu_osd_body_store(text);
    status_osd_show_menu(text);
}

/* First open: stash text; quiet/vblank tick runs status_osd_menu_open_step().
 * Returns true if badge rebuild is needed (caller may black-mask underrun). */
static bool begin_menu_item(uint32_t item, uint32_t scanline, uint32_t intensity, bool ntsc)
{
    char text[BOOT_LOGO_NCHARS + 1];
    format_menu_item(item, scanline, intensity, ntsc, text, sizeof(text));
    menu_osd_body_store(text);
    return status_osd_menu_open_begin(text);
}

/* Set by live L/R intensity or scanline-mode change; Dim/Luma LUT on next vblank. */
static bool intensity_lut_rebuild_pending = false;

static void apply_scanline_mode(uint32_t mode, bool refresh_menu, bool mark_dirty)
{
    if (mode == 4u) {
        mode = 3u; /* legacy Grey -> Solid */
    }
    if (mode > 7u) {
        mode = 0u;
    }
    /* Hot path (menu L/R): mode word only - no sync LUT rebuild, no OSD glyphs.
     * Dim/Luma table refresh joins intensity_lut_rebuild_pending on vblank. */
    current_config.scanlines = mode;
    dvi_set_scanline_live(&dvi0, current_config.scanlines);
    if (mode == 1u || mode == 2u || mode == 5u || mode == 6u || mode == 7u) {
        intensity_lut_rebuild_pending = true;
    }
    if (mark_dirty) {
        scanline_cfg_dirty = true;
        scanline_cfg_dirty_at = time_us_32();
        printf("%s: scanlines %s\n", __func__, scanline_mode_name(current_config.scanlines));
    }
    if (refresh_menu && status_osd_menu_is_active()) {
        show_scanline_badge(current_config.scanlines, true);
    } else if (!status_osd_menu_is_active()) {
        show_scanline_badge(current_config.scanlines, false);
    }
}


static void apply_scanline_intensity(uint32_t pct, bool refresh_menu, bool mark_dirty)
{
    pct = clamp_intensity_pct(pct);
    current_config.intensity = pct;
    /* Hot path: Solid flat only. Full Dim/Luma LUT rebuild deferred to vblank
     * (same class as scanline L/R - avoid starving encode on APPLY tick). */
    dvi_set_scanline_intensity_live((uint)pct);
    /* Always defer Dim/Luma LUT rebuild to vblank (pre skip-if-current behaviour). */
    intensity_lut_rebuild_pending = true;
    if (mark_dirty) {
        scanline_cfg_dirty = true;
        scanline_cfg_dirty_at = time_us_32();
        printf("%s: intensity %lu%%\n", __func__, (unsigned long)pct);
    }
    (void)refresh_menu;
}


static void reapply_flash_adc_from_config(void);
static void reapply_csync_from_config(void);
/* One-shot: restore all config defaults and apply live (scanline/PWM/rate). */
static void reset_all_settings_to_defaults(void)
{
	config_apply_defaults();
	apply_scanline_mode(current_config.scanlines, false, false);
	apply_scanline_intensity(current_config.intensity, false, false);
#ifdef VIDEO_MODE_PAL60
	apply_video_rate(!!current_config.ntsc_pal_toggle, false);
#endif
	reapply_flash_adc_from_config();
	reapply_csync_from_config();
	printf("%s: defaults restored\n", __func__);
}

/* 74HC165 pad poll: ~1 step per ~16.667 ms (~frame). After /PL load, QH=H first;
 * sample-then-CP x8 yields bits [H,G,F,E,D,C,B,A] in bit0..bit7. Active low presses. */
#define PAD_POLL_INTERVAL_US 16667u

typedef enum {
    PAD_SR_LATCH = 0,
    PAD_SR_SHIFT,
    PAD_SR_PROCESS, /* map SR bits + Pause GPIO into pad_current only */
    PAD_SR_APPLY,   /* edges + menu open/nav/apply on next poll tick */
} pad_sr_state_t;

typedef struct {
    bool up;
    bool down;
    bool left;
    bool right;
    bool b1;
    bool b2;
    bool pause;
} pad_btn_t;

 const uint LED_PIN = 17; //PICO_DEFAULT_LED_PIN;

// Core1 uses default SDK stack (SCRATCH_Y). A custom 8KB stack was for audio
// Heisenbugs; reclaim that RAM for 16-bit FB + DVI TMDS malloc.

#define pwm_wrap_target			1024
#define pwm_default_level		500
#define pwm_min_level			0 //300
#define pwm_clk_div 			5 //16

// One R/C-filtered PWM flash-ADC threshold reference.
typedef struct {
	uint gpio;
	uint slice;
	uint chan;
	uint16_t level;
} pwm_ref_t;

static pwm_ref_t flash_thresh_pwm[FLASH_ADC_NUM_THRESH];
static pwm_ref_t csync_thresh_pwm;

/* Last digital calib results - menu L/R re-applies PWM without re-sweeping. */
static uint32_t s_calib_transition_mv = BLACK_REF_CALIB_DEFAULT_MV;
static int32_t s_csync_pwm_lo = -1;
static int32_t s_csync_pwm_hi = -1;

// Fallback CSYNC comparator mid (~1.65 V) if digital activity search fails.
#define CSYNC_CALIB_DEFAULT_MV 1650
// Floor for CSYNC PWM (mV). Below this, a floating analog CSYNC chatters the
// comparator, vsync PIO arms capture, and the testcard gets eaten. Real SMS
// analog CSYNC sits well above this; noise with the console off does not.
#define CSYNC_PWM_MIN_MV 500
// Per-step R/C settle before scoring digital feedback.
// Board is 10 k- + 1 -F (- - 10 ms). 400 -s was 0.04- - analog node still
// at the previous step. 20 ms - 2- so each sweep step is mostly settled.
// Next spin: drop C to 100 nF and this can go back to ~1 -2 ms.
#define PWM_REF_SETTLE_US 20000 //400
// CSYNC activity: count edges over this window after settle.
#define CSYNC_ACTIVITY_WINDOW_US 3000
// Minimum falling edges in window to count as "active" (~15 kHz H -' ~45 edges/3 ms).
#define CSYNC_ACTIVITY_MIN_EDGES 20
// CSYNC PWM sweep step (wrap 1024). 32 counts - 103 mV (8 is ~26 mV).
#define CSYNC_CALIB_PWM_STEP 32
// Black: verify always-0 over this many H porches (~1 -2 frames @ ~312 lines).
#define BLACK_CALIB_VERIFY_LINES 400
// Coarse sweep uses fewer lines for speed; fine uses full verify.
#define BLACK_CALIB_COARSE_LINES 64
#define BLACK_CALIB_SAMPLES_PER_LINE 4
// Coarse then fine sweep of lowest flash rung.
#define BLACK_CALIB_PWM_STEP_COARSE 8
#define BLACK_CALIB_PWM_STEP_FINE 1
// 1 = binary search from wrap/2 - 1.65 V (8 bisections -' ~13 mV).
// 0 = original low-'high coarse (step 8) then 1-count fine.
#ifndef BLACK_CALIB_BINSEARCH
#define BLACK_CALIB_BINSEARCH 1
#endif
#if BLACK_CALIB_BINSEARCH
#define BLACK_CALIB_BINSEARCH_ITERS 8
#endif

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

// Open-loop: millivolts (0..3300) -' PWM compare level for wrap full-scale - 3.3 V.
static uint16_t mv_to_pwm_level(uint32_t mv)
{
	if (mv > PWM_REF_MV_FULL_SCALE) {
		mv = PWM_REF_MV_FULL_SCALE;
	}
	uint32_t level = (mv * (uint32_t)pwm_wrap_target + (PWM_REF_MV_FULL_SCALE / 2)) / PWM_REF_MV_FULL_SCALE;
	return clamp_pwm_level(level);
}

// Inverse of mv_to_pwm_level for logging / applying fixed mV offsets in PWM space.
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

#if BLACK_CALIB_BINSEARCH
// R/C leftover after t is -"V * e^{-t/-}, - - 10 ms (10 k- + 1 -F).
// Binary jumps are large; 2- is only enough for the old ~26 mV coarse step.
static uint32_t black_calib_settle_us(uint16_t from_level, uint16_t to_level)
{
	uint32_t d = (from_level > to_level) ? (from_level - to_level) : (to_level - from_level);
	if (d == 0) {
		return 0;
	}
	if (d >= 256) {
		return 60000; // ~6-, half-scale and up
	}
	if (d >= 64) {
		return 40000; // ~4-
	}
	return PWM_REF_SETTLE_US;
}
#endif

// Three flash-ADC thresholds from console black (mV).
// thresh[k] = black_mv + (k+1)*effective_step  (base 200 + config offset)
static void apply_flash_adc_ref_pwms_from_black_mv(uint32_t black_mv, bool verbose)
{
	int32_t step = flash_adc_effective_step_mv();
	if (verbose) {
		printf("%s: Applying Flash ADC Voltage Reference Levels (black=%u mV step=%ld)...\n",
		       __func__, (unsigned)black_mv, (long)step);
	}

	for (uint i = 0; i < FLASH_ADC_NUM_THRESH; i++) {
		uint32_t thresh_mv = black_mv + (uint32_t)step * (i + 1);
		if (thresh_mv > black_mv + FLASH_ADC_WHITE_PP_MV) {
			thresh_mv = black_mv + FLASH_ADC_WHITE_PP_MV;
		}
		uint16_t lvl = mv_to_pwm_level(thresh_mv);
		set_pwm_ref(&flash_thresh_pwm[i], lvl);
		if (verbose) {
			printf("%s:  thresh[%u] = %u mV (pwm %u)\n",
			       __func__, i, (unsigned)thresh_mv, (unsigned)lvl);
		}
	}
}

static uint32_t mv_add_signed(uint32_t base, int32_t delta)
{
	if (delta >= 0) {
		return base + (uint32_t)delta;
	}
	uint32_t neg = (uint32_t)(-delta);
	return (base > neg) ? (base - neg) : 0u;
}

/* Recompute flash-ADC rungs from stored transition + current step/lift config. */
static void reapply_flash_adc_from_config(void)
{
	int32_t step = flash_adc_effective_step_mv();
	uint32_t first_rung = mv_add_signed(s_calib_transition_mv, black_ref_effective_lift_mv());
	uint32_t black_mv = (first_rung > (uint32_t)step) ? (first_rung - (uint32_t)step) : 0u;
	apply_flash_adc_ref_pwms_from_black_mv(black_mv, false);
}

/* Place CSYNC PWM at sync_level_pct into the calibrated activity band. */
static void reapply_csync_from_config(void)
{
	uint16_t csync_pwm_min = mv_to_pwm_level(CSYNC_PWM_MIN_MV);
	uint16_t chosen;
	if (s_csync_pwm_lo < 0 || s_csync_pwm_hi < 0) {
		chosen = mv_to_pwm_level(CSYNC_CALIB_DEFAULT_MV);
	} else {
		uint32_t span = (uint32_t)(s_csync_pwm_hi - s_csync_pwm_lo);
		uint32_t pct = current_config.sync_level_pct;
		if (pct > 100u) {
			pct = 100u;
		}
		chosen = clamp_pwm_level((uint32_t)s_csync_pwm_lo + (span * pct) / 100u);
		if (chosen < csync_pwm_min) {
			chosen = csync_pwm_min;
		}
	}
	set_pwm_ref(&csync_thresh_pwm, chosen);
}

// Wait until gpio_get(pin) == want_high, or timeout_us elapses.
static bool wait_gpio_level_us(uint pin, bool want_high, uint32_t timeout_us)
{
	absolute_time_t deadline = make_timeout_time_us(timeout_us);
	const bool want = want_high;
	while ((bool)gpio_get(pin) != want) {
		if (time_reached(deadline)) {
			return false;
		}
		tight_loop_contents();
	}
	return true;
}

// Falling edge on digital CSYNC: ensure we leave a high period, then catch high-'low.
// (HIGH = active video, LOW = blanking/porch on this hardware.)
static bool wait_csync_falling_edge(uint32_t timeout_us)
{
	// If already in blanking, wait out to active video first so we get a real edge.
	if (!gpio_get(SYNC_IN_PIN)) {
		if (!wait_gpio_level_us(SYNC_IN_PIN, true, timeout_us)) {
			return false;
		}
	}
	return wait_gpio_level_us(SYNC_IN_PIN, false, timeout_us);
}

static void init_pwm_ref_gpio(pwm_ref_t *ref, uint gpio)
{
	ref->gpio = gpio;
	ref->slice = pwm_gpio_to_slice_num(gpio);
	ref->chan = pwm_gpio_to_channel(gpio);
	ref->level = 0xFFFF; // force first set_pwm_ref to write hardware

	gpio_init(gpio);
	gpio_set_dir(gpio, GPIO_OUT);
	gpio_set_function(gpio, GPIO_FUNC_PWM);
	gpio_set_drive_strength(gpio, GPIO_DRIVE_STRENGTH_12MA);
}

// Init a PWM slice once (shared wrap/div for all flash-ref outputs).
static void init_pwm_ref_slice(uint slice)
{
	pwm_config config = pwm_get_default_config();
	pwm_config_set_phase_correct(&config, false);
	pwm_config_set_clkdiv_int(&config, pwm_clk_div);
	pwm_config_set_clkdiv_mode(&config, PWM_DIV_FREE_RUNNING);
	pwm_config_set_wrap(&config, pwm_wrap_target);
	pwm_init(slice, &config, true);
}

// Count falling edges on SYNC_IN over window_us (poll). Used for CSYNC activity search.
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

// Sweep CSYNC threshold PWM; pick ~1/3 into the activity band (bias toward sync tip).
// Requires SYNC_IN_PIN already configured as input and csync_thresh_pwm initialized.
static void calibrate_csync_threshold_digital(void)
{
	printf("%s: Calibrating CSYNC threshold (digital activity search)...\n", __func__);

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
			// Left the activity band - no need to keep sweeping high.
			break;
		}
	}

	uint16_t chosen;
	if (pwm_lo < 0 || pwm_hi < 0) {
		s_csync_pwm_lo = -1;
		s_csync_pwm_hi = -1;
		chosen = mv_to_pwm_level(CSYNC_CALIB_DEFAULT_MV);
		printf("%s: no CSYNC activity band - using default %u mV (pwm %u)\n",
		       __func__, (unsigned)CSYNC_CALIB_DEFAULT_MV, (unsigned)chosen);
	} else {
		// Third of the way from lo-'hi (same bias as former ADC mid = min + range/4).
		s_csync_pwm_lo = pwm_lo;
		s_csync_pwm_hi = pwm_hi;
		uint32_t span = (uint32_t)(pwm_hi - pwm_lo);
		uint32_t pct = current_config.sync_level_pct;
		if (pct > 100u) {
			pct = 100u;
		}
		chosen = clamp_pwm_level((uint32_t)pwm_lo + (span * pct) / 100u);
		if (chosen < csync_pwm_min) {
			chosen = csync_pwm_min;
		}
		printf("%s: activity pwm_lo=%ld pwm_hi=%ld edges~%lu -> pwm %u (~%u mV)\n",
		       __func__, (long)pwm_lo, (long)pwm_hi, (unsigned long)best_edges,
		       (unsigned)chosen, (unsigned)pwm_level_to_mv(chosen));
	}

	set_pwm_ref(&csync_thresh_pwm, chosen);
	busy_wait_us(PWM_REF_SETTLE_US);
	// Longer settle so R/C + comparator are stable before black porch gating.
	sleep_ms(20);
}

// Sample thermometer bit0 on the back porch: falling H, then rising (skip V
// which stays low), then a short settle while CSYNC is still high.
// Returns true only if every porch sample is 0 (always-0) across verify_lines.
static bool flash_bit0_always_zero_on_porch(uint verify_lines)
{
	uint32_t lines_ok = 0;
	uint32_t lines_fail = 0;
	const uint fail_limit = verify_lines / 4u;

	for (uint line = 0; line < verify_lines; line++) {
		if (!wait_csync_falling_edge(BLACK_REF_EDGE_TIMEOUT_US)) {
			lines_fail++;
			if (lines_fail > fail_limit) {
				return false;
			}
			continue;
		}

		// H rises after ~5 us; V stays low ~60 us - skip V.
		if (!wait_gpio_level_us(SYNC_IN_PIN, true, BLACK_REF_H_HIGH_TIMEOUT_US)) {
			lines_fail++;
			continue;
		}

		busy_wait_us(BLACK_REF_PORCH_SETTLE_US);

		if (!gpio_get(SYNC_IN_PIN)) {
			lines_fail++;
			continue;
		}

		for (uint i = 0; i < BLACK_CALIB_SAMPLES_PER_LINE; i++) {
			if (!gpio_get(SYNC_IN_PIN)) {
				lines_fail++;
				goto next_line;
			}
			// Any high fails always-0 - black screen would show noise.
			if (gpio_get(FLASH_ADC_BIT0_PIN)) {
				return false;
			}
		}
		lines_ok++;
next_line:
		;
	}

	return lines_ok >= (verify_lines * 3u) / 4u;
}

// One RGB channel into the flash-ADC comparators for black calib.
// High = analog through. Green is the usual pick (mid of the three).
static void rgb_switches_select_green_for_calib(void)
{
	gpio_init(SWITCH_R_PIN);
	gpio_init(SWITCH_G_PIN);
	gpio_init(SWITCH_B_PIN);
	gpio_set_dir(SWITCH_R_PIN, GPIO_OUT);
	gpio_set_dir(SWITCH_G_PIN, GPIO_OUT);
	gpio_set_dir(SWITCH_B_PIN, GPIO_OUT);
	gpio_put(SWITCH_R_PIN, 0);
	gpio_put(SWITCH_G_PIN, 1);
	gpio_put(SWITCH_B_PIN, 0);
}

// Digital black search: find lowest flash rung PWM where porch GPIO0 is always 0
// over ~1 -2 frames. Apply fixed 200 mV steps + margin into 0.7 V p-p envelope.
// Requires CSYNC threshold already calibrated and SYNC_IN working.
// BLACK_CALIB_BINSEARCH: 1 = bisect from 1.65 V; 0 = coarse/fine sweep from 0.
static void calibrate_flash_adc_thresholds_digital(void)
{
	printf("%s: Calibrating flash-ADC black (porch always-0)...\n", __func__);

	rgb_switches_select_green_for_calib();
	// Brief settle for switch + analog path before sampling GPIO0.
	busy_wait_us(PWM_REF_SETTLE_US);

	// Comparator bit0 as digital input for calib (PIO will reconfigure later).
	gpio_init(FLASH_ADC_BIT0_PIN);
	gpio_set_dir(FLASH_ADC_BIT0_PIN, GPIO_IN);
	gpio_set_pulls(FLASH_ADC_BIT0_PIN, false, false);
	gpio_set_input_hysteresis_enabled(FLASH_ADC_BIT0_PIN, true);

	// Sweep lowest rung only; park upper rungs high so they do not matter during search.
	set_pwm_ref(&flash_thresh_pwm[1], pwm_wrap_target);
	set_pwm_ref(&flash_thresh_pwm[2], pwm_wrap_target);

	// bit0 already 0 at ~0 V means no video on the comparator - not black=0.
	set_pwm_ref(&flash_thresh_pwm[0], (uint16_t)pwm_min_level);
	busy_wait_us(PWM_REF_SETTLE_US);
	if (flash_bit0_always_zero_on_porch(BLACK_CALIB_COARSE_LINES)) {
		printf("%s: bit0 stuck 0 at pwm 0 - no video on comparator, using default\n",
		       __func__);
		s_calib_transition_mv = BLACK_REF_CALIB_DEFAULT_MV;
		reapply_flash_adc_from_config();
		sleep_ms(20);
		return;
	}

	int32_t found = -1;

#if BLACK_CALIB_BINSEARCH
	// Inclusive PWM window. First mid is wrap/2 -' 1.65 V.
	uint32_t lo = (uint32_t)pwm_min_level;
	uint32_t hi = (uint32_t)pwm_wrap_target;
	uint16_t prev_lvl = (uint16_t)pwm_min_level;

	for (uint iter = 0; iter < BLACK_CALIB_BINSEARCH_ITERS && lo < hi; iter++) {
		uint32_t mid = lo + (hi - lo) / 2u;
		uint16_t mid_lvl = (uint16_t)mid;
		uint32_t settle_us = black_calib_settle_us(prev_lvl, mid_lvl);

		set_pwm_ref(&flash_thresh_pwm[0], mid_lvl);
		if (settle_us) {
			busy_wait_us(settle_us);
		}
		prev_lvl = mid_lvl;

		bool always0 = flash_bit0_always_zero_on_porch(BLACK_CALIB_VERIFY_LINES);
		printf("%s: bin[%u] pwm %u (~%u mV) settle %u us always0=%u  lo=%u hi=%u\n",
		       __func__, iter, (unsigned)mid,
		       (unsigned)pwm_level_to_mv(mid_lvl), (unsigned)settle_us,
		       always0 ? 1u : 0u, (unsigned)lo, (unsigned)hi);

		if (always0) {
			// Threshold is at or above black - drop halfway.
			hi = mid;
			found = (int32_t)mid;
		} else {
			// Still seeing porch highs - climb halfway.
			lo = mid + 1u;
		}
	}
#else
	// Coarse sweep low -' high: first level where porch GPIO0 is always 0.
	for (uint32_t lvl = pwm_min_level; lvl <= (uint32_t)pwm_wrap_target; lvl += BLACK_CALIB_PWM_STEP_COARSE) {
		set_pwm_ref(&flash_thresh_pwm[0], (uint16_t)lvl);
		busy_wait_us(PWM_REF_SETTLE_US);

		if (flash_bit0_always_zero_on_porch(BLACK_CALIB_COARSE_LINES)) {
			found = (int32_t)lvl;
			printf("%s: coarse always-0 at pwm %u (~%u mV)\n",
			       __func__, (unsigned)lvl, (unsigned)pwm_level_to_mv((uint16_t)lvl));
			break;
		}
	}

	if (found >= 0) {
		// Fine search: step back one coarse step; full 1 -2 frame always-0 verify.
		uint32_t fine_start = (found > (int32_t)BLACK_CALIB_PWM_STEP_COARSE)
		                      ? (uint32_t)found - BLACK_CALIB_PWM_STEP_COARSE
		                      : (uint32_t)pwm_min_level;
		int32_t fine_found = found;

		for (uint32_t lvl = fine_start; lvl <= (uint32_t)found; lvl += BLACK_CALIB_PWM_STEP_FINE) {
			set_pwm_ref(&flash_thresh_pwm[0], (uint16_t)lvl);
			busy_wait_us(PWM_REF_SETTLE_US);

			if (flash_bit0_always_zero_on_porch(BLACK_CALIB_VERIFY_LINES)) {
				fine_found = (int32_t)lvl;
				break;
			}
		}
		found = fine_found;
	}
#endif

	if (found < 0) {
		printf("%s: never always-0 (noisy/hardware?) - default black %u mV\n",
		       __func__, (unsigned)BLACK_REF_CALIB_DEFAULT_MV);
		s_calib_transition_mv = BLACK_REF_CALIB_DEFAULT_MV;
		reapply_flash_adc_from_config();
		sleep_ms(20);
		return;
	}

	// found = lowest first-rung PWM that keeps porch always-0 (just above black).
	// apply_flash: thresh[k] = black_mv + (k+1)*STEP
	// -> thresh[0] = transition_mv + (100 + black_ref_lift_mv offset)  (lift compensates PWM R/C drop).
		uint32_t transition_mv = pwm_level_to_mv((uint16_t)found);
	s_calib_transition_mv = transition_mv;
	{
		int32_t step = flash_adc_effective_step_mv();
		uint32_t first_rung_mv = mv_add_signed(transition_mv, black_ref_effective_lift_mv());
		uint32_t black_mv = (first_rung_mv > (uint32_t)step) ? (first_rung_mv - (uint32_t)step) : 0u;
		printf("%s: always-0 pwm %ld (~%u mV); first_rung=%u mV lift=%ld (ofs=%ld) step=%ld -> black_mv=%u\n",
		       __func__, (long)found, (unsigned)transition_mv,
		       (unsigned)first_rung_mv, (long)black_ref_effective_lift_mv(),
		       (long)current_config.black_ref_lift_mv,
		       (long)step, (unsigned)black_mv);
	}
	reapply_flash_adc_from_config();
	sleep_ms(20);
}

// Init all R/C-filtered PWM refs in one go:
//   GPIO4/5/6 - flash-ADC thresholds (from black_mv)
//   GPIO7     - CSYNC comparator threshold (from csync_mid_mv)
// Slices: 4+5 -' slice 2; 6+7 -' slice 3.
// Call with provisional values; digital calib re-applies after SYNC_IN is live.
void config_ref_pwms(uint32_t csync_mid_mv, uint32_t black_mv)
{
	_Static_assert(FLASH_ADC_STEP_MV * FLASH_ADC_NUM_THRESH <= FLASH_ADC_WHITE_PP_MV,
	               "flash ADC steps exceed white p-p envelope");

	printf("%s: Configuring Voltage Reference PWMs...\n", __func__);

	const uint flash_pins[FLASH_ADC_NUM_THRESH] = {
		FLASH_THRESH_PWM_PIN_1,
		FLASH_THRESH_PWM_PIN_2,
		FLASH_THRESH_PWM_PIN_3,
	};

	for (uint i = 0; i < FLASH_ADC_NUM_THRESH; i++) {
		init_pwm_ref_gpio(&flash_thresh_pwm[i], flash_pins[i]);
	}
	init_pwm_ref_gpio(&csync_thresh_pwm, CSYNC_THRESH_PWM_PIN);

	// Unique slices across all four outputs.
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

	apply_flash_adc_ref_pwms_from_black_mv(black_mv, true);
	set_pwm_ref(&csync_thresh_pwm, mv_to_pwm_level(csync_mid_mv));

	// Let R/C nodes settle before the CSYNC comparator drives SYNC_IN_PIN.
	sleep_ms(20);
}


static void core0_service_led(uint32_t now)
{
	static uint32_t led_next_us;
	static bool led_inited;
	static const uint32_t led_blink_us = 500u * 1000u;
	if (!led_inited) {
		led_next_us = now + led_blink_us;
		led_inited = true;
	}
	if ((int32_t)(now - led_next_us) >= 0) {
		frameReady = !frameReady;
		gpio_put(LED_PIN, frameReady);
		led_next_us = now + led_blink_us;
	}
}

/* Soft re-arm capture after DVI pause/flash -  same end-state as cold
 * dma_start()+pio_start(), without tearing down PIO instruction memory.
 * Fixes vertical wrap when resume only did prefill+dvi_start. */
static void capture_rearm_for_resume(void)
{
	printf("capture: rearm for resume (stop SMs/DMA, reset vsync+capture, pio_start)\n");

	irq_set_enabled(PIO0_IRQ_0, false);

	pio_sm_set_enabled(vidPIO, sm_read, false);
	pio_sm_set_enabled(mapPIO, sm_map, false);
	pio_sm_set_enabled(vidPIO, sm_vsync, false);

	dma_channel_abort(dma_chan_map_in);
	dma_channel_abort(dma_chan_capture);

	pio_interrupt_clear(vidPIO, 0);
	pio_interrupt_clear(vidPIO, 1);

	/* Vsync SM: entry + skip/active-lines preloads (matches config_pio). */
	pio_sm_restart(vidPIO, sm_vsync);
	pio_sm_clear_fifos(vidPIO, sm_vsync);
	pio_sm_exec(vidPIO, sm_vsync, pio_encode_jmp(offset_vsync_program));
	pio_sm_put_blocking(vidPIO, sm_vsync, (uint32_t)sms_v_lines_to_skip - 1u);
	pio_sm_exec_wait_blocking(vidPIO, sm_vsync, pio_encode_pull(false, true));
	pio_sm_exec_wait_blocking(vidPIO, sm_vsync, pio_encode_mov(pio_isr, pio_osr));
	pio_sm_put_blocking(vidPIO, sm_vsync, (uint32_t)scanlines_in_active_area - 1u);
	pio_sm_exec_wait_blocking(vidPIO, sm_vsync, pio_encode_pull(false, true));
	pio_sm_exec_wait_blocking(vidPIO, sm_vsync, pio_encode_mov(pio_y, pio_osr));

	/* Capture SM: clear partial autopush; Y kept (FJOIN_RX); PC -> wait irq 0. */
	pio_sm_restart(vidPIO, sm_read);
	pio_sm_clear_fifos(vidPIO, sm_read);
	pio_sm_exec(vidPIO, sm_read, pio_encode_jmp(offset_read_program));

	pio_therm_map_program_init(mapPIO, sm_map, offset_map_program);
	pio_sm_clear_fifos(mapPIO, sm_map);

	/* DMA stays idle until next accepted V (frame_arm_isr) -  same as cold start. */
	dma_start();
	pio_start();

	irq_set_enabled(PIO0_IRQ_0, true);
	printf("capture: rearm done (frame_arm_count=%lu)\n",
		(unsigned long)frame_arm_count);
}

/* Always release core1 from pause (req 2->3->0). Never set req=0 while core1
 * may still be entering/at state 2 -  that leaves HDMI blank forever. */
static void core0_persist_release_pause(const char *why)
{
	printf("persist: release (%s) req=%lu -> 3\n",
		why, (unsigned long)dvi_pause_req);
	__dmb();
	dvi_pause_req = 3;
	__dmb();

	uint32_t t0 = time_us_32();
	while (dvi_pause_req != 0) {
		dvi_poll_dim_encode(IMAGE_DATA);
		if ((uint32_t)(time_us_32() - t0) > 1000000u) {
			printf("persist: resume timeout (force req=0, was %lu)\n",
				(unsigned long)dvi_pause_req);
			dvi_pause_req = 0;
			__dmb();
			break;
		}
		tight_loop_contents();
	}
	printf("persist: resume done req=%lu\n", (unsigned long)dvi_pause_req);
}

/* Keep the underrun black after a flash save; the frame service restores red.
 * Hold while late_scanline_ctr drains naturally (do not zero mid-stream) and any
 * deferred intensity LUT flush completes; then N frames before restoring red. */
#define POST_SAVE_BLACK_HOLD_FRAMES 120u
static void osd_ur_mask_black_frames(uint8_t frames);
static void osd_ur_mask_settle_after_save(void);

/* Debounced flash save WITHOUT pausing DVI (retry path).
 * Dirty menu-close saves immediately (black-first); this retries failures. */
static void core0_persist_config_if_due(uint32_t now)
{
	static uint32_t backoff_until;

	if (!scanline_cfg_dirty) {
		return;
	}
	/* Never save while menu is open - L/R already applied live. */
	if (status_osd_menu_is_active()) {
		return;
	}
	if ((int32_t)(now - backoff_until) < 0) {
		return;
	}
	if ((uint32_t)(now - scanline_cfg_dirty_at) <= 500000u) {
		return;
	}

	printf("persist: save_config retry (DVI still running, no pause)\n");
	/* Flash may starve TMDS briefly - show black underrun instead of red. */
	dvi_set_underrun_rgb(0, 0, 0);
	bool ok = save_config();
	/* Arm black hold; LUT flush stays deferred to vblank; late_scanline_ctr drains in IRQ. */
	osd_ur_mask_settle_after_save();
	osd_ur_mask_black_frames(POST_SAVE_BLACK_HOLD_FRAMES);
	printf("persist: save exit ok=%d\n", ok ? 1 : 0);
	if (ok) {
		scanline_cfg_dirty = false;
	} else {
		printf("persist: save failed - leave dirty for retry\n");
	}

	backoff_until = time_us_32() + 500000u;
	printf("persist: complete\n");
}

/* Hold solid underrun colour across OSD open/close spikes (mask red flicker).
 * Time deadline and/or post-publish vblank frame count; either keeps black.
 * Restore red when both expire. */
static uint32_t osd_ur_mask_until;
static uint8_t osd_ur_mask_frames; /* keep black this many further vblanks */
static bool osd_ur_mask_saw_active; /* edge-detect ACTIVE -> blank for frame tick */

static void osd_ur_mask_black(uint32_t hold_us)
{
	dvi_set_underrun_rgb(0, 0, 0);
	osd_ur_mask_frames = 0; /* time hold takes over from frame hold */
	osd_ur_mask_until = time_us_32() + hold_us;
}

/* After publish: keep black for N full frames, then restore red. */
static void osd_ur_mask_black_frames(uint8_t frames)
{
	dvi_set_underrun_rgb(0, 0, 0);
	osd_ur_mask_frames = frames;
	/* Time backup (~20 ms/frame + slack) if frame edge is missed. */
	osd_ur_mask_until = time_us_32() + (uint32_t)frames * 20000u + 40000u;
}

/* Post-flash settle: do NOT flush intensity LUTs or clear late_scanline_ctr here.
 * Mid-frame LUT rebuild + zeroing late_scanline_ctr while DVI runs desyncs HDMI
 * (late buffers get displayed at the wrong v position instead of being discarded).
 * Leave LUT rebuild pending for the ACTIVE->blank path; keep black until the IRQ
 * drains late_scanline_ctr naturally and the frame hold expires. */
static void osd_ur_mask_settle_after_save(void)
{
	/* Intentionally empty of counter/LUT side effects. Caller arms black hold. */
	dvi_set_underrun_rgb(0, 0, 0);
}

static void osd_ur_mask_service(uint32_t now)
{
	if (osd_ur_mask_frames) {
		return; /* frame path owns restore */
	}
	if (!osd_ur_mask_until) {
		return;
	}
	if ((int32_t)(now - osd_ur_mask_until) < 0) {
		return;
	}
	osd_ur_mask_until = 0;
	dvi_set_underrun_rgb(1, 0, 0);
}

/* Once per vertical blank: decrement post-publish frame hold. */
static void osd_ur_mask_vblank_frame_tick(void)
{
	if (!osd_ur_mask_frames) {
		return;
	}
	/* Do not count down / restore red while a deferred LUT rebuild is outstanding
	 * or while DMA IRQ is still discarding late TMDS buffers (queue not healthy). */
	if (intensity_lut_rebuild_pending) {
		return;
	}
	if (dvi0.late_scanline_ctr != 0) {
		return;
	}
	if (--osd_ur_mask_frames == 0) {
		osd_ur_mask_until = 0;
		dvi_set_underrun_rgb(1, 0, 0);
	}
}

/* Dirty close: black FIRST (before hide/flash), flag-only hide, save, restore red. */
static void menu_close_dirty_save(void)
{
	osd_ur_mask_until = 0; /* cancel black-mask restore; we own colour */
	osd_ur_mask_frames = 0;
	/* Black first - before hide or flash - so any spike is black not red. */
	dvi_set_underrun_rgb(0, 0, 0);
	__dmb();
	status_osd_hide(); /* flags + dmb only */
	bool ok = save_config();
	/* Arm black hold; LUT flush stays deferred to vblank; late_scanline_ctr drains in IRQ. */
	osd_ur_mask_settle_after_save();
	osd_ur_mask_black_frames(POST_SAVE_BLACK_HOLD_FRAMES);
	if (ok) {
		scanline_cfg_dirty = false;
	} else {
		scanline_cfg_dirty = true;
		scanline_cfg_dirty_at = time_us_32();
	}
}



int main(void)
{
	gpio_init(LED_PIN);
	gpio_set_dir(LED_PIN, GPIO_OUT);
	gpio_put(LED_PIN, 1);
    
	vreg_set_voltage(VREG_VSEL);
	sleep_ms(10);
	set_sys_clock_khz(DVI_TIMING.bit_clk_khz, true);

	sleep_ms(100);

    //mutex_init(&printf_mutex);
    //init_logging();
    queue_init(&log_queue, sizeof(log_entry_t), LOG_QUEUE_LENGTH); //this prevents core0 crashing... for some strange reason??


	sleep_ms(100);

	// Hold pause at power-up -' MSC storage (CDC + picotool reset + drive).
	// Otherwise normal HDMI / CDC path (USB cable alone must not block DVI).
	(void)flash_fat_detect_size();
	gpio_init(PAUSE_PIN);
	gpio_set_dir(PAUSE_PIN, GPIO_IN);
	gpio_set_pulls(PAUSE_PIN, true, false);
	sleep_ms(5);
	usb_msc_boot_prepare(!gpio_get(PAUSE_PIN));

	tusb_init();

	//stdio_init_all();
	// Own TinyUSB stack (CDC + Reset). tusb already inited above.
	stdio_usb_init();
	/* DEBUG_TX/RX on GP0/GP1 - serial via probe without target USB. */
	stdio_uart_init();

	/* Mount FatFS and load/create config.txt before MSC or HDMI so a
	 * Pause-held MSC boot always exposes defaults on the USB volume. */
	load_config();

	if (g_usb_msc_mode)
	{
		// Give host time to enumerate while background (or manual) tud_task runs.
		for (int i = 0; i < 50; i++) {
			tud_task();
			sleep_ms(10);
		}

		printf("------------\n");
		printf("RGBlast SMS\n");
		printf("Flash: %lu bytes, FatFS @ 0x%X (%lu sectors)\n",
			(unsigned long)flash_fat_detect_size(),
			(unsigned)flash_fat_base_offset(),
			(unsigned long)flash_fat_sector_count());
		printf("------------\n");
		//fflush(stdout);

		/* Remount if load_config left the volume unmounted (normal). */
		flash_fat_ensure_formatted();

		uint32_t led_next = time_us_32() + 250000u;
		bool led_on = true;
		while (1) {
			tud_task();
			uint32_t now = time_us_32();
			if ((int32_t)(now - led_next) >= 0) {
				led_on = !led_on;
				gpio_put(LED_PIN, led_on);
				led_next = now + 250000u;
			}
		}
	}



	sleep_ms(10);


    gpio_init(HPD_PIN);
    gpio_set_dir(HPD_PIN, GPIO_IN);
    gpio_set_pulls(HPD_PIN, false, false);
    
    
    /*gpio_init(SWITCH_DRAIN_PIN);
    gpio_set_dir(SWITCH_DRAIN_PIN, GPIO_OUT);
    gpio_put(SWITCH_DRAIN_PIN, 0);*/
    


    gpio_init(NTSC_PAL_PIN);
    gpio_set_dir(NTSC_PAL_PIN, GPIO_OUT);

    current_ntsc = current_config.ntsc_pal_toggle;
    
    printf("%s: current_ntsc = %d \n", __func__, current_ntsc);
   // gpio_put(LED_PIN, current_ntsc);

    if(current_ntsc)
    {
        gpio_put(NTSC_PAL_PIN, VDP_NTSC_MODE);
        sms_v_lines_to_skip = sms_v_lines_to_skip_ntsc;
    }
    else
    {
        gpio_put(NTSC_PAL_PIN, VDP_PAL_MODE);
        sms_v_lines_to_skip = sms_v_lines_to_skip_pal;
    }

    
    gpio_init(PAUSE_PIN);
    gpio_set_pulls(PAUSE_PIN, true, false);
    gpio_set_dir(PAUSE_PIN, GPIO_IN);
    

	//sleep_ms(1000);

    // 1) SYNC_IN digital input (needed for CSYNC activity search + porch gating)
    // 2) Bring up ref PWMs with provisional defaults
    // 3) Digital CSYNC threshold search (PWM7 via SYNC_IN activity)
    // 4) Digital black / flash search (PWM4/5/6 via GPIO0 always-0 on CSYNC-low porch)
    //gpio_init(CSYNC_ANALOG_PIN);
    //gpio_set_pulls(CSYNC_ANALOG_PIN, false, true);

	
	gpio_put(LED_PIN, 0);

    printf("%s: Configuring Digital CSYNC input...\n", __func__);
    gpio_init(SYNC_IN_PIN);
    gpio_set_dir(SYNC_IN_PIN, GPIO_IN);
    gpio_set_pulls(SYNC_IN_PIN, false, false);
    gpio_set_input_hysteresis_enabled(SYNC_IN_PIN, false);

    s_calib_transition_mv = BLACK_REF_CALIB_DEFAULT_MV;
    {
        int32_t step = flash_adc_effective_step_mv();
        uint32_t first_rung = mv_add_signed(s_calib_transition_mv, black_ref_effective_lift_mv());
        uint32_t black_mv = (first_rung > (uint32_t)step) ? (first_rung - (uint32_t)step) : 0u;
        config_ref_pwms(CSYNC_CALIB_DEFAULT_MV, black_mv);
    }

    calibrate_csync_threshold_digital();
	
	gpio_put(LED_PIN, 1);
    
	calibrate_flash_adc_thresholds_digital();

	gpio_put(LED_PIN, 0);

/*    
    gpio_init(RED_ADC_IN_PIN);
    gpio_set_pulls(RED_ADC_IN_PIN, false, true);
    gpio_set_dir(RED_ADC_IN_PIN, GPIO_IN);

    gpio_init(RED_ADC_IN_PIN+1);
    gpio_set_pulls(RED_ADC_IN_PIN+1, false, true);
    gpio_set_dir(RED_ADC_IN_PIN+1, GPIO_IN);

    gpio_init(RED_ADC_IN_PIN+2);
    gpio_set_pulls(RED_ADC_IN_PIN+2, false, true);
    gpio_set_dir(RED_ADC_IN_PIN+2, GPIO_IN);
*/

    /* SN74HC165: /PL idle high, CP idle low, QH in (driven via 220R). */
    gpio_init(PAD_PL_PIN);
    gpio_set_dir(PAD_PL_PIN, GPIO_OUT);
    gpio_put(PAD_PL_PIN, 1);
    gpio_init(PAD_CP_PIN);
    gpio_set_dir(PAD_CP_PIN, GPIO_OUT);
    gpio_put(PAD_CP_PIN, 0);
    gpio_init(PAD_QH_PIN);
    gpio_set_dir(PAD_QH_PIN, GPIO_IN);
    gpio_set_pulls(PAD_QH_PIN, false, false);


	sleep_ms(10);

    fill_framebuffer_with_test_pattern();
    // Logo is armed on each HDMI HPD connect (core1), not only here.

	sleep_ms(10);


    claim_pio_sm();
    config_pio();

    claim_dma();
    config_dma();
    frame_arm_irq_init();

	sleep_ms(10);

	// Decode logo.png from FatFS (RO) every boot; stage in IMAGE_DATA scratch,
	// then program firmware-reserve logo slot (FLASH_LOGO_OFFSET) for XIP composite.
	// Must run before DMA/PIO so capture does not write IMAGE_DATA during decode.
	printf("boot logo: mounting FatFS...\n");
	fflush(stdout);
	if (flash_fat_mount(false)) {
		printf("boot logo: mount ok, trying logo.png\n");
		fflush(stdout);
		if (boot_logo_try_load_png(IMAGE_DATA, IMAGE_SIZE_BYTES)) {
			printf("boot logo: custom logo.png loaded\n");
		} else {
			printf("boot logo: no valid logo.png - PETSCII badge\n");
		}
		flash_fat_unmount();
	} else {
		printf("boot logo: FatFS mount failed - PETSCII badge\n");
	}
printf("dvi settings: menu Pause+B1+B2; Up/Down item, Left/Right live value, B1/B2/Pause close+save if dirty\n");
	printf("dvi scanlines: %s intensity=%lu%%\n", scanline_mode_name(current_config.scanlines), (unsigned long)current_config.intensity);
	fflush(stdout);

	// Decode scratch clobbers IMAGE_DATA - restore test pattern before DMA.
	fill_framebuffer_with_test_pattern();

    // DMA arms on first accepted V (frame_arm_isr); logo is a DVI overlay.
    dma_start();
    pio_start();

    //pio_sm_set_enabled(adcPIO, sm_flashadc_red, true);

    //core1_main();

	sleep_ms(10);
    
	{
		struct mallinfo mi = mallinfo();
		printf("heap before core1: fordblks=%u uordblks=%u\n",
			(unsigned)mi.fordblks, (unsigned)mi.uordblks);
		fflush(stdout);
	}
	multicore_reset_core1();
	multicore_launch_core1(core1_main);

	/* Handshake: core1 prefill blocks on dim_job_done - poll immediately (no sleep). */
	{
		uint32_t t0 = time_us_32();
		while (!dvi_is_started(&dvi0)) {
			dvi_poll_dim_encode(IMAGE_DATA);
			if ((uint32_t)(time_us_32() - t0) > 8000000u) {
				printf("core0: wait dvi_is_started TIMEOUT\n");
				fflush(stdout);
				break;
			}
			tight_loop_contents();
		}
		printf("core0: dvi_is_started=%d after %lu us\n",
			(int)dvi_is_started(&dvi0),
			(unsigned long)(time_us_32() - t0));
		fflush(stdout);
	}

	frameReady = true;
	gpio_put(LED_PIN, frameReady);

	static uint32_t pad_next_us = 0;
	static pad_sr_state_t pad_st = PAD_SR_LATCH;
	static uint8_t pad_shift_i = 0;
	static uint8_t pad_bits = 0;
	static pad_btn_t pad_current = {0};
	static pad_btn_t pad_previous = {0};
	static bool menu_open = false;
	static bool menu_wait_release = false;
	static uint32_t menu_baseline_scanline = 0;
	static uint32_t menu_pending_scanline = 0;
	static uint32_t menu_baseline_intensity = 50;
	static uint32_t menu_pending_intensity = 50;
	static bool menu_baseline_ntsc = false;
	static bool menu_pending_ntsc = false;
	static int32_t menu_baseline_flash_adc = 0;
	static int32_t menu_baseline_black_lift = 0;
	static uint32_t menu_baseline_sync_pct = 30;
	static uint32_t menu_baseline_boot_logo = 1;
	static uint32_t menu_item = 0;
	/* Defer status_osd_show_menu off the L/R apply tick so mode int can
	 * update immediately. show_menu is partial (text cells only) when the
	 * plate is already up. First open: begin now, full build on vblank. */
	static bool menu_osd_refresh_pending = false; /* L/R live glyph rewrite on LATCH */
	static bool menu_osd_nav_refresh_pending = false; /* Up/Down: vblank glyph rewrite only */
	static bool menu_osd_open_pending = false;
	/* True while a cold open rebuild is in flight (black-mask that path only). */
	static bool menu_osd_open_rebuild = false;
	
	bool pause_pressed = false;
	bool b1_pressed = false;
	bool b2_pressed = false;
	bool left_pressed = false;
	bool right_pressed = false;
	bool up_pressed = false;
	bool down_pressed = false;
	
	while (1) {
		uint32_t now = time_us_32();
		core0_service_led(now);
		/* Keep encoding while core1 may still be in scanbuf (incl. during exit). */
		dvi_poll_dim_encode(IMAGE_DATA);
		/* Menu open: prepare (if cold) + publish on ACTIVE->blank edge only.
		 * Black underrun only while menu_osd_open_rebuild; warm reopen is flag-only. */
		{
			bool in_active = (dvi0.timing_state.v_state == DVI_STATE_ACTIVE);
			if (in_active) {
				osd_ur_mask_saw_active = true;
			} else if (osd_ur_mask_saw_active) {
				/* Entered vertical blank once per frame. */
				osd_ur_mask_saw_active = false;
				/* One heavy job per blank: LUT rebuild OR menu open OR glyph rewrite.
				 * Sharing a blank (intensity L/R + OSD refresh) was starving encode
				 * into late_scanline / red underrun on the next active. */
				if (intensity_lut_rebuild_pending) {
					intensity_lut_rebuild_pending = false;
					/* Sync dim-LUT mode with live scanline_mode, then rebuild. */
					dvi_scanline_mode_changed(dvi_get_scanline_mode());
					osd_ur_mask_vblank_frame_tick();
				} else {
				osd_ur_mask_vblank_frame_tick();
				if (menu_osd_open_pending && menu_open) {
					if (menu_osd_open_rebuild) {
						osd_ur_mask_black(100000u); /* keep black through prepare+publish */
					}
					if (status_osd_menu_open_step()) {
						menu_osd_open_pending = false;
						if (menu_osd_open_rebuild) {
							/* Brief hold after first composite frame, then restore red. */
							osd_ur_mask_black_frames(3);
							menu_osd_open_rebuild = false;
						}
					}
				} else if ((menu_osd_nav_refresh_pending || menu_osd_refresh_pending) && menu_open) {
					/* All value/navigation glyph rewrites happen in blank. */
					menu_osd_nav_refresh_pending = false;
					menu_osd_refresh_pending = false;
					show_menu_item(menu_item, menu_pending_scanline, menu_pending_intensity, menu_pending_ntsc);
				}
				} /* else: no LUT rebuild this blank */
			}
		}
		osd_ur_mask_service(now);
		/* No automatic status/scanline OSD when boot logo expires. */
		if ((int32_t)(now - pad_next_us) >= 0) {
			pad_next_us = now + PAD_POLL_INTERVAL_US;

			switch (pad_st) {
			case PAD_SR_LATCH:
				/* L/R only sets a pending value; render it at vblank so the
				 * PWM update never shares an active-video tick with OSD work. */
				gpio_put(PAD_CP_PIN, 0);
				gpio_put(PAD_PL_PIN, 0); /* parallel load */
				gpio_put(PAD_PL_PIN, 1);
				pad_bits = 0;
				pad_shift_i = 0;
				pad_st = PAD_SR_SHIFT;
				break;

			case PAD_SR_SHIFT:
				/* Sample QH, then rising edge on CP. */
				if (gpio_get(PAD_QH_PIN)) {
					pad_bits |= (uint8_t)(1u << pad_shift_i);
				}
				gpio_put(PAD_CP_PIN, 1);
				gpio_put(PAD_CP_PIN, 0);
				pad_shift_i++;
				if (pad_shift_i >= 8) {
					pad_st = PAD_SR_PROCESS;
				}
				break;

			case PAD_SR_PROCESS:
				/* SN74HC165 is active-low: a zero in each mapped bit means pressed.
				 * Read only this tick -  defer edge/menu side effects to PAD_SR_APPLY so
				 * LUT/OSD work does not share a core0 iteration with this SR decode
				 * (and the preceding dvi_poll_dim_encode) when cycling scanlines. */
				pad_current.up    = !(pad_bits & (1u << 6)); // bit 6: Up
				pad_current.down  = !(pad_bits & (1u << 5)); // bit 5: Down
				pad_current.left  = !(pad_bits & (1u << 4)); // bit 4: Left
				pad_current.right = !(pad_bits & (1u << 3)); // bit 3: Right
				pad_current.b1    = !(pad_bits & (1u << 2)); // bit 2: Button 1
				pad_current.b2    = !(pad_bits & (1u << 1)); // bit 1: Button 2
				pad_current.pause = !gpio_get(PAUSE_PIN);
				pad_st = PAD_SR_APPLY;
				
				pause_pressed = pad_current.pause && !pad_previous.pause;
				b1_pressed = pad_current.b1 && !pad_previous.b1;
				b2_pressed = pad_current.b2 && !pad_previous.b2;
				left_pressed = pad_current.left && !pad_previous.left;
				right_pressed = pad_current.right && !pad_previous.right;
				up_pressed = pad_current.up && !pad_previous.up;
				down_pressed = pad_current.down && !pad_previous.down;

				break;

			case PAD_SR_APPLY:
				/* Interpret edges from previous vs current; live L/R preview + close/save. */
				{

					if (!menu_open) {
						/* Open chord: Pause + B1 + B2 together. */
						if (pad_current.pause && pad_current.b1 && pad_current.b2) {
							menu_open = true;
							menu_wait_release = true;
							menu_baseline_scanline = (current_config.scanlines <= 7u)
								? current_config.scanlines : 0u;
							if (menu_baseline_scanline == 4u) {
								menu_baseline_scanline = 3u;
							}
							menu_pending_scanline = menu_baseline_scanline;
							menu_baseline_intensity = clamp_intensity_pct(current_config.intensity);
							menu_pending_intensity = menu_baseline_intensity;
							menu_baseline_ntsc = current_config.ntsc_pal_toggle;
							menu_pending_ntsc = menu_baseline_ntsc;
							menu_baseline_flash_adc = current_config.flash_adc_step_mv;
							menu_baseline_black_lift = current_config.black_ref_lift_mv;
							menu_baseline_sync_pct = current_config.sync_level_pct;
							menu_baseline_boot_logo = current_config.boot_logo_enable;
							menu_item = 0u;
							menu_osd_refresh_pending = false;
							menu_osd_nav_refresh_pending = false;
							menu_osd_open_pending = true;
							/* Prepare while inactive; black-mask only if badge must rebuild.
							 * Warm reopen (badge still matches) is flag-only like clean close. */
							menu_osd_open_rebuild = begin_menu_item(
								menu_item, menu_pending_scanline, menu_pending_intensity, menu_pending_ntsc);
							if (menu_osd_open_rebuild) {
								osd_ur_mask_black(100000u);
								__dmb();
							}
						}
					} else if (menu_wait_release) {
						/* Do not accept any menu input until the whole open chord is up. */
						if (!pad_current.pause && !pad_current.b1 && !pad_current.b2) {
							menu_wait_release = false;
						}
					} else if (b1_pressed && menu_item == MENU_IDX_RESET) {
						/* A/B1 on Reset: apply defaults, stay open, refresh OSD.
						 * Baselines from menu-open keep dirty so Pause/B2 close will save. */
						reset_all_settings_to_defaults();
						menu_pending_scanline = current_config.scanlines;
						menu_pending_intensity = current_config.intensity;
						menu_pending_ntsc = !!current_config.ntsc_pal_toggle;
						if (menu_osd_open_pending || status_osd_menu_open_busy()) {
							menu_osd_open_rebuild = begin_menu_item(
								menu_item, menu_pending_scanline, menu_pending_intensity, menu_pending_ntsc);
							menu_osd_open_pending = true;
							menu_osd_refresh_pending = false;
							menu_osd_nav_refresh_pending = false;
							if (menu_osd_open_rebuild) {
								osd_ur_mask_black(100000u);
							}
						} else {
							menu_osd_refresh_pending = true;
						}
					} else if (pause_pressed || b1_pressed || b2_pressed) {
						/* Close on B1 (non-Reset)/B2/Pause. Values already live from L/R; no revert. */
						menu_open = false;
						menu_osd_refresh_pending = false;
						menu_osd_nav_refresh_pending = false;
						menu_osd_open_pending = false;
						menu_osd_open_rebuild = false;
						if (current_config.scanlines != menu_baseline_scanline
							|| current_config.intensity != menu_baseline_intensity
#ifdef VIDEO_MODE_PAL60
							|| current_config.ntsc_pal_toggle != menu_baseline_ntsc
#endif
							|| current_config.flash_adc_step_mv != menu_baseline_flash_adc
							|| current_config.black_ref_lift_mv != menu_baseline_black_lift
							|| current_config.sync_level_pct != menu_baseline_sync_pct
							|| current_config.boot_logo_enable != menu_baseline_boot_logo
						) {
							/* Dirty: black underrun, flag hide, save, restore red. */
							menu_close_dirty_save();
						} else {
							/* Clean close: flags only - no underrun colour change, no printf. */
							status_osd_hide();
						}
					} else if ((left_pressed || right_pressed) && menu_item != MENU_IDX_RESET) {
						/* Live preview: value applies now; OSD glyphs next LATCH.
						 * Reset row: L/R ignored (A/B1 triggers reset). */
						if (menu_item == MENU_IDX_SCANLINE) {
							menu_pending_scanline = scanline_cycle_mode(
								menu_pending_scanline, left_pressed ? -1 : 1);
							apply_scanline_mode(menu_pending_scanline, false, false);
						} else if (menu_item == MENU_IDX_INTENSITY) {
							if (left_pressed) {
								menu_pending_intensity = (menu_pending_intensity == 0u)
									? 100u : menu_pending_intensity - 10u;
							} else {
								menu_pending_intensity = (menu_pending_intensity >= 100u)
									? 0u : menu_pending_intensity + 10u;
							}
							apply_scanline_intensity(menu_pending_intensity, false, false);
#ifdef VIDEO_MODE_PAL60
						} else if (menu_item == MENU_IDX_FRAMERATE) {
							menu_pending_ntsc = !menu_pending_ntsc;
							apply_video_rate(menu_pending_ntsc, false);
#endif
						} else if (menu_item == MENU_IDX_FLASH_ADC) {
							int32_t v = current_config.flash_adc_step_mv + (left_pressed ? -10 : 10);
							current_config.flash_adc_step_mv = clamp_mv_adj(v);
							reapply_flash_adc_from_config();
						} else if (menu_item == MENU_IDX_BLACK_LIFT) {
							int32_t v = current_config.black_ref_lift_mv + (left_pressed ? -10 : 10);
							current_config.black_ref_lift_mv = clamp_mv_adj(v);
							reapply_flash_adc_from_config();
						} else if (menu_item == MENU_IDX_SYNC_LEVEL) {
							int32_t v = (int32_t)current_config.sync_level_pct + (left_pressed ? -5 : 5);
							if (v < 0) {
								v = 100;
							} else if (v > 100) {
								v = 0;
							}
							current_config.sync_level_pct = clamp_sync_level_pct((uint32_t)v);
							reapply_csync_from_config();
						} else if (menu_item == MENU_IDX_BOOT_LOGO) {
							current_config.boot_logo_enable =
								current_config.boot_logo_enable ? 0u : 1u;
						}
						if (menu_osd_open_pending || status_osd_menu_open_busy()) {
							/* Rare: nav during staged open; retarget open buffer. */
							menu_osd_open_rebuild = begin_menu_item(
								menu_item, menu_pending_scanline, menu_pending_intensity, menu_pending_ntsc);
							menu_osd_open_pending = true;
							menu_osd_refresh_pending = false;
							menu_osd_nav_refresh_pending = false;
							if (menu_osd_open_rebuild) {
								osd_ur_mask_black(100000u);
							}
						} else {
							menu_osd_refresh_pending = true;
						}
					} else if (up_pressed || down_pressed) {
						uint32_t prev_item = menu_item;
						if (down_pressed) {
							menu_item = (menu_item + 1u) % MENU_ITEM_COUNT;
						} else {
							menu_item = (menu_item == 0u) ? (MENU_ITEM_COUNT - 1u) : (menu_item - 1u);
						}
						/* Format the line that would be shown after this Up/Down. */
						char ud_text[BOOT_LOGO_NCHARS + 1];
						format_menu_item(menu_item, menu_pending_scanline, menu_pending_intensity,
							menu_pending_ntsc, ud_text, sizeof(ud_text));
						/* If index and rendered OSD string are unchanged - or the displayed
						 * line would not change - do NOT schedule OSD rebuild / partial
						 * glyph update / black mask (deferred redraw starves encode -> red).
						 * Keep L/R live preview behaviour. */
						if (menu_item == prev_item || menu_osd_body_eq(ud_text)) {
							menu_osd_refresh_pending = false;
							menu_osd_nav_refresh_pending = false;
						} else if (menu_osd_open_pending || status_osd_menu_open_busy()) {
							menu_osd_open_rebuild = begin_menu_item(
								menu_item, menu_pending_scanline, menu_pending_intensity, menu_pending_ntsc);
							menu_osd_open_pending = true;
							menu_osd_refresh_pending = false;
							menu_osd_nav_refresh_pending = false;
							if (menu_osd_open_rebuild) {
								osd_ur_mask_black(100000u);
							}
						} else {
							/* Defer glyph rewrite to next vblank (not LATCH / mid-active). */
							menu_osd_nav_refresh_pending = true;
							menu_osd_refresh_pending = false;
						}
					}
				}

				pad_previous = pad_current;
				pad_st = PAD_SR_LATCH;
				break;
			}
		}
		core0_persist_config_if_due(now);
	}

    return 0;
}
