/*
 * Bare-metal RP2040 USB 1.1 Host HID Boot-Protocol Mouse driver.
 *
 * Uses the RP2040 built-in USB host controller (usb_hw / usbh_dpram) directly
 * without TinyUSB (~100 B RAM footprint, zero extra kprocs). Supports both
 * Low-Speed (1.5 Mbps) and Full-Speed (12 Mbps) wired and wireless HID mice,
 * multi-interface receivers (selects the HID Mouse interface), and hot-plug.
 *
 * Compiled without Inferno lib.h headers (like kbd_pico.c / cyw43_pico.c)
 * to avoid newlib <string.h> conflicts.
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "pico.h"
#include "resets.h"
#include "timer.h"
#include "hardware_structs/usb.h"
#include "hardware_regs/usb.h"

extern int printf(const char *, ...);
extern void mousetrack(int b, int x, int y, int isdelta);
extern void cursorenable(void);

#define usb_hw_set   hw_set_alias(usb_hw)
#define usb_hw_clear hw_clear_alias(usb_hw)

#define SIE_CTRL_HOST_BASE (USB_SIE_CTRL_SOF_EN_BITS | \
                            USB_SIE_CTRL_KEEP_ALIVE_EN_BITS | \
                            USB_SIE_CTRL_PULLDOWN_EN_BITS | \
                            USB_SIE_CTRL_VBUS_EN_BITS | \
                            USB_SIE_CTRL_EP0_INT_1BUF_BITS)

#define SIE_ERR_BITS (USB_SIE_STATUS_STALL_REC_BITS | \
                      USB_SIE_STATUS_RX_TIMEOUT_BITS | \
                      USB_SIE_STATUS_RX_OVERFLOW_BITS | \
                      USB_SIE_STATUS_BIT_STUFF_ERROR_BITS | \
                      USB_SIE_STATUS_CRC_ERROR_BITS | \
                      USB_SIE_STATUS_DATA_SEQ_ERROR_BITS)

/* DPRAM layout: epx_data starts at offset 0x180 */
#define EPX_DATA_OFFSET   0x180u
#define INT0_DATA_OFFSET  0x200u   /* epx_data[128], 64-byte aligned */
#define INT0_BUF_STATUS   (1u << 2) /* IEP1 completion bit in usb_hw->buf_status */

enum {
	USBM_DETACHED = 0,
	USBM_DEBOUNCE,
	USBM_RESETTING,
	USBM_SETTLE,
	USBM_ACTIVE,
	USBM_FAILED,
};

static int      g_usb_inited = 0;
static int      g_state = USBM_DETACHED;
static uint64_t g_state_ts = 0;
static int      g_retries = 0;
static uint8_t  g_speed = 0;       /* 1 = LS, 2 = FS */
static uint8_t  g_ep0_mps = 8;
static uint8_t  g_dev_addr = 1;
static uint8_t  g_mouse_if = 0;
static uint8_t  g_mouse_ep = 1;
static uint8_t  g_mouse_mps = 8;
static uint8_t  g_mouse_interval = 10;
static uint8_t  g_mouse_pid = 0;
static int      g_last_btns = 0;

static inline void
usb_delay_cycles(void)
{
	/* Wait >= 3 system clocks so 48 MHz USB clock domain latches DPRAM writes */
	__asm__ volatile ("nop\nnop\nnop\nnop\nnop\nnop\n");
}

static uint8_t
usb_bus_speed(void)
{
	return (uint8_t)((usb_hw->sie_status & USB_SIE_STATUS_SPEED_BITS) >> USB_SIE_STATUS_SPEED_LSB);
}

static void
usb_stop_epx(void)
{
	usb_hw->sie_ctrl = SIE_CTRL_HOST_BASE | USB_SIE_CTRL_STOP_TRANS_BITS;
	usb_delay_cycles();
	usb_hw->sie_ctrl = SIE_CTRL_HOST_BASE;
}

/*
 * Perform a single EPx transaction (SETUP, IN, or OUT) on dev_addr:ep.
 * Returns 0 on success, -1 on STALL, -2 on timeout/error.
 */
static int
usb_epx_trans(uint8_t dev_addr, uint8_t ep, uint32_t sie_flags,
              uint32_t buf_ctrl_val, uint32_t timeout_us)
{
	uint64_t start;

	/* Clear status flags */
	usb_hw_clear->sie_status = USB_SIE_STATUS_TRANS_COMPLETE_BITS | SIE_ERR_BITS | USB_SIE_STATUS_ACK_REC_BITS | USB_SIE_STATUS_NAK_REC_BITS;
	usb_hw_clear->buf_status = 1u;

	usb_hw->dev_addr_ctrl = (uint32_t)dev_addr | ((uint32_t)(ep & 0x0Fu) << USB_ADDR_ENDP_ENDPOINT_LSB);

	if (sie_flags & (USB_SIE_CTRL_SEND_DATA_BITS | USB_SIE_CTRL_RECEIVE_DATA_BITS)) {
		usbh_dpram->epx_ctrl = EP_CTRL_ENABLE_BITS |
		                       EP_CTRL_INTERRUPT_PER_BUFFER |
		                       (0u << EP_CTRL_BUFFER_TYPE_LSB) |
		                       EPX_DATA_OFFSET;
		usbh_dpram->epx_buf_ctrl = buf_ctrl_val & ~USB_BUF_CTRL_AVAIL;
		usb_delay_cycles();
		usbh_dpram->epx_buf_ctrl = buf_ctrl_val | USB_BUF_CTRL_AVAIL;
	}

	usb_hw->sie_ctrl = SIE_CTRL_HOST_BASE | sie_flags;
	usb_delay_cycles();
	usb_hw->sie_ctrl = SIE_CTRL_HOST_BASE | sie_flags | USB_SIE_CTRL_START_TRANS_BITS;

	start = time_us_64();
	for (;;) {
		uint32_t st = usb_hw->sie_status;
		if (st & USB_SIE_STATUS_TRANS_COMPLETE_BITS) {
			usb_hw_clear->sie_status = USB_SIE_STATUS_TRANS_COMPLETE_BITS;
			usb_hw_clear->buf_status = 1u;
			return 0;
		}
		if (st & USB_SIE_STATUS_STALL_REC_BITS) {
			usb_hw_clear->sie_status = USB_SIE_STATUS_STALL_REC_BITS;
			usb_stop_epx();
			return -1;
		}
		if (st & (USB_SIE_STATUS_RX_TIMEOUT_BITS | USB_SIE_STATUS_CRC_ERROR_BITS |
		          USB_SIE_STATUS_BIT_STUFF_ERROR_BITS | USB_SIE_STATUS_RX_OVERFLOW_BITS |
		          USB_SIE_STATUS_DATA_SEQ_ERROR_BITS)) {
			usb_hw_clear->sie_status = SIE_ERR_BITS;
			usb_stop_epx();
			return -2;
		}
		if (usb_bus_speed() == 0) {
			usb_stop_epx();
			return -2;
		}
		if ((time_us_64() - start) > timeout_us) {
			usb_stop_epx();
			return -2;
		}
		busy_wait_us(10);
	}
}

/*
 * Standard USB Control Transfer on EP0.
 * Returns number of data bytes transferred (>=0), or negative on error (-1 STALL, -2 err).
 */
static int
usb_ctrl_xfer(uint8_t dev_addr, uint8_t bmRequestType, uint8_t bRequest,
              uint16_t wValue, uint16_t wIndex, uint8_t *data, uint16_t wLength)
{
	int rc;
	int is_in = (bmRequestType & 0x80u) != 0;
	uint16_t xferred = 0;
	uint8_t pid = 1; /* DATA stage always starts with DATA1 */

	/* 1. SETUP stage */
	usbh_dpram->setup_packet[0] = bmRequestType;
	usbh_dpram->setup_packet[1] = bRequest;
	usbh_dpram->setup_packet[2] = (uint8_t)(wValue & 0xFFu);
	usbh_dpram->setup_packet[3] = (uint8_t)(wValue >> 8);
	usbh_dpram->setup_packet[4] = (uint8_t)(wIndex & 0xFFu);
	usbh_dpram->setup_packet[5] = (uint8_t)(wIndex >> 8);
	usbh_dpram->setup_packet[6] = (uint8_t)(wLength & 0xFFu);
	usbh_dpram->setup_packet[7] = (uint8_t)(wLength >> 8);

	rc = usb_epx_trans(dev_addr, 0, USB_SIE_CTRL_SEND_SETUP_BITS, 0, 100000);
	if (rc < 0)
		return rc;

	/* 2. Optional DATA stage */
	while (xferred < wLength) {
		uint16_t rem = wLength - xferred;
		uint16_t chunk = (rem > g_ep0_mps) ? g_ep0_mps : rem;
		uint32_t pid_bit = pid ? USB_BUF_CTRL_DATA1_PID : USB_BUF_CTRL_DATA0_PID;

		if (is_in) {
			rc = usb_epx_trans(dev_addr, 0, USB_SIE_CTRL_RECEIVE_DATA_BITS,
			                   chunk | pid_bit | USB_BUF_CTRL_LAST, 150000);
			if (rc < 0)
				return rc;
			uint16_t got = (uint16_t)(usbh_dpram->epx_buf_ctrl & USB_BUF_CTRL_LEN_MASK);
			if (got > chunk)
				got = chunk;
			if (data != NULL && got > 0)
				memcpy(data + xferred, (const void *)usbh_dpram->epx_data, got);
			xferred += got;
			pid ^= 1;
			if (got < chunk)
				break; /* Short packet terminates DATA stage */
		} else {
			if (data != NULL && chunk > 0)
				memcpy((void *)usbh_dpram->epx_data, data + xferred, chunk);
			rc = usb_epx_trans(dev_addr, 0, USB_SIE_CTRL_SEND_DATA_BITS,
			                   chunk | pid_bit | USB_BUF_CTRL_FULL | USB_BUF_CTRL_LAST, 150000);
			if (rc < 0)
				return rc;
			xferred += chunk;
			pid ^= 1;
		}
	}

	/* 3. STATUS stage (0-byte packet in opposite direction, always DATA1) */
	if (is_in && wLength > 0) {
		rc = usb_epx_trans(dev_addr, 0, USB_SIE_CTRL_SEND_DATA_BITS,
		                   0 | USB_BUF_CTRL_DATA1_PID | USB_BUF_CTRL_FULL | USB_BUF_CTRL_LAST, 150000);
	} else {
		rc = usb_epx_trans(dev_addr, 0, USB_SIE_CTRL_RECEIVE_DATA_BITS,
		                   0 | USB_BUF_CTRL_DATA1_PID | USB_BUF_CTRL_LAST, 150000);
	}
	if (rc < 0)
		return rc;

	return (int)xferred;
}

static void
usb_arm_mouse_int_ep(void)
{
	uint32_t pid_bit = g_mouse_pid ? USB_BUF_CTRL_DATA1_PID : USB_BUF_CTRL_DATA0_PID;
	uint32_t bc = (uint32_t)g_mouse_mps | pid_bit | USB_BUF_CTRL_LAST;

	usbh_dpram->int_ep_buffer_ctrl[0].ctrl = bc;
	usb_delay_cycles();
	usbh_dpram->int_ep_buffer_ctrl[0].ctrl = bc | USB_BUF_CTRL_AVAIL;
}

static int
usb_mouse_enumerate(void)
{
	uint8_t dev_desc[18];
	uint8_t cfg_buf[256];
	int rc;
	uint16_t vid, pid, total_len;
	uint8_t cfg_val = 1;
	int found_mouse = 0;
	int cur_if = -1;
	int cur_is_mouse = 0;
	int cur_is_boot = 0;
	int is_boot_mouse = 0;
	uint16_t off;

	g_ep0_mps = 8;
	g_dev_addr = 1;
	g_mouse_if = 0;
	g_mouse_ep = 1;
	g_mouse_mps = 8;
	g_mouse_interval = 10;
	g_mouse_pid = 0;

	/* Step 1: Read first 8 bytes of Device Descriptor at address 0 to get bMaxPacketSize0 */
	memset(dev_desc, 0, sizeof(dev_desc));
	rc = usb_ctrl_xfer(0, 0x80, 0x06, 0x0100, 0, dev_desc, 8);
	if (rc < 8) {
		printf("usb: GET_DESCRIPTOR(dev,8) failed (%d)\n", rc);
		return -1;
	}
	if (dev_desc[7] >= 8 && dev_desc[7] <= 64)
		g_ep0_mps = dev_desc[7];

	/* Step 2: SET_ADDRESS(1) */
	rc = usb_ctrl_xfer(0, 0x00, 0x05, g_dev_addr, 0, NULL, 0);
	if (rc < 0) {
		printf("usb: SET_ADDRESS failed (%d)\n", rc);
		return -1;
	}
	busy_wait_ms(10);

	/* Step 3: Read full 18-byte Device Descriptor at address 1 */
	rc = usb_ctrl_xfer(g_dev_addr, 0x80, 0x06, 0x0100, 0, dev_desc, 18);
	if (rc < 18) {
		printf("usb: GET_DESCRIPTOR(dev,18) failed (%d)\n", rc);
		return -1;
	}
	vid = (uint16_t)dev_desc[8] | ((uint16_t)dev_desc[9] << 8);
	pid = (uint16_t)dev_desc[10] | ((uint16_t)dev_desc[11] << 8);

	/* Step 4: Read 9-byte Configuration Descriptor header */
	memset(cfg_buf, 0, sizeof(cfg_buf));
	rc = usb_ctrl_xfer(g_dev_addr, 0x80, 0x06, 0x0200, 0, cfg_buf, 9);
	if (rc < 9) {
		printf("usb: GET_DESCRIPTOR(cfg,9) failed (%d)\n", rc);
		return -1;
	}
	total_len = (uint16_t)cfg_buf[2] | ((uint16_t)cfg_buf[3] << 8);
	cfg_val = cfg_buf[5];
	if (total_len > sizeof(cfg_buf))
		total_len = sizeof(cfg_buf);

	/* Step 5: Read full Configuration Descriptor */
	rc = usb_ctrl_xfer(g_dev_addr, 0x80, 0x06, 0x0200, 0, cfg_buf, total_len);
	if (rc < 9) {
		printf("usb: GET_DESCRIPTOR(cfg,%u) failed (%d)\n", (unsigned)total_len, rc);
		return -1;
	}

	/* Walk descriptors to locate HID Mouse interface & its Interrupt IN endpoint */
	off = 0;
	while (off + 2 <= (uint16_t)rc) {
		uint8_t dlen = cfg_buf[off];
		uint8_t dtype = cfg_buf[off + 1];
		if (dlen < 2 || off + dlen > (uint16_t)rc)
			break;
		if (dtype == 0x04 && dlen >= 9) {
			/* Interface Descriptor */
			cur_if = cfg_buf[off + 2];
			uint8_t iclass = cfg_buf[off + 5];
			uint8_t isub = cfg_buf[off + 6];
			uint8_t iproto = cfg_buf[off + 7];
			cur_is_mouse = (iclass == 0x03 && iproto == 0x02);
			cur_is_boot = (iclass == 0x03 && isub == 0x01 && iproto == 0x02);
		} else if (dtype == 0x05 && dlen >= 7 && cur_is_mouse) {
			/* Endpoint Descriptor */
			uint8_t ep_addr = cfg_buf[off + 2];
			uint8_t attr = cfg_buf[off + 3];
			uint16_t mps = (uint16_t)cfg_buf[off + 4] | ((uint16_t)cfg_buf[off + 5] << 8);
			uint8_t interval = cfg_buf[off + 6];
			if ((ep_addr & 0x80u) && ((attr & 0x03u) == 0x03u)) {
				if (!found_mouse || (cur_is_boot && !is_boot_mouse)) {
					g_mouse_if = (uint8_t)cur_if;
					g_mouse_ep = (uint8_t)(ep_addr & 0x0Fu);
					g_mouse_mps = (mps > 64) ? 64 : (mps < 3 ? 8 : (uint8_t)mps);
					g_mouse_interval = (interval < 1) ? 10 : interval;
					is_boot_mouse = cur_is_boot;
					found_mouse = 1;
				}
			}
		}
		off += dlen;
	}

	if (!found_mouse) {
		printf("usb: device %04x:%04x has no HID mouse interface\n", (unsigned)vid, (unsigned)pid);
		return -1;
	}

	/* Step 6: SET_CONFIGURATION */
	rc = usb_ctrl_xfer(g_dev_addr, 0x00, 0x09, cfg_val, 0, NULL, 0);
	if (rc < 0) {
		printf("usb: SET_CONFIGURATION(%u) failed (%d)\n", (unsigned)cfg_val, rc);
		return -1;
	}

	/* Step 7: SET_PROTOCOL(0 = Boot Protocol) -- ignore STALL if unsupported */
	if (is_boot_mouse) {
		usb_ctrl_xfer(g_dev_addr, 0x21, 0x0B, 0x0000, g_mouse_if, NULL, 0);
	}

	/* Step 8: SET_IDLE(0) -- ignore STALL if unsupported */
	usb_ctrl_xfer(g_dev_addr, 0x21, 0x0A, 0x0000, g_mouse_if, NULL, 0);

	/* Step 9: Configure RP2040 hardware Interrupt Endpoint 1 (slot 0) to poll the mouse */
	{
		uint32_t interval_field = (g_mouse_interval > 0) ? (uint32_t)(g_mouse_interval - 1) : 9u;
		if (interval_field > 1023u)
			interval_field = 1023u;

		usb_hw_clear->int_ep_ctrl = (1u << 1);
		usb_hw_clear->buf_status = INT0_BUF_STATUS;

		/* INTEP_DIR = 0 means IN in RP2040 host mode */
		usb_hw->int_ep_addr_ctrl[0] = (uint32_t)g_dev_addr |
		                              ((uint32_t)g_mouse_ep << USB_ADDR_ENDP1_ENDPOINT_LSB);

		usbh_dpram->int_ep_ctrl[0].ctrl = EP_CTRL_ENABLE_BITS |
		                                  EP_CTRL_INTERRUPT_PER_BUFFER |
		                                  (3u << EP_CTRL_BUFFER_TYPE_LSB) |
		                                  (interval_field << EP_CTRL_HOST_INTERRUPT_INTERVAL_LSB) |
		                                  INT0_DATA_OFFSET;

		g_mouse_pid = 0;
		g_last_btns = 0;
		usb_arm_mouse_int_ep();
		usb_hw_set->int_ep_ctrl = (1u << 1);
	}

	printf("usb: HID mouse ready (%04x:%04x, %s, if=%u ep=%u mps=%u int=%ums)\n",
	       (unsigned)vid, (unsigned)pid,
	       (g_speed == 1) ? "LS" : "FS",
	       (unsigned)g_mouse_if, (unsigned)g_mouse_ep,
	       (unsigned)g_mouse_mps, (unsigned)g_mouse_interval);
	return 0;
}

void
usb_mouse_init(void)
{
	if (g_usb_inited)
		return;

	reset_block(RESETS_RESET_USBCTRL_BITS);
	unreset_block_wait(RESETS_RESET_USBCTRL_BITS);

	memset((void *)usbh_dpram, 0, sizeof(*usbh_dpram));

	/* Mux to internal USB PHY and override VBUS detect for host mode */
	usb_hw->muxing = USB_USB_MUXING_TO_PHY_BITS | USB_USB_MUXING_SOFTCON_BITS;
	usb_hw->pwr = USB_USB_PWR_VBUS_DETECT_BITS | USB_USB_PWR_VBUS_DETECT_OVERRIDE_EN_BITS;

	/* Enable USB controller in Host mode */
	usb_hw->main_ctrl = USB_MAIN_CTRL_CONTROLLER_EN_BITS | USB_MAIN_CTRL_HOST_NDEVICE_BITS;
	usb_hw->nak_poll = (16u << USB_NAK_POLL_DELAY_FS_LSB) | (16u << USB_NAK_POLL_DELAY_LS_LSB);
	usb_hw->sie_ctrl = SIE_CTRL_HOST_BASE;
	usb_hw->inte = 0;

	g_state = USBM_DETACHED;
	g_retries = 0;
	g_usb_inited = 1;
	printf("usb: RP2040 host controller initialized (speed=%u)\n", (unsigned)usb_bus_speed());
}

void
usb_mouse_poll(void)
{
	uint8_t spd;
	uint64_t now;

	if (!g_usb_inited)
		return;

	spd = usb_bus_speed();
	now = time_us_64();

	switch (g_state) {
	case USBM_DETACHED:
		if (spd == 1 || spd == 2) {
			g_speed = spd;
			g_state = USBM_DEBOUNCE;
			g_state_ts = now;
			g_retries = 0;
			printf("usb: device attached (%s)\n", (spd == 1) ? "LS 1.5Mbps" : "FS 12Mbps");
		}
		break;

	case USBM_DEBOUNCE:
		if (spd == 0) {
			g_state = USBM_DETACHED;
			break;
		}
		if ((now - g_state_ts) >= 150000ULL) {
			/* Issue USB bus reset (SE0 >= 10ms) */
			usb_hw_clear->int_ep_ctrl = (1u << 1);
			usb_hw_clear->sie_status = USB_SIE_STATUS_BUS_RESET_BITS | SIE_ERR_BITS;
			usb_hw_set->sie_ctrl = USB_SIE_CTRL_RESET_BUS_BITS;
			g_state = USBM_RESETTING;
			g_state_ts = now;
		}
		break;

	case USBM_RESETTING:
		if ((usb_hw->sie_ctrl & USB_SIE_CTRL_RESET_BUS_BITS) == 0) {
			g_state = USBM_SETTLE;
			g_state_ts = now;
		} else if ((now - g_state_ts) > 100000ULL) {
			usb_hw_clear->sie_ctrl = USB_SIE_CTRL_RESET_BUS_BITS;
			g_state = USBM_SETTLE;
			g_state_ts = now;
		}
		break;

	case USBM_SETTLE:
		if ((now - g_state_ts) < 60000ULL)
			break;
		if (spd == 0) {
			g_state = USBM_DETACHED;
			break;
		}
		g_speed = spd;
		if (usb_mouse_enumerate() == 0) {
			g_state = USBM_ACTIVE;
			cursorenable();
		} else {
			g_retries++;
			if (g_retries < 3) {
				g_state = USBM_DEBOUNCE;
				g_state_ts = now;
			} else {
				printf("usb: enumeration failed after %d tries\n", g_retries);
				g_state = USBM_FAILED;
			}
		}
		break;

	case USBM_ACTIVE:
		if (spd == 0) {
			usb_hw_clear->int_ep_ctrl = (1u << 1);
			usb_hw_clear->buf_status = INT0_BUF_STATUS;
			if (g_last_btns != 0) {
				g_last_btns = 0;
				mousetrack(0, 0, 0, 1);
			}
			printf("usb: mouse disconnected\n");
			g_state = USBM_DETACHED;
			break;
		}

		if (usb_hw->buf_status & INT0_BUF_STATUS) {
			uint32_t bc = usbh_dpram->int_ep_buffer_ctrl[0].ctrl;
			uint16_t len = (uint16_t)(bc & USB_BUF_CTRL_LEN_MASK);
			const uint8_t *rep = (const uint8_t *)usbh_dpram + INT0_DATA_OFFSET;

			usb_hw_clear->buf_status = INT0_BUF_STATUS;

			if (len >= 3) {
				uint8_t rawb = rep[0];
				int8_t dx = (int8_t)rep[1];
				int8_t dy = (int8_t)rep[2];
				int8_t wheel = (len >= 4) ? (int8_t)rep[3] : 0;

				/* USB HID Boot Mouse: bit0=Left, bit1=Right, bit2=Middle
				 * Inferno devpointer: bit0=Left(1), bit1=Middle(2), bit2=Right(4)
				 */
				int btns = 0;
				if (rawb & 0x01u) btns |= 1;
				if (rawb & 0x04u) btns |= 2;
				if (rawb & 0x02u) btns |= 4;
				g_last_btns = btns;

				if (wheel > 0) {
					mousetrack(btns | 8, dx, dy, 1);
					mousetrack(btns, 0, 0, 1);
				} else if (wheel < 0) {
					mousetrack(btns | 16, dx, dy, 1);
					mousetrack(btns, 0, 0, 1);
				} else {
					mousetrack(btns, dx, dy, 1);
				}
			}

			g_mouse_pid ^= 1;
			usb_arm_mouse_int_ep();
		} else if (usb_hw->sie_status & USB_SIE_STATUS_DATA_SEQ_ERROR_BITS) {
			/* Resync DATA0/1 toggle if a packet was dropped */
			usb_hw_clear->sie_status = USB_SIE_STATUS_DATA_SEQ_ERROR_BITS;
			g_mouse_pid ^= 1;
			usb_arm_mouse_int_ep();
		}
		break;

	case USBM_FAILED:
		if (spd == 0)
			g_state = USBM_DETACHED;
		break;
	}
}
