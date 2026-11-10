#ifndef CONSOLE_MD
#error "md_bt.c is only built for the Mega Drive targets"
#endif

#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/cyw43_arch.h"
#include "hardware/gpio.h"
#include "hardware/pio.h"

#include "btstack_run_loop.h"
#include "uni.h"

#include "dvi.h"
#include "osd_menu.h"
#include "md_bt.h"

extern struct dvi_inst dvi0;

/* Pairing switch. Active low, pull-up. Not a CYW43 pin. */
#define MD_BT_PAIR_PIN 8u
#define MD_BT_LONG_PRESS_US 1500000
#define MD_BT_POLL_MS 1
#define MD_BT_LED_HALF_MS 250

static btstack_timer_source_t pair_timer;
static absolute_time_t pair_down_at;
static bool pair_down;
static bool pair_long_fired;
static int md_bt_paired;
static bool md_bt_led_on;
static bool md_bt_led_phase_on;
static uint16_t md_bt_led_ms;

static void md_bt_led_set(bool on)
{
	if (on == md_bt_led_on) {
		return;
	}
	md_bt_led_on = on;
	cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, on);
}

static void md_bt_led_service(void)
{
	if (md_bt_paired > 0) {
		md_bt_led_set(true);
		return;
	}
	if (md_bt_led_ms < MD_BT_LED_HALF_MS) {
		md_bt_led_ms++;
		return;
	}
	md_bt_led_ms = 0;
	md_bt_led_phase_on = !md_bt_led_phase_on;
	md_bt_led_set(md_bt_led_phase_on);
}

static void md_bt_set_paired(int count)
{
	if (count < 0) {
		count = 0;
	}
	if (md_bt_paired > 0 && count == 0) {
		md_bt_led_phase_on = true;
		md_bt_led_ms = 0;
	}
	md_bt_paired = count;
}

static void md_bt_log_pio(void)
{
	uint pio_i;
	uint sm;

	printf("md_bt: claimed PIO SMs");
	for (pio_i = 0; pio_i < NUM_PIOS; pio_i++) {
		PIO pio = pio_get_instance(pio_i);
		for (sm = 0; sm < NUM_PIO_STATE_MACHINES; sm++) {
			if (pio_sm_is_claimed(pio, sm)) {
				printf(" pio%u.sm%u", pio_i, sm);
			}
		}
	}
	printf("\n");
}

static void pair_poll(btstack_timer_source_t *ts)
{
	bool pressed = !gpio_get(MD_BT_PAIR_PIN);

	if (pressed && !pair_down) {
		pair_down = true;
		pair_long_fired = false;
		pair_down_at = get_absolute_time();
	} else if (pressed && pair_down && !pair_long_fired &&
		   absolute_time_diff_us(pair_down_at, get_absolute_time()) >= MD_BT_LONG_PRESS_US) {
		pair_long_fired = true;
		printf("md_bt: GPIO8 held, forget keys and scan\n");
		stdio_flush();
		uni_bt_del_keys_unsafe();
		uni_bt_start_scanning_and_autoconnect_unsafe();
	} else if (!pressed && pair_down) {
		if (!pair_long_fired) {
			printf("md_bt: GPIO8, scan\n");
			stdio_flush();
			uni_bt_start_scanning_and_autoconnect_unsafe();
		}
		pair_down = false;
	}

	osd_menu_frame_tick(dvi0.timing_state.v_state == DVI_STATE_ACTIVE);
	md_bt_led_service();

	btstack_run_loop_set_timer(ts, MD_BT_POLL_MS);
	btstack_run_loop_add_timer(ts);
}

static void md_bt_init(int argc, const char **argv)
{
	(void)argc;
	(void)argv;
	printf("md_bt: init\n");
}

static void md_bt_on_init_complete(void)
{
	printf("md_bt: radio up, scanning\n");
	stdio_flush();
	uni_bt_start_scanning_and_autoconnect_unsafe();

	md_bt_led_phase_on = true;
	md_bt_led_ms = 0;
	md_bt_led_set(true);

	btstack_run_loop_set_timer_handler(&pair_timer, pair_poll);
	btstack_run_loop_set_timer(&pair_timer, 20);
	btstack_run_loop_add_timer(&pair_timer);
}

static uni_error_t md_bt_on_device_discovered(bd_addr_t addr, const char *name, uint16_t cod, uint8_t rssi)
{
	(void)addr;
	(void)cod;
	printf("md_bt: found '%s' rssi %u\n", name ? name : "", rssi);
	stdio_flush();
	return UNI_ERROR_SUCCESS;
}

static void md_bt_on_device_connected(uni_hid_device_t *d)
{
	printf("md_bt: connected '%s'\n", d->name);
	stdio_flush();
}

static void md_bt_on_device_disconnected(uni_hid_device_t *d)
{
	printf("md_bt: disconnected '%s'\n", d->name);
	stdio_flush();
	if (uni_bt_conn_get_state(&d->conn) == UNI_BT_CONN_STATE_DEVICE_READY) {
		md_bt_set_paired(md_bt_paired - 1);
	}
}

static uni_error_t md_bt_on_device_ready(uni_hid_device_t *d)
{
	printf("md_bt: ready '%s'\n", d->name);
	stdio_flush();
	md_bt_set_paired(md_bt_paired + 1);
	return UNI_ERROR_SUCCESS;
}

static void md_bt_log_edge(bool now, bool was, const char *name)
{
	if (now && !was) {
		printf("md_bt: %s\n", name);
		stdio_flush();
	}
}

/* D-pad and face buttons only. Sticks and triggers are ignored.
 * 1 Cross, 2 Circle, 3 Square, 4 Triangle, Start is Options.
 * The menu uses 1, 2, and Start. 3 and 4 are logged. */
static void md_bt_on_controller_data(uni_hid_device_t *d, uni_controller_t *ctl)
{
	static osd_menu_pad_t prev;
	static bool prev_b3;
	static bool prev_b4;
	osd_menu_pad_t cur;
	const uni_gamepad_t *gp;
	bool b3;
	bool b4;
	bool menu_same;

	(void)d;
	if (ctl->klass != UNI_CONTROLLER_CLASS_GAMEPAD) {
		return;
	}
	gp = &ctl->gamepad;
	cur.up = (gp->dpad & DPAD_UP) != 0;
	cur.down = (gp->dpad & DPAD_DOWN) != 0;
	cur.left = (gp->dpad & DPAD_LEFT) != 0;
	cur.right = (gp->dpad & DPAD_RIGHT) != 0;
	cur.b1 = (gp->buttons & BUTTON_A) != 0;
	cur.b2 = (gp->buttons & BUTTON_B) != 0;
	cur.pause = (gp->misc_buttons & MISC_BUTTON_START) != 0;
	b3 = (gp->buttons & BUTTON_X) != 0;
	b4 = (gp->buttons & BUTTON_Y) != 0;

	menu_same = cur.up == prev.up && cur.down == prev.down
		&& cur.left == prev.left && cur.right == prev.right
		&& cur.b1 == prev.b1 && cur.b2 == prev.b2
		&& cur.pause == prev.pause;
	if (menu_same && b3 == prev_b3 && b4 == prev_b4) {
		return;
	}

	md_bt_log_edge(cur.up, prev.up, "up");
	md_bt_log_edge(cur.down, prev.down, "down");
	md_bt_log_edge(cur.left, prev.left, "left");
	md_bt_log_edge(cur.right, prev.right, "right");
	md_bt_log_edge(cur.b1, prev.b1, "1");
	md_bt_log_edge(cur.b2, prev.b2, "2");
	md_bt_log_edge(b3, prev_b3, "3");
	md_bt_log_edge(b4, prev_b4, "4");
	md_bt_log_edge(cur.pause, prev.pause, "start");

	if (!menu_same) {
		osd_menu_pad_apply(&cur,
			cur.pause && !prev.pause,
			cur.b1 && !prev.b1,
			cur.b2 && !prev.b2,
			cur.left && !prev.left,
			cur.right && !prev.right,
			cur.up && !prev.up,
			cur.down && !prev.down);
	}
	prev = cur;
	prev_b3 = b3;
	prev_b4 = b4;
}

/* Called with no NULL check as soon as scanning is turned on. */
static void md_bt_on_oob_event(uni_platform_oob_event_t event, void *data)
{
	if (event == UNI_PLATFORM_OOB_BLUETOOTH_ENABLED) {
		printf("md_bt: bluetooth enabled %d\n", (int)(uintptr_t)data);
		stdio_flush();
	}
}

static struct uni_platform *md_bt_platform(void)
{
	static struct uni_platform plat = {
		.name = "RGBlast",
		.init = md_bt_init,
		.on_init_complete = md_bt_on_init_complete,
		.on_device_discovered = md_bt_on_device_discovered,
		.on_device_connected = md_bt_on_device_connected,
		.on_device_disconnected = md_bt_on_device_disconnected,
		.on_device_ready = md_bt_on_device_ready,
		.on_controller_data = md_bt_on_controller_data,
		.on_oob_event = md_bt_on_oob_event,
	};

	return &plat;
}

void md_bt_start(void)
{
	int rc;

	gpio_init(MD_BT_PAIR_PIN);
	gpio_set_dir(MD_BT_PAIR_PIN, GPIO_IN);
	gpio_set_pulls(MD_BT_PAIR_PIN, true, false);

	printf("md_bt: CYW43 clk %u dat %u cs %u reg_on %u pair %u\n",
	       (unsigned)CYW43_DEFAULT_PIN_WL_CLOCK,
	       (unsigned)CYW43_DEFAULT_PIN_WL_DATA_OUT,
	       (unsigned)CYW43_DEFAULT_PIN_WL_CS,
	       (unsigned)CYW43_DEFAULT_PIN_WL_REG_ON,
	       (unsigned)MD_BT_PAIR_PIN);
	stdio_flush();

	rc = cyw43_arch_init();
	md_bt_log_pio();
	stdio_flush();
	if (rc) {
		printf("md_bt: cyw43_arch_init failed %d\n", rc);
		stdio_flush();
		return;
	}

	uni_platform_set_custom(md_bt_platform());
	uni_init(0, NULL);
	btstack_run_loop_execute();
}
