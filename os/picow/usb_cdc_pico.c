/*
 * Bare-metal RP2040 USB CDC ACM (virtual UART over USB) driver.
 * Enumerates on host Linux as /dev/ttyACM0 (VID 0x2E8A, PID 0x000A).
 *
 * Uses USBCTRL_IRQ (IRQ 5) in RP2040 USB Device mode.
 * Does NOT touch UART0 (GP0/GP1), keeping GP0..GP4 free for VGA Red.
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "pico.h"
#include "resets.h"
#include "irq.h"
#include "sync.h"
#include "hardware_structs/usb.h"
#include "hardware_regs/usb.h"
#include "hardware_regs/intctrl.h"

#define usb_hw_set   ((usb_hw_t *)hw_set_alias_untyped(usb_hw))
#define usb_hw_clear ((usb_hw_t *)hw_clear_alias_untyped(usb_hw))

/* USB standard request codes */
#define USB_REQ_GET_STATUS        0x00
#define USB_REQ_CLEAR_FEATURE     0x01
#define USB_REQ_SET_FEATURE       0x03
#define USB_REQ_SET_ADDRESS       0x05
#define USB_REQ_GET_DESCRIPTOR    0x06
#define USB_REQ_GET_CONFIGURATION 0x08
#define USB_REQ_SET_CONFIGURATION 0x09

/* USB descriptor types */
#define USB_DT_DEVICE             0x01
#define USB_DT_CONFIG             0x02
#define USB_DT_STRING             0x03
#define USB_DT_INTERFACE          0x04
#define USB_DT_ENDPOINT           0x05

/* CDC ACM class requests */
#define CDC_REQ_SET_LINE_CODING        0x20
#define CDC_REQ_GET_LINE_CODING        0x21
#define CDC_REQ_SET_CONTROL_LINE_STATE 0x22
#define CDC_REQ_SEND_BREAK             0x23

#define USB_TRANSFER_TYPE_BULK      2u
#define USB_TRANSFER_TYPE_INTERRUPT 3u

/* DPRAM offsets for EP1 IN, EP2 OUT, EP2 IN (64-byte aligned, >= 0x180) */
#define EP1_IN_BUF_OFF   0x180u
#define EP2_OUT_BUF_OFF  0x1C0u
#define EP2_IN_BUF_OFF   0x200u

#define EP1_IN_BUF   ((volatile uint8_t *)(USBCTRL_DPRAM_BASE + EP1_IN_BUF_OFF))
#define EP2_OUT_BUF  ((volatile uint8_t *)(USBCTRL_DPRAM_BASE + EP2_OUT_BUF_OFF))
#define EP2_IN_BUF   ((volatile uint8_t *)(USBCTRL_DPRAM_BASE + EP2_IN_BUF_OFF))

#define CDC_TX_BUFSZ 1024u
#define CDC_RX_BUFSZ 256u

static const uint8_t dev_desc[18] = {
	18,             /* bLength */
	USB_DT_DEVICE,  /* bDescriptorType */
	0x10, 0x01,     /* bcdUSB 1.10 */
	0x02,           /* bDeviceClass: CDC */
	0x00,           /* bDeviceSubClass */
	0x00,           /* bDeviceProtocol */
	64,             /* bMaxPacketSize0 */
	0x8A, 0x2E,     /* idVendor: 0x2E8A (Raspberry Pi) */
	0x0A, 0x00,     /* idProduct: 0x000A (Pico SDK CDC) */
	0x00, 0x01,     /* bcdDevice 1.00 */
	1,              /* iManufacturer */
	2,              /* iProduct */
	3,              /* iSerialNumber */
	1               /* bNumConfigurations */
};

static const uint8_t cfg_desc[67] = {
	/* Configuration Descriptor (9) */
	9, USB_DT_CONFIG,
	67 & 0xFF, 67 >> 8,
	2,              /* bNumInterfaces */
	1,              /* bConfigurationValue */
	0,              /* iConfiguration */
	0x80,           /* bmAttributes: bus-powered */
	250,            /* bMaxPower: 500 mA */

	/* Interface 0: CDC Communication Class (9) */
	9, USB_DT_INTERFACE,
	0,              /* bInterfaceNumber */
	0,              /* bAlternateSetting */
	1,              /* bNumEndpoints */
	0x02,           /* bInterfaceClass: CDC */
	0x02,           /* bInterfaceSubClass: ACM */
	0x00,           /* bInterfaceProtocol: none */
	0,              /* iInterface */

	/* CDC Header Functional Descriptor (5) */
	5, 0x24, 0x00, 0x10, 0x01,

	/* CDC Call Management Functional Descriptor (5) */
	5, 0x24, 0x01, 0x00, 0x01,

	/* CDC ACM Functional Descriptor (4) */
	4, 0x24, 0x02, 0x02,

	/* CDC Union Functional Descriptor (5) */
	5, 0x24, 0x06, 0x00, 0x01,

	/* Endpoint 1 IN: Interrupt Notification (7) */
	7, USB_DT_ENDPOINT,
	0x81,           /* bEndpointAddress: EP1 IN */
	0x03,           /* bmAttributes: Interrupt */
	8, 0,           /* wMaxPacketSize: 8 */
	16,             /* bInterval: 16 ms */

	/* Interface 1: CDC Data Class (9) */
	9, USB_DT_INTERFACE,
	1,              /* bInterfaceNumber */
	0,              /* bAlternateSetting */
	2,              /* bNumEndpoints */
	0x0A,           /* bInterfaceClass: CDC Data */
	0x00,           /* bInterfaceSubClass */
	0x00,           /* bInterfaceProtocol */
	0,              /* iInterface */

	/* Endpoint 2 OUT: Bulk RX (7) */
	7, USB_DT_ENDPOINT,
	0x02,           /* bEndpointAddress: EP2 OUT */
	0x02,           /* bmAttributes: Bulk */
	64, 0,          /* wMaxPacketSize: 64 */
	0,              /* bInterval */

	/* Endpoint 2 IN: Bulk TX (7) */
	7, USB_DT_ENDPOINT,
	0x82,           /* bEndpointAddress: EP2 IN */
	0x02,           /* bmAttributes: Bulk */
	64, 0,          /* wMaxPacketSize: 64 */
	0               /* bInterval */
};

static const char *const usb_strings[] = {
	"Inferno",
	"Pico W VGA Console",
	"0001"
};

/* USB device state */
static volatile uint8_t  g_dev_addr = 0;
static volatile uint8_t  g_set_addr_pending = 0;
static volatile uint8_t  g_configured = 0;
static volatile uint8_t  g_dtr = 0;

/* EP0 multi-packet state */
static const uint8_t *g_ep0_in_ptr = NULL;
static uint16_t       g_ep0_in_rem = 0;
static uint8_t        g_ep0_in_pid = 1;
static uint8_t        g_ep0_in_zlp = 0;
static uint8_t        g_ep0_out_expect_line_coding = 0;
static uint8_t        g_ep0_str_buf[64];

/* Default CDC line coding: 115200 baud, 1 stop bit, no parity, 8 data bits */
static uint8_t g_line_coding[7] = {
	0x00, 0xC2, 0x01, 0x00, /* 115200 LE */
	0x00,                   /* 1 stop bit */
	0x00,                   /* no parity */
	0x08                    /* 8 data bits */
};

/* Bulk EP2 state */
static volatile uint8_t g_ep2_in_pid = 0;
static volatile uint8_t g_ep2_out_pid = 0;
static volatile uint8_t g_tx_busy = 0;
static volatile uint8_t g_tx_need_zlp = 0;

/* TX & RX ring buffers */
static uint8_t           g_tx_buf[CDC_TX_BUFSZ];
static volatile uint32_t g_tx_head = 0;
static volatile uint32_t g_tx_tail = 0;

static uint8_t           g_rx_buf[CDC_RX_BUFSZ];
static volatile uint32_t g_rx_head = 0;
static volatile uint32_t g_rx_tail = 0;

static void (*g_rx_cb)(uint8_t) = NULL;
static int g_inited = 0;
static spin_lock_t *g_usb_lock = NULL;

static inline void
buf_ctrl_write(volatile uint32_t *reg, uint32_t val)
{
	/* RP2040 USB errata: write fields first, wait >= 3 cycles, then set AVAIL */
	if(val & USB_BUF_CTRL_AVAIL){
		*reg = val & ~USB_BUF_CTRL_AVAIL;
		__asm volatile("nop; nop; nop; nop");
		*reg = val;
	}else{
		*reg = val;
	}
}

static void
ep0_send_chunk(void)
{
	uint16_t n = g_ep0_in_rem;
	if(n > 64)
		n = 64;
	if(n > 0){
		memcpy((void *)usb_dpram->ep0_buf_a, g_ep0_in_ptr, n);
		g_ep0_in_ptr += n;
		g_ep0_in_rem -= n;
	}
	uint32_t val = (uint32_t)n | USB_BUF_CTRL_AVAIL | USB_BUF_CTRL_FULL;
	if(g_ep0_in_pid)
		val |= USB_BUF_CTRL_DATA1_PID;
	g_ep0_in_pid ^= 1;
	buf_ctrl_write(&usb_dpram->ep_buf_ctrl[0].in, val);
}

static void
ep0_start_in(const uint8_t *data, uint16_t len, uint16_t wLength)
{
	if(len > wLength)
		len = wLength;
	g_ep0_in_ptr = data;
	g_ep0_in_rem = len;
	g_ep0_in_pid = 1;
	g_ep0_in_zlp = (len > 0 && (len % 64) == 0 && len < wLength) ? 1 : 0;
	ep0_send_chunk();
}

static void
ep0_send_zlp(void)
{
	g_ep0_in_ptr = NULL;
	g_ep0_in_rem = 0;
	g_ep0_in_zlp = 0;
	g_ep0_in_pid = 1;
	buf_ctrl_write(&usb_dpram->ep_buf_ctrl[0].in,
		USB_BUF_CTRL_AVAIL | USB_BUF_CTRL_FULL | USB_BUF_CTRL_DATA1_PID);
}

static void
ep0_arm_status_out(void)
{
	buf_ctrl_write(&usb_dpram->ep_buf_ctrl[0].out,
		USB_BUF_CTRL_AVAIL | USB_BUF_CTRL_DATA1_PID);
}

static void
ep0_stall(void)
{
	usb_hw_set->ep_stall_arm = USB_EP_STALL_ARM_EP0_IN_BITS | USB_EP_STALL_ARM_EP0_OUT_BITS;
	usb_dpram->ep_buf_ctrl[0].in  = USB_BUF_CTRL_STALL;
	usb_dpram->ep_buf_ctrl[0].out = USB_BUF_CTRL_STALL;
}

static void
ep2_arm_out(void)
{
	uint32_t val = 64u | USB_BUF_CTRL_AVAIL;
	if(g_ep2_out_pid)
		val |= USB_BUF_CTRL_DATA1_PID;
	g_ep2_out_pid ^= 1;
	buf_ctrl_write(&usb_dpram->ep_buf_ctrl[2].out, val);
}

/* Must be called with g_usb_lock held */
static void
ep2_kick_tx_locked(void)
{
	if(!g_configured || g_tx_busy)
		return;

	uint32_t n = 0;
	while(n < 64 && g_tx_tail != g_tx_head){
		EP2_IN_BUF[n++] = g_tx_buf[g_tx_tail];
		g_tx_tail = (g_tx_tail + 1u) & (CDC_TX_BUFSZ - 1u);
	}

	if(n == 0){
		if(!g_tx_need_zlp)
			return;
		g_tx_need_zlp = 0;
	}else{
		g_tx_need_zlp = (n == 64 && g_tx_tail == g_tx_head) ? 1 : 0;
	}

	g_tx_busy = 1;
	uint32_t val = n | USB_BUF_CTRL_AVAIL | USB_BUF_CTRL_FULL;
	if(g_ep2_in_pid)
		val |= USB_BUF_CTRL_DATA1_PID;
	g_ep2_in_pid ^= 1;
	buf_ctrl_write(&usb_dpram->ep_buf_ctrl[2].in, val);
}

static void
usb_configure_endpoints(void)
{
	/* EP1 IN: Interrupt */
	usb_dpram->ep_ctrl[0].in =
		EP_CTRL_ENABLE_BITS |
		EP_CTRL_INTERRUPT_PER_BUFFER |
		(USB_TRANSFER_TYPE_INTERRUPT << EP_CTRL_BUFFER_TYPE_LSB) |
		EP1_IN_BUF_OFF;

	/* EP2 OUT: Bulk */
	usb_dpram->ep_ctrl[1].out =
		EP_CTRL_ENABLE_BITS |
		EP_CTRL_INTERRUPT_PER_BUFFER |
		(USB_TRANSFER_TYPE_BULK << EP_CTRL_BUFFER_TYPE_LSB) |
		EP2_OUT_BUF_OFF;

	/* EP2 IN: Bulk */
	usb_dpram->ep_ctrl[1].in =
		EP_CTRL_ENABLE_BITS |
		EP_CTRL_INTERRUPT_PER_BUFFER |
		(USB_TRANSFER_TYPE_BULK << EP_CTRL_BUFFER_TYPE_LSB) |
		EP2_IN_BUF_OFF;

	g_ep2_in_pid = 0;
	g_ep2_out_pid = 0;
	g_tx_busy = 0;
	g_tx_need_zlp = 0;
	g_configured = 1;

	ep2_arm_out();

	uint32_t irq = spin_lock_blocking(g_usb_lock);
	ep2_kick_tx_locked();
	spin_unlock(g_usb_lock, irq);
}

static void
handle_get_descriptor(uint16_t wValue, uint16_t wLength)
{
	uint8_t dtype = (uint8_t)(wValue >> 8);
	uint8_t dindex = (uint8_t)(wValue & 0xFF);

	if(dtype == USB_DT_DEVICE){
		ep0_start_in(dev_desc, sizeof(dev_desc), wLength);
	}else if(dtype == USB_DT_CONFIG){
		ep0_start_in(cfg_desc, sizeof(cfg_desc), wLength);
	}else if(dtype == USB_DT_STRING){
		if(dindex == 0){
			static const uint8_t langid[4] = { 4, USB_DT_STRING, 0x09, 0x04 };
			ep0_start_in(langid, sizeof(langid), wLength);
		}else if(dindex <= 3){
			const char *s = usb_strings[dindex - 1];
			size_t slen = strlen(s);
			if(slen > 30)
				slen = 30;
			g_ep0_str_buf[0] = (uint8_t)(2 + slen * 2);
			g_ep0_str_buf[1] = USB_DT_STRING;
			for(size_t i = 0; i < slen; i++){
				g_ep0_str_buf[2 + i * 2] = (uint8_t)s[i];
				g_ep0_str_buf[3 + i * 2] = 0;
			}
			ep0_start_in(g_ep0_str_buf, g_ep0_str_buf[0], wLength);
		}else{
			ep0_stall();
		}
	}else{
		ep0_stall();
	}
}

static void
handle_setup_packet(void)
{
	volatile uint8_t *pkt = usb_dpram->setup_packet;
	uint8_t  bmRequestType = pkt[0];
	uint8_t  bRequest      = pkt[1];
	uint16_t wValue        = (uint16_t)pkt[2] | ((uint16_t)pkt[3] << 8);
	uint16_t wLength       = (uint16_t)pkt[6] | ((uint16_t)pkt[7] << 8);

	g_ep0_out_expect_line_coding = 0;

	/* Standard device/interface/endpoint requests */
	if((bmRequestType & 0x60) == 0x00){
		if(bmRequestType & 0x80){
			/* Device-to-Host */
			if(bRequest == USB_REQ_GET_DESCRIPTOR){
				handle_get_descriptor(wValue, wLength);
				return;
			}else if(bRequest == USB_REQ_GET_CONFIGURATION){
				static uint8_t cfg;
				cfg = g_configured ? 1 : 0;
				ep0_start_in(&cfg, 1, wLength);
				return;
			}else if(bRequest == USB_REQ_GET_STATUS){
				static const uint8_t zero[2] = { 0, 0 };
				ep0_start_in(zero, 2, wLength);
				return;
			}
		}else{
			/* Host-to-Device */
			if(bRequest == USB_REQ_SET_ADDRESS){
				g_dev_addr = (uint8_t)(wValue & 0x7F);
				g_set_addr_pending = 1;
				ep0_send_zlp();
				return;
			}else if(bRequest == USB_REQ_SET_CONFIGURATION){
				if(wValue & 0xFF)
					usb_configure_endpoints();
				else
					g_configured = 0;
				ep0_send_zlp();
				return;
			}else if(bRequest == USB_REQ_CLEAR_FEATURE || bRequest == USB_REQ_SET_FEATURE){
				ep0_send_zlp();
				return;
			}
		}
	}else if((bmRequestType & 0x60) == 0x20){
		/* CDC Class requests */
		if(bRequest == CDC_REQ_SET_LINE_CODING){
			g_ep0_out_expect_line_coding = 1;
			uint16_t n = (wLength > 64) ? 64 : wLength;
			buf_ctrl_write(&usb_dpram->ep_buf_ctrl[0].out,
				(uint32_t)n | USB_BUF_CTRL_AVAIL | USB_BUF_CTRL_DATA1_PID);
			return;
		}else if(bRequest == CDC_REQ_GET_LINE_CODING){
			ep0_start_in(g_line_coding, sizeof(g_line_coding), wLength);
			return;
		}else if(bRequest == CDC_REQ_SET_CONTROL_LINE_STATE){
			g_dtr = (uint8_t)(wValue & 1u);
			ep0_send_zlp();
			if(g_dtr && g_configured){
				uint32_t irq = spin_lock_blocking(g_usb_lock);
				ep2_kick_tx_locked();
				spin_unlock(g_usb_lock, irq);
			}
			return;
		}else if(bRequest == CDC_REQ_SEND_BREAK){
			ep0_send_zlp();
			return;
		}
	}

	ep0_stall();
}

static void
handle_bus_reset(void)
{
	g_dev_addr = 0;
	g_set_addr_pending = 0;
	g_configured = 0;
	g_dtr = 0;
	g_tx_busy = 0;
	g_tx_need_zlp = 0;
	g_ep0_in_ptr = NULL;
	g_ep0_in_rem = 0;
	g_ep0_out_expect_line_coding = 0;
	usb_hw->dev_addr_ctrl = 0;
}

static void
handle_buff_status(void)
{
	uint32_t status = usb_hw->buf_status;

	/* EP0 IN complete (bit 0) */
	if(status & (1u << 0)){
		usb_hw_clear->buf_status = (1u << 0);
		if(g_set_addr_pending){
			usb_hw->dev_addr_ctrl = g_dev_addr;
			g_set_addr_pending = 0;
		}else if(g_ep0_in_rem > 0){
			ep0_send_chunk();
		}else if(g_ep0_in_zlp){
			g_ep0_in_zlp = 0;
			ep0_send_chunk();
		}else{
			/* Data IN finished; arm EP0 OUT for host status ZLP */
			ep0_arm_status_out();
		}
	}

	/* EP0 OUT complete (bit 1) */
	if(status & (1u << 1)){
		usb_hw_clear->buf_status = (1u << 1);
		if(g_ep0_out_expect_line_coding){
			g_ep0_out_expect_line_coding = 0;
			uint32_t len = usb_dpram->ep_buf_ctrl[0].out & USB_BUF_CTRL_LEN_MASK;
			if(len >= 7)
				memcpy(g_line_coding, (const void *)usb_dpram->ep0_buf_a, 7);
			ep0_send_zlp();
		}
	}

	/* EP2 IN complete (bit 4) */
	if(status & (1u << 4)){
		usb_hw_clear->buf_status = (1u << 4);
		uint32_t irq = spin_lock_blocking(g_usb_lock);
		g_tx_busy = 0;
		ep2_kick_tx_locked();
		spin_unlock(g_usb_lock, irq);
	}

	/* EP2 OUT complete (bit 5) */
	if(status & (1u << 5)){
		usb_hw_clear->buf_status = (1u << 5);
		uint32_t len = usb_dpram->ep_buf_ctrl[2].out & USB_BUF_CTRL_LEN_MASK;
		if(len > 64)
			len = 64;
		uint8_t local[64];
		for(uint32_t i = 0; i < len; i++)
			local[i] = EP2_OUT_BUF[i];
		/* Re-arm immediately before invoking callbacks */
		ep2_arm_out();

		for(uint32_t i = 0; i < len; i++){
			uint8_t c = local[i];
			uint32_t next = (g_rx_head + 1u) & (CDC_RX_BUFSZ - 1u);
			if(next != g_rx_tail){
				g_rx_buf[g_rx_head] = c;
				g_rx_head = next;
			}
			if(g_rx_cb != NULL)
				g_rx_cb(c);
		}
	}

	/* Clear any unexpected bits so IRQ does not spin */
	uint32_t rem = status & ~((1u << 0) | (1u << 1) | (1u << 4) | (1u << 5));
	if(rem)
		usb_hw_clear->buf_status = rem;
}

static void
usb_cdc_irq_handler(void)
{
	uint32_t status = usb_hw->ints;

	if(status & USB_INTS_BUS_RESET_BITS){
		usb_hw_clear->sie_status = USB_SIE_STATUS_BUS_RESET_BITS;
		handle_bus_reset();
	}
	if(status & USB_INTS_SETUP_REQ_BITS){
		usb_hw_clear->sie_status = USB_SIE_STATUS_SETUP_REC_BITS;
		handle_setup_packet();
	}
	if(status & USB_INTS_BUFF_STATUS_BITS){
		handle_buff_status();
	}
}

void
usb_cdc_init(void)
{
	if(g_inited)
		return;

	g_usb_lock = spin_lock_init(PICO_SPINLOCK_ID_OS2);

	reset_block(RESETS_RESET_USBCTRL_BITS);
	unreset_block_wait(RESETS_RESET_USBCTRL_BITS);

	memset((void *)usb_dpram, 0, sizeof(*usb_dpram));

	irq_set_exclusive_handler(USBCTRL_IRQ, usb_cdc_irq_handler);
	irq_set_enabled(USBCTRL_IRQ, true);

	usb_hw->muxing = USB_USB_MUXING_TO_PHY_BITS | USB_USB_MUXING_SOFTCON_BITS;
	usb_hw->pwr = USB_USB_PWR_VBUS_DETECT_BITS | USB_USB_PWR_VBUS_DETECT_OVERRIDE_EN_BITS;
	usb_hw->main_ctrl = USB_MAIN_CTRL_CONTROLLER_EN_BITS;
	usb_hw->sie_ctrl = USB_SIE_CTRL_EP0_INT_1BUF_BITS;
	usb_hw->inte = USB_INTE_BUFF_STATUS_BITS |
	               USB_INTE_BUS_RESET_BITS |
	               USB_INTE_SETUP_REQ_BITS;

	/* Assert D+ pull-up to announce Full-Speed USB device to host */
	usb_hw_set->sie_ctrl = USB_SIE_CTRL_PULLUP_EN_BITS;

	g_inited = 1;
}

void
usb_cdc_set_rx_cb(void (*cb)(uint8_t))
{
	g_rx_cb = cb;
}

static inline void
tx_push_byte_locked(uint8_t b)
{
	uint32_t next = (g_tx_head + 1u) & (CDC_TX_BUFSZ - 1u);
	if(next == g_tx_tail){
		/* Buffer full: drop oldest byte so kernel never blocks */
		g_tx_tail = (g_tx_tail + 1u) & (CDC_TX_BUFSZ - 1u);
	}
	g_tx_buf[g_tx_head] = b;
	g_tx_head = next;
}

void
usb_cdc_putc(int c)
{
	if(!g_inited)
		return;
	uint32_t irq = spin_lock_blocking(g_usb_lock);
	if(c == '\n')
		tx_push_byte_locked('\r');
	tx_push_byte_locked((uint8_t)c);
	ep2_kick_tx_locked();
	spin_unlock(g_usb_lock, irq);
}

void
usb_cdc_write(const char *s, int n)
{
	if(!g_inited || s == NULL || n <= 0)
		return;
	uint32_t irq = spin_lock_blocking(g_usb_lock);
	for(int i = 0; i < n; i++){
		uint8_t c = (uint8_t)s[i];
		if(c == '\n')
			tx_push_byte_locked('\r');
		tx_push_byte_locked(c);
	}
	ep2_kick_tx_locked();
	spin_unlock(g_usb_lock, irq);
}

int
usb_cdc_getc_nonblock(void)
{
	if(g_rx_tail == g_rx_head)
		return -1;
	uint8_t c = g_rx_buf[g_rx_tail];
	g_rx_tail = (g_rx_tail + 1u) & (CDC_RX_BUFSZ - 1u);
	return (int)c;
}

int
usb_cdc_connected(void)
{
	return (g_configured && g_dtr) ? 1 : 0;
}
