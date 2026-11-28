/*
 * Pico SDK / cyw43-driver glue layer (compiled without Inferno lib.h headers
 * to avoid newlib <string.h> conflicts with Inferno's ../port/lib.h).
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>

#include "pico.h"
#include "gpio.h"
#include "hardware_structs/iobank0.h"
#include "irq.h"
#include "pico_time.h"
#include "unique_id.h"
#include "cyw43.h"
#include "cyw43_country.h"

#ifndef CYW43_GPIO_IRQ_HANDLER_PRIORITY
#define CYW43_GPIO_IRQ_HANDLER_PRIORITY 0x40
#endif

/* Hooks implemented in ethercyw43.c (Inferno side) */
extern int ethercyw43_lock(void);
extern int ethercyw43_unlock(void);
extern void ethercyw43_wakeup(void);
extern void ethercyw43_rx(const uint8_t *buf, int len);
extern void ethercyw43_link(int up);
extern void ethercyw43_panic(const char *msg);

static volatile int cyw43_irq_registered;
static volatile int cyw43_irq_pending;
static volatile uint32_t cyw43_irq_count;
static uint32_t last_sleep_check_ms;

static void
cyw43_set_irq_enabled(bool enabled)
{
	/* CYW43 GPIO IRQ is registered on Core 0 (proc0_irq_ctrl).
	 * Explicitly target proc0_irq_ctrl via atomic hardware SET/CLR aliases
	 * so calls from Core 1 still mask/unmask Core 0's IO_IRQ_BANK0 safely.
	 */
	uint32_t gpio = CYW43_PIN_WL_HOST_WAKE;
	uint32_t mask = GPIO_IRQ_LEVEL_HIGH << (4 * (gpio & 7u));
	io_rw_32 *en_reg = &iobank0_hw->proc0_irq_ctrl.inte[gpio >> 3u];
	if (enabled)
		hw_set_bits(en_reg, mask);
	else
		hw_clear_bits(en_reg, mask);
}

static void
cyw43_gpio_irq_handler(void)
{
	uint32_t events = gpio_get_irq_event_mask(CYW43_PIN_WL_HOST_WAKE);
	if (events & GPIO_IRQ_LEVEL_HIGH) {
		cyw43_set_irq_enabled(false);
		cyw43_irq_pending = 1;
		cyw43_irq_count++;
	}
}

void
cyw43_thread_enter(void)
{
	if (ethercyw43_lock() == 1 && cyw43_irq_registered) {
		cyw43_set_irq_enabled(false);
	}
}

void
cyw43_thread_exit(void)
{
	if (ethercyw43_unlock() == 0 && cyw43_irq_registered && cyw43_poll != NULL) {
		cyw43_set_irq_enabled(true);
	}
}

void
cyw43_thread_lock_check(void)
{
}

void
cyw43_delay_ms(uint32_t ms)
{
	busy_wait_ms(ms);
}

void
cyw43_delay_us(uint32_t us)
{
	busy_wait_us_32(us);
}

void
cyw43_await_background_or_timeout_us(uint32_t timeout_us)
{
	uint32_t start = time_us_32();
	while ((uint32_t)(time_us_32() - start) < timeout_us) {
		if (gpio_get(CYW43_PIN_WL_HOST_WAKE)) {
			return;
		}
		busy_wait_us_32(50);
	}
}

void
cyw43_schedule_internal_poll_dispatch(void (*func)(void))
{
	(void)func;
	cyw43_irq_pending = 1;
	ethercyw43_wakeup();
}

void
cyw43_post_poll_hook(void)
{
	/* Re-enabled cleanly on top-level cyw43_thread_exit() */
}

void
cyw43_hal_generate_laa_mac(int idx, uint8_t buf[6])
{
	pico_unique_board_id_t board_id;
	(void)idx;
	pico_get_unique_board_id(&board_id);
	memcpy(buf, &board_id.id[2], 6);
	buf[0] &= (uint8_t)~0x1;
	buf[0] |= 0x2;
}

void
cyw43_hal_get_mac(int idx, uint8_t buf[6])
{
	(void)idx;
	memcpy(buf, cyw43_state.mac, 6);
}

uint32_t
storage_read_blocks(uint8_t *dest, uint32_t block_num, uint32_t num_blocks)
{
	(void)dest;
	(void)block_num;
	(void)num_blocks;
	ethercyw43_panic("cyw43: storage_read_blocks unsupported");
	return 0;
}

struct pbuf;
uint16_t
pbuf_copy_partial(const struct pbuf *p, void *dataptr, uint16_t len, uint16_t offset)
{
	(void)p;
	(void)dataptr;
	(void)len;
	(void)offset;
	ethercyw43_panic("cyw43: pbuf_copy_partial unsupported");
	return 0;
}

void
cyw43_cb_tcpip_init(cyw43_t *self, int itf)
{
	(void)self;
	(void)itf;
}

void
cyw43_cb_tcpip_deinit(cyw43_t *self, int itf)
{
	(void)self;
	if (itf == CYW43_ITF_STA) {
		ethercyw43_link(0);
	}
}

void
cyw43_cb_tcpip_set_link_up(cyw43_t *self, int itf)
{
	(void)self;
	if (itf == CYW43_ITF_STA) {
		ethercyw43_link(1);
	}
}

void
cyw43_cb_tcpip_set_link_down(cyw43_t *self, int itf)
{
	(void)self;
	if (itf == CYW43_ITF_STA) {
		ethercyw43_link(0);
	}
}

void
cyw43_cb_process_ethernet(void *cb_data, int itf, size_t len, const uint8_t *buf)
{
	(void)cb_data;
	if (itf == CYW43_ITF_STA && len > 0) {
		ethercyw43_rx(buf, (int)len);
	}
}

/*
 * API called by ethercyw43.c
 */

int
picow_wifi_init(uint8_t mac_out[6])
{
	cyw43_init(&cyw43_state);
	cyw43_state.trace_flags = 0;

	gpio_add_raw_irq_handler_with_order_priority(
		CYW43_PIN_WL_HOST_WAKE,
		cyw43_gpio_irq_handler,
		CYW43_GPIO_IRQ_HANDLER_PRIORITY);
	irq_set_enabled(IO_IRQ_BANK0, true);
	cyw43_irq_registered = 1;

	cyw43_wifi_set_up(&cyw43_state, CYW43_ITF_STA, true, CYW43_COUNTRY_WORLDWIDE);
	if (cyw43_poll == NULL) {
		return -1;
	}

	/* Disable power-save for low-latency responsiveness */
	cyw43_wifi_pm(&cyw43_state, CYW43_NO_POWERSAVE_MODE);

	memcpy(mac_out, cyw43_state.mac, 6);
	last_sleep_check_ms = cyw43_hal_ticks_ms();

	/* Turn on onboard Pico W LED (CYW43 GPIO 0) */
	cyw43_gpio_set(&cyw43_state, CYW43_WL_GPIO_LED_PIN, true);
	return 0;
}

int
picow_wifi_has_work(void)
{
	if (cyw43_irq_pending)
		return 1;
	if (cyw43_poll != NULL && gpio_get(CYW43_PIN_WL_HOST_WAKE))
		return 1;
	return 0;
}

void
picow_wifi_poll(void)
{
	cyw43_irq_pending = 0;
	if (cyw43_poll == NULL)
		return;

	uint32_t now = cyw43_hal_ticks_ms();
	cyw43_thread_enter();
	if ((uint32_t)(now - last_sleep_check_ms) >= 50) {
		last_sleep_check_ms = now;
		if (cyw43_sleep > 0)
			cyw43_sleep--;
	}
	cyw43_poll();
	cyw43_thread_exit();
}

int
picow_wifi_send(const uint8_t *buf, int len)
{
	if (cyw43_poll == NULL || len <= 0)
		return -1;
	return cyw43_send_ethernet(&cyw43_state, CYW43_ITF_STA, (size_t)len, buf, false);
}

int
picow_wifi_join(const char *ssid, const char *pass)
{
	uint32_t auth = (pass[0] == '\0') ? CYW43_AUTH_OPEN : CYW43_AUTH_WPA2_MIXED_PSK;
	return cyw43_wifi_join(&cyw43_state,
		strlen(ssid), (const uint8_t *)ssid,
		strlen(pass), (const uint8_t *)pass,
		auth, NULL, CYW43_CHANNEL_NONE);
}

int
picow_wifi_leave(void)
{
	return cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
}

void
picow_wifi_led(int on)
{
	if (cyw43_poll != NULL)
		cyw43_gpio_set(&cyw43_state, CYW43_WL_GPIO_LED_PIN, on != 0);
}

void
picow_wifi_set_trace(uint32_t flags)
{
	cyw43_state.trace_flags = flags;
}

void
picow_wifi_multicast(uint8_t *addr, int add)
{
	if (cyw43_poll != NULL)
		cyw43_wifi_update_multicast_filter(&cyw43_state, addr, add != 0);
}

int
picow_wifi_status(int *rssi_out, uint8_t bssid_out[6], uint32_t *irqs_out)
{
	int st = cyw43_wifi_link_status(&cyw43_state, CYW43_ITF_STA);
	int32_t rssi = 0;

	memset(bssid_out, 0, 6);
	if (st == CYW43_LINK_JOIN || st == CYW43_LINK_NOIP || st == CYW43_LINK_UP) {
		cyw43_wifi_get_rssi(&cyw43_state, &rssi);
		cyw43_wifi_get_bssid(&cyw43_state, bssid_out);
	}
	if (rssi_out)
		*rssi_out = (int)rssi;
	if (irqs_out)
		*irqs_out = cyw43_irq_count;
	return st;
}

const char *
picow_wifi_status_name(int st)
{
	switch (st) {
	case CYW43_LINK_DOWN: return "down";
	case CYW43_LINK_JOIN: return "join";
	case CYW43_LINK_NOIP: return "noip";
	case CYW43_LINK_UP: return "up";
	case CYW43_LINK_FAIL: return "fail";
	case CYW43_LINK_NONET: return "nonet";
	case CYW43_LINK_BADAUTH: return "badauth";
	default: return "unknown";
	}
}
