/*
 * Bare-metal RP2040 USB Host HID Boot-Protocol Keyboard driver.
 *
 * Uses RP2040's native USB controller (USBCTRL_IRQ) in Host mode so a
 * standard USB keyboard (Low-Speed or Full-Speed, direct or behind a
 * 1-level USB hub) can type directly into the Inferno VGA console.
 *
 * Architecture:
 *   - Hardware runs in USB Host mode with SOF + Low-Speed Keep-Alive enabled.
 *   - USBCTRL_IRQ handles EPX control completions, INT_EP1 keyboard reports,
 *     and root-port connect/disconnect events, waking the Inferno kproc.
 *   - usbkbd_task() runs in kproc context: enumerates direct keyboards or
 *     1-level USB hubs, parses Configuration Descriptors to locate the HID
 *     Boot Keyboard interface (class 3, subclass 1, protocol 1), sets Boot
 *     Protocol + Idle=0, starts hardware INT_EP1 polling, decodes 8-byte
 *     HID boot reports to ASCII/Inferno runes, handles key auto-repeat and
 *     Caps/Num Lock LEDs, and cleanly supports hot-plug / unplug.
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "pico.h"
#include "resets.h"
#include "irq.h"
#include "timer.h"
#include "hardware_structs/usb.h"
#include "hardware_regs/usb.h"
#include "hardware_regs/intctrl.h"

/* Inferno kernel glue implemented in uartpico.c */
extern void usbkbd_emit(int ch);
extern void usbkbd_log(const char *msg);
extern void usbkbd_sleep_ms(int ms);
extern void usbkbd_wakeup(void);
extern void usbkbd_wait_ms(int ms);

#define usb_hw_set   ((usb_hw_t *)hw_set_alias_untyped(usb_hw))
#define usb_hw_clear ((usb_hw_t *)hw_clear_alias_untyped(usb_hw))

#define SIE_CTRL_BASE (USB_SIE_CTRL_SOF_EN_BITS | USB_SIE_CTRL_KEEP_ALIVE_EN_BITS | \
                       USB_SIE_CTRL_PULLDOWN_EN_BITS | USB_SIE_CTRL_EP0_INT_1BUF_BITS)

#define EPX_BUF_OFF      0x180u
#define INT_EP1_BUF_OFF  0x200u
#define EPX_BUF          ((volatile uint8_t *)(USBCTRL_DPRAM_BASE + EPX_BUF_OFF))
#define INT_EP1_BUF      ((volatile uint8_t *)(USBCTRL_DPRAM_BASE + INT_EP1_BUF_OFF))

/* USB standard request codes */
#define USB_REQ_GET_STATUS         0x00
#define USB_REQ_CLEAR_FEATURE      0x01
#define USB_REQ_SET_FEATURE        0x03
#define USB_REQ_SET_ADDRESS        0x05
#define USB_REQ_GET_DESCRIPTOR     0x06
#define USB_REQ_SET_CONFIGURATION  0x09

/* USB descriptor types */
#define USB_DT_DEVICE              0x01
#define USB_DT_CONFIG              0x02
#define USB_DT_INTERFACE           0x04
#define USB_DT_ENDPOINT            0x05
#define USB_DT_HUB                 0x29

/* HID class requests */
#define HID_REQ_SET_REPORT         0x09
#define HID_REQ_SET_IDLE           0x0A
#define HID_REQ_SET_PROTOCOL       0x0B

/* Hub port features & status bits */
#define HUB_FEAT_PORT_RESET        4
#define HUB_FEAT_PORT_POWER        8
#define HUB_FEAT_C_PORT_CONNECTION 16
#define HUB_FEAT_C_PORT_RESET      20
#define HUB_STAT_CONNECTION        0x0001u
#define HUB_STAT_ENABLE            0x0002u
#define HUB_STAT_LOW_SPEED         0x0200u

/* Control transfer completion status */
#define XFER_PENDING   0
#define XFER_OK        1
#define XFER_STALL     2
#define XFER_ERR       3

static volatile int      g_epx_status = XFER_PENDING;
static volatile uint8_t  g_port_speed = 0;      /* 0=none, 1=LS, 2=FS */
static volatile uint8_t  g_port_changed = 0;
static volatile uint8_t  g_in_reset = 0;
static volatile uint8_t  g_kbd_active = 0;
static volatile uint8_t  g_int_pid = 0;
static uint8_t           g_kbd_maxpkt = 8;

/* Ring buffer for 8-byte HID keyboard reports from ISR */
#define REP_Q_SIZE 16u
static uint8_t           g_rep_q[REP_Q_SIZE][8];
static volatile uint32_t g_rep_head = 0;
static volatile uint32_t g_rep_tail = 0;

/* Keyboard decoding + auto-repeat state */
static uint8_t  g_prev_keys[6];
static uint8_t  g_caps_lock = 0;
static uint8_t  g_num_lock = 1;
static uint8_t  g_rep_usage = 0;
static int      g_rep_char = 0;
static uint64_t g_rep_next_us = 0;

/* Active keyboard USB parameters */
typedef struct {
	uint8_t  addr;
	uint8_t  maxpkt0;
	uint8_t  preamble;
	uint8_t  iface;
	uint8_t  ep_num;
	uint8_t  ep_maxpkt;
	uint8_t  ep_interval;
	uint8_t  cfg_val;
	uint16_t vid;
	uint16_t pid;
	uint8_t  dev_class;
	uint8_t  hub_port;  /* 0 if directly attached, 1..N if behind root hub */
} UsbKbdDev;

static UsbKbdDev g_kbd;

static inline uint8_t
read_root_speed(void)
{
	return (uint8_t)((usb_hw->sie_status & USB_SIE_STATUS_SPEED_BITS) >> USB_SIE_STATUS_SPEED_LSB);
}

static inline void
buf_ctrl_write(volatile uint32_t *reg, uint32_t val)
{
	if(val & USB_BUF_CTRL_AVAIL){
		*reg = val & ~USB_BUF_CTRL_AVAIL;
		__asm volatile("nop; nop; nop; nop" ::: "memory");
		*reg = val;
	}else{
		*reg = val;
	}
}

static void
int_ep1_arm(void)
{
	uint32_t bc = (uint32_t)g_kbd_maxpkt | USB_BUF_CTRL_AVAIL | USB_BUF_CTRL_LAST;
	if(g_int_pid)
		bc |= USB_BUF_CTRL_DATA1_PID;
	g_int_pid ^= 1u;
	buf_ctrl_write(&usbh_dpram->int_ep_buffer_ctrl[0].ctrl, bc);
}

int
usbkbd_has_work(void)
{
	return (g_rep_head != g_rep_tail) || g_port_changed || (g_epx_status != XFER_PENDING);
}

static void
usbkbd_irq_handler(void)
{
	uint32_t status = usb_hw->ints;

	if(status & USB_INTS_HOST_CONN_DIS_BITS){
		uint8_t spd = read_root_speed();
		usb_hw_clear->sie_status = USB_SIE_STATUS_SPEED_BITS;
		if(!g_in_reset){
			g_port_speed = spd;
			g_port_changed = 1;
			usbkbd_wakeup();
		}
	}

	if(status & USB_INTS_BUFF_STATUS_BITS){
		uint32_t bs = usb_hw->buf_status;

		/* Bit 0: EPX (control transfers) */
		if(bs & 1u){
			usb_hw_clear->buf_status = 1u;
			if(g_epx_status == XFER_PENDING){
				g_epx_status = XFER_OK;
				usbkbd_wakeup();
			}
		}

		/* Bit 2: Interrupt EP 1 IN (keyboard HID report) */
		if(bs & (1u << 2)){
			usb_hw_clear->buf_status = (1u << 2);
			uint32_t bc = usbh_dpram->int_ep_buffer_ctrl[0].ctrl;
			uint32_t len = bc & USB_BUF_CTRL_LEN_MASK;
			if((bc & USB_BUF_CTRL_FULL) && len >= 8u){
				uint32_t next = (g_rep_head + 1u) & (REP_Q_SIZE - 1u);
				if(next != g_rep_tail){
					for(int i = 0; i < 8; i++)
						g_rep_q[g_rep_head][i] = INT_EP1_BUF[i];
					g_rep_head = next;
				}
				usbkbd_wakeup();
			}
			if(g_kbd_active)
				int_ep1_arm();
		}

		/* Clear any other unexpected buffer bits */
		uint32_t extra = bs & ~(1u | (1u << 2));
		if(extra)
			usb_hw_clear->buf_status = extra;
	}

	if(status & USB_INTS_TRANS_COMPLETE_BITS){
		usb_hw_clear->sie_status = USB_SIE_STATUS_TRANS_COMPLETE_BITS;
		if((usb_hw->sie_ctrl & USB_SIE_CTRL_SEND_SETUP_BITS) && g_epx_status == XFER_PENDING){
			g_epx_status = XFER_OK;
			usbkbd_wakeup();
		}
	}

	if(status & USB_INTS_STALL_BITS){
		usb_hw_clear->sie_status = USB_SIE_STATUS_STALL_REC_BITS;
		if(g_epx_status == XFER_PENDING){
			g_epx_status = XFER_STALL;
			usbkbd_wakeup();
		}
	}

	if(status & USB_INTS_ERROR_RX_TIMEOUT_BITS){
		usb_hw_clear->sie_status = USB_SIE_STATUS_RX_TIMEOUT_BITS;
		if(g_epx_status == XFER_PENDING){
			g_epx_status = XFER_ERR;
			usbkbd_wakeup();
		}
	}

	if(status & USB_INTS_ERROR_CRC_BITS){
		usb_hw_clear->sie_status = USB_SIE_STATUS_CRC_ERROR_BITS;
		if(g_epx_status == XFER_PENDING){
			g_epx_status = XFER_ERR;
			usbkbd_wakeup();
		}
	}

	if(status & USB_INTS_ERROR_BIT_STUFF_BITS){
		usb_hw_clear->sie_status = USB_SIE_STATUS_BIT_STUFF_ERROR_BITS;
		if(g_epx_status == XFER_PENDING){
			g_epx_status = XFER_ERR;
			usbkbd_wakeup();
		}
	}

	if(status & USB_INTS_ERROR_DATA_SEQ_BITS){
		usb_hw_clear->sie_status = USB_SIE_STATUS_DATA_SEQ_ERROR_BITS;
	}
}

void
usbkbd_hw_init(void)
{
	reset_block(RESETS_RESET_USBCTRL_BITS);
	unreset_block_wait(RESETS_RESET_USBCTRL_BITS);

	memset((void *)usb_hw, 0, sizeof(*usb_hw));
	memset((void *)usbh_dpram, 0, sizeof(*usbh_dpram));

	usb_hw->muxing = USB_USB_MUXING_TO_PHY_BITS | USB_USB_MUXING_SOFTCON_BITS;
	usb_hw->pwr = USB_USB_PWR_VBUS_DETECT_BITS | USB_USB_PWR_VBUS_DETECT_OVERRIDE_EN_BITS;
	usb_hw->main_ctrl = USB_MAIN_CTRL_CONTROLLER_EN_BITS | USB_MAIN_CTRL_HOST_NDEVICE_BITS;
	usb_hw->sie_ctrl = SIE_CTRL_BASE;

	usb_hw->inte = USB_INTE_BUFF_STATUS_BITS      |
	               USB_INTE_HOST_CONN_DIS_BITS    |
	               USB_INTE_STALL_BITS            |
	               USB_INTE_TRANS_COMPLETE_BITS   |
	               USB_INTE_ERROR_RX_TIMEOUT_BITS |
	               USB_INTE_ERROR_CRC_BITS        |
	               USB_INTE_ERROR_BIT_STUFF_BITS  |
	               USB_INTE_ERROR_DATA_SEQ_BITS;

	irq_set_exclusive_handler(USBCTRL_IRQ, usbkbd_irq_handler);
	irq_set_enabled(USBCTRL_IRQ, true);

	g_port_speed = read_root_speed();
	if(g_port_speed != 0)
		g_port_changed = 1;
}

static void
epx_abort(void)
{
	usb_hw_set->sie_ctrl = USB_SIE_CTRL_STOP_TRANS_BITS;
	busy_wait_us(50);
	usb_hw->sie_ctrl = SIE_CTRL_BASE;
	usbh_dpram->epx_buf_ctrl = 0;
	usb_hw_clear->buf_status = 1u;
}

static int
epx_wait(uint32_t timeout_ms)
{
	uint64_t deadline = time_us_64() + (uint64_t)timeout_ms * 1000u;
	while(g_epx_status == XFER_PENDING){
		if(time_us_64() >= deadline){
			epx_abort();
			return XFER_ERR;
		}
		usbkbd_wait_ms(2);
	}
	int st = g_epx_status;
	if(st != XFER_OK)
		epx_abort();
	return st;
}

static int
epx_setup(uint8_t addr, uint8_t preamble, const uint8_t setup[8])
{
	usb_hw_clear->sie_status = USB_SIE_STATUS_TRANS_COMPLETE_BITS |
	                           USB_SIE_STATUS_STALL_REC_BITS |
	                           USB_SIE_STATUS_RX_TIMEOUT_BITS |
	                           USB_SIE_STATUS_CRC_ERROR_BITS |
	                           USB_SIE_STATUS_BIT_STUFF_ERROR_BITS |
	                           USB_SIE_STATUS_DATA_SEQ_ERROR_BITS;
	usb_hw_clear->buf_status = 1u;

	for(int i = 0; i < 8; i++)
		usbh_dpram->setup_packet[i] = setup[i];

	usbh_dpram->epx_ctrl = EP_CTRL_ENABLE_BITS |
	                       EP_CTRL_INTERRUPT_PER_BUFFER |
	                       EPX_BUF_OFF;
	usbh_dpram->epx_buf_ctrl = 0;

	g_epx_status = XFER_PENDING;
	usb_hw->dev_addr_ctrl = (uint32_t)addr;
	usb_hw->sie_ctrl = SIE_CTRL_BASE |
	                   USB_SIE_CTRL_SEND_SETUP_BITS |
	                   USB_SIE_CTRL_START_TRANS_BITS |
	                   (preamble ? USB_SIE_CTRL_PREAMBLE_EN_BITS : 0u);

	return epx_wait(200);
}

static int
epx_data_pkt(uint8_t addr, uint8_t preamble, bool is_in, uint8_t pid, uint8_t *buf, uint16_t len, uint16_t *actual)
{
	usb_hw_clear->sie_status = USB_SIE_STATUS_TRANS_COMPLETE_BITS |
	                           USB_SIE_STATUS_STALL_REC_BITS |
	                           USB_SIE_STATUS_RX_TIMEOUT_BITS |
	                           USB_SIE_STATUS_CRC_ERROR_BITS |
	                           USB_SIE_STATUS_BIT_STUFF_ERROR_BITS;
	usb_hw_clear->buf_status = 1u;

	usbh_dpram->epx_ctrl = EP_CTRL_ENABLE_BITS |
	                       EP_CTRL_INTERRUPT_PER_BUFFER |
	                       EPX_BUF_OFF;

	uint32_t bc = (uint32_t)len | USB_BUF_CTRL_AVAIL | USB_BUF_CTRL_LAST;
	if(pid)
		bc |= USB_BUF_CTRL_DATA1_PID;
	if(!is_in){
		for(uint16_t i = 0; i < len; i++)
			EPX_BUF[i] = buf[i];
		bc |= USB_BUF_CTRL_FULL;
	}

	g_epx_status = XFER_PENDING;
	buf_ctrl_write(&usbh_dpram->epx_buf_ctrl, bc);

	usb_hw->dev_addr_ctrl = (uint32_t)addr;
	usb_hw->sie_ctrl = SIE_CTRL_BASE |
	                   USB_SIE_CTRL_START_TRANS_BITS |
	                   (is_in ? USB_SIE_CTRL_RECEIVE_DATA_BITS : USB_SIE_CTRL_SEND_DATA_BITS) |
	                   (preamble ? USB_SIE_CTRL_PREAMBLE_EN_BITS : 0u);

	int st = epx_wait(250);
	if(st != XFER_OK)
		return st;

	if(is_in){
		uint16_t got = (uint16_t)(usbh_dpram->epx_buf_ctrl & USB_BUF_CTRL_LEN_MASK);
		if(got > len)
			got = len;
		for(uint16_t i = 0; i < got; i++)
			buf[i] = EPX_BUF[i];
		if(actual)
			*actual = got;
	}else if(actual){
		*actual = len;
	}
	return XFER_OK;
}

/* Complete USB Control Transfer (SETUP + optional multi-packet DATA + STATUS) */
static int
usb_ctrl_xfer(uint8_t addr, uint8_t maxpkt0, uint8_t preamble,
              uint8_t bmReqType, uint8_t bReq, uint16_t wVal, uint16_t wIdx,
              uint8_t *data, uint16_t wLen, uint16_t *actual_out)
{
	uint8_t setup[8];
	setup[0] = bmReqType;
	setup[1] = bReq;
	setup[2] = (uint8_t)(wVal & 0xFFu);
	setup[3] = (uint8_t)(wVal >> 8);
	setup[4] = (uint8_t)(wIdx & 0xFFu);
	setup[5] = (uint8_t)(wIdx >> 8);
	setup[6] = (uint8_t)(wLen & 0xFFu);
	setup[7] = (uint8_t)(wLen >> 8);

	if(maxpkt0 < 8)
		maxpkt0 = 8;
	if(maxpkt0 > 64)
		maxpkt0 = 64;

	int st = epx_setup(addr, preamble, setup);
	if(st != XFER_OK)
		return st;

	bool data_in = (bmReqType & 0x80u) != 0;
	uint16_t xferred = 0;

	if(wLen > 0){
		uint8_t pid = 1;
		while(xferred < wLen){
			uint16_t chunk = wLen - xferred;
			if(chunk > maxpkt0)
				chunk = maxpkt0;
			uint16_t got = 0;
			st = epx_data_pkt(addr, preamble, data_in, pid, data + xferred, chunk, &got);
			if(st != XFER_OK)
				return st;
			xferred += got;
			pid ^= 1u;
			if(data_in && got < chunk)
				break;
		}
	}

	/* Status stage: 0-byte DATA1 in opposite direction (or IN if no data stage) */
	bool status_in = (wLen == 0) ? true : !data_in;
	st = epx_data_pkt(addr, preamble, status_in, 1, NULL, 0, NULL);
	usb_hw->sie_ctrl = SIE_CTRL_BASE;
	if(st != XFER_OK)
		return st;

	if(actual_out)
		*actual_out = xferred;
	return XFER_OK;
}

static void
usb_root_reset(void)
{
	g_in_reset = 1;
	usb_hw_set->sie_ctrl = USB_SIE_CTRL_RESET_BUS_BITS;
	for(int i = 0; i < 40; i++){
		if((usb_hw->sie_ctrl & USB_SIE_CTRL_RESET_BUS_BITS) == 0)
			break;
		usbkbd_sleep_ms(2);
	}
	usb_hw->sie_ctrl = SIE_CTRL_BASE;
	usb_hw_clear->sie_status = USB_SIE_STATUS_SPEED_BITS;
	usbkbd_sleep_ms(50);
	g_port_speed = read_root_speed();
	g_in_reset = 0;
}

/* Parse Configuration Descriptor to find a HID Boot Keyboard interface + INT IN endpoint */
static bool
parse_kbd_config(const uint8_t *cfg, uint16_t len, UsbKbdDev *dev)
{
	if(len < 9 || cfg[1] != USB_DT_CONFIG)
		return false;
	dev->cfg_val = cfg[5];

	bool found_boot = false;
	bool found_any_kbd = false;
	uint8_t cur_iface = 0;
	bool in_boot_kbd = false;
	bool in_any_kbd = false;

	uint16_t off = 0;
	while(off + 2 <= len){
		uint8_t dlen = cfg[off];
		uint8_t dtype = cfg[off + 1];
		if(dlen < 2 || off + dlen > len)
			break;

		if(dtype == USB_DT_INTERFACE && dlen >= 9){
			cur_iface = cfg[off + 2];
			uint8_t iclass = cfg[off + 5];
			uint8_t isub   = cfg[off + 6];
			uint8_t iproto = cfg[off + 7];
			in_boot_kbd = (iclass == 0x03 && isub == 0x01 && iproto == 0x01);
			in_any_kbd  = (iclass == 0x03 && iproto == 0x01);
		}else if(dtype == USB_DT_ENDPOINT && dlen >= 7){
			uint8_t ep_addr = cfg[off + 2];
			uint8_t ep_attr = cfg[off + 3];
			uint16_t maxpkt = (uint16_t)cfg[off + 4] | ((uint16_t)cfg[off + 5] << 8);
			uint8_t interval = cfg[off + 6];
			bool is_int_in = ((ep_addr & 0x80u) != 0) && ((ep_attr & 0x03u) == 0x03u);
			if(is_int_in){
				if(in_boot_kbd && !found_boot){
					dev->iface = cur_iface;
					dev->ep_num = ep_addr & 0x0Fu;
					dev->ep_maxpkt = (maxpkt > 64) ? 64 : (uint8_t)maxpkt;
					if(dev->ep_maxpkt < 8)
						dev->ep_maxpkt = 8;
					dev->ep_interval = (interval < 4) ? 10 : interval;
					found_boot = true;
				}else if(in_any_kbd && !found_boot && !found_any_kbd){
					dev->iface = cur_iface;
					dev->ep_num = ep_addr & 0x0Fu;
					dev->ep_maxpkt = (maxpkt > 64) ? 64 : (uint8_t)maxpkt;
					if(dev->ep_maxpkt < 8)
						dev->ep_maxpkt = 8;
					dev->ep_interval = (interval < 4) ? 10 : interval;
					found_any_kbd = true;
				}
			}
		}
		off += dlen;
	}
	return found_boot || found_any_kbd;
}

/* Enumerate a USB device currently at address 0 and assign it new_addr.
 * Returns: 1 = HID keyboard found (dev filled), 2 = USB hub configured, 0 = not a kbd, -1 = error.
 */
static int
enumerate_device(uint8_t new_addr, uint8_t preamble, UsbKbdDev *dev)
{
	uint8_t desc[18];
	uint16_t got = 0;
	int st = XFER_ERR;

	memset(dev, 0, sizeof(*dev));
	dev->preamble = preamble;
	dev->maxpkt0 = 8;

	/* Step 1: Read first 8 bytes of Device Descriptor at address 0 to learn bMaxPacketSize0 */
	for(int attempt = 0; attempt < 3; attempt++){
		st = usb_ctrl_xfer(0, 8, preamble, 0x80, USB_REQ_GET_DESCRIPTOR,
		                   (USB_DT_DEVICE << 8), 0, desc, 8, &got);
		if(st == XFER_OK && got >= 8)
			break;
		usbkbd_sleep_ms(40);
	}
	if(st != XFER_OK || got < 8)
		return -1;

	dev->maxpkt0 = desc[7];
	if(dev->maxpkt0 < 8)
		dev->maxpkt0 = 8;

	/* Step 2: SET_ADDRESS(new_addr) */
	st = usb_ctrl_xfer(0, dev->maxpkt0, preamble, 0x00, USB_REQ_SET_ADDRESS,
	                   new_addr, 0, NULL, 0, NULL);
	if(st != XFER_OK)
		return -1;
	usbkbd_sleep_ms(15);
	dev->addr = new_addr;

	/* Step 3: Read full 18-byte Device Descriptor */
	st = usb_ctrl_xfer(new_addr, dev->maxpkt0, preamble, 0x80, USB_REQ_GET_DESCRIPTOR,
	                   (USB_DT_DEVICE << 8), 0, desc, 18, &got);
	if(st != XFER_OK || got < 18)
		return -1;

	dev->dev_class = desc[4];
	dev->vid = (uint16_t)desc[8] | ((uint16_t)desc[9] << 8);
	dev->pid = (uint16_t)desc[10] | ((uint16_t)desc[11] << 8);

	/* Step 4: Read Configuration Descriptor header (9 bytes), then full config */
	uint8_t cfg[256];
	st = usb_ctrl_xfer(new_addr, dev->maxpkt0, preamble, 0x80, USB_REQ_GET_DESCRIPTOR,
	                   (USB_DT_CONFIG << 8), 0, cfg, 9, &got);
	if(st != XFER_OK || got < 9)
		return -1;

	uint16_t totlen = (uint16_t)cfg[2] | ((uint16_t)cfg[3] << 8);
	if(totlen > sizeof(cfg))
		totlen = sizeof(cfg);
	st = usb_ctrl_xfer(new_addr, dev->maxpkt0, preamble, 0x80, USB_REQ_GET_DESCRIPTOR,
	                   (USB_DT_CONFIG << 8), 0, cfg, totlen, &got);
	if(st != XFER_OK || got < 9)
		return -1;

	dev->cfg_val = cfg[5];

	/* Step 5: SET_CONFIGURATION */
	st = usb_ctrl_xfer(new_addr, dev->maxpkt0, preamble, 0x00, USB_REQ_SET_CONFIGURATION,
	                   dev->cfg_val, 0, NULL, 0, NULL);
	if(st != XFER_OK)
		return -1;
	usbkbd_sleep_ms(10);

	if(dev->dev_class == 0x09)
		return 2; /* USB Hub */

	if(!parse_kbd_config(cfg, got, dev))
		return 0;

	/* Step 6: HID SET_PROTOCOL(0 = Boot Protocol) and SET_IDLE(0) (ignore STALL) */
	usb_ctrl_xfer(new_addr, dev->maxpkt0, preamble, 0x21, HID_REQ_SET_PROTOCOL,
	              0, dev->iface, NULL, 0, NULL);
	usb_ctrl_xfer(new_addr, dev->maxpkt0, preamble, 0x21, HID_REQ_SET_IDLE,
	              0, dev->iface, NULL, 0, NULL);

	return 1;
}

/* Enumerate a 1-level USB Hub at addr 1 and find a downstream HID Boot Keyboard */
static bool
enumerate_hub(const UsbKbdDev *hub, uint8_t root_speed, UsbKbdDev *kbd_out)
{
	uint8_t hdesc[16];
	uint16_t got = 0;
	if(usb_ctrl_xfer(hub->addr, hub->maxpkt0, 0, 0xA0, USB_REQ_GET_DESCRIPTOR,
	                 (USB_DT_HUB << 8), 0, hdesc, 9, &got) != XFER_OK || got < 3)
		return false;

	uint8_t nports = hdesc[2];
	if(nports > 8)
		nports = 8;

	/* Power on all hub ports */
	for(uint8_t p = 1; p <= nports; p++){
		usb_ctrl_xfer(hub->addr, hub->maxpkt0, 0, 0x23, USB_REQ_SET_FEATURE,
		              HUB_FEAT_PORT_POWER, p, NULL, 0, NULL);
	}
	usbkbd_sleep_ms(150);

	uint8_t next_addr = 2;
	for(uint8_t p = 1; p <= nports; p++){
		uint8_t pstat[4];
		if(usb_ctrl_xfer(hub->addr, hub->maxpkt0, 0, 0xA3, USB_REQ_GET_STATUS,
		                 0, p, pstat, 4, &got) != XFER_OK || got < 4)
			continue;
		uint16_t st = (uint16_t)pstat[0] | ((uint16_t)pstat[1] << 8);
		if((st & HUB_STAT_CONNECTION) == 0)
			continue;

		/* Clear connection change, reset port, wait, clear reset change */
		usb_ctrl_xfer(hub->addr, hub->maxpkt0, 0, 0x23, USB_REQ_CLEAR_FEATURE,
		              HUB_FEAT_C_PORT_CONNECTION, p, NULL, 0, NULL);
		usb_ctrl_xfer(hub->addr, hub->maxpkt0, 0, 0x23, USB_REQ_SET_FEATURE,
		              HUB_FEAT_PORT_RESET, p, NULL, 0, NULL);
		usbkbd_sleep_ms(80);
		usb_ctrl_xfer(hub->addr, hub->maxpkt0, 0, 0x23, USB_REQ_CLEAR_FEATURE,
		              HUB_FEAT_C_PORT_RESET, p, NULL, 0, NULL);
		usbkbd_sleep_ms(40);

		if(usb_ctrl_xfer(hub->addr, hub->maxpkt0, 0, 0xA3, USB_REQ_GET_STATUS,
		                 0, p, pstat, 4, &got) != XFER_OK || got < 4)
			continue;
		st = (uint16_t)pstat[0] | ((uint16_t)pstat[1] << 8);
		if((st & HUB_STAT_ENABLE) == 0)
			continue;

		uint8_t dev_is_ls = (st & HUB_STAT_LOW_SPEED) ? 1u : 0u;
		uint8_t need_pre = (root_speed == 2u && dev_is_ls) ? 1u : 0u;

		int rc = enumerate_device(next_addr++, need_pre, kbd_out);
		if(rc == 1){
			kbd_out->hub_port = p;
			return true;
		}
	}
	return false;
}

static void
kbd_set_leds(void)
{
	if(!g_kbd_active)
		return;
	uint8_t leds = 0;
	if(g_num_lock)
		leds |= 0x01u;
	if(g_caps_lock)
		leds |= 0x02u;
	usb_ctrl_xfer(g_kbd.addr, g_kbd.maxpkt0, g_kbd.preamble,
	              0x21, HID_REQ_SET_REPORT, 0x0200, g_kbd.iface, &leds, 1, NULL);
}

static void
kbd_start_polling(void)
{
	g_kbd_maxpkt = g_kbd.ep_maxpkt;
	g_int_pid = 0;
	g_rep_head = 0;
	g_rep_tail = 0;
	memset(g_prev_keys, 0, sizeof(g_prev_keys));
	g_rep_usage = 0;
	g_rep_char = 0;

	uint32_t interval = g_kbd.ep_interval;
	if(interval < 4u)
		interval = 10u;
	if(interval > 255u)
		interval = 255u;

	usbh_dpram->int_ep_ctrl[0].ctrl =
		EP_CTRL_ENABLE_BITS |
		EP_CTRL_INTERRUPT_PER_BUFFER |
		(3u << EP_CTRL_BUFFER_TYPE_LSB) |
		((interval - 1u) << EP_CTRL_HOST_INTERRUPT_INTERVAL_LSB) |
		INT_EP1_BUF_OFF;

	uint32_t addr_reg = (uint32_t)g_kbd.addr |
	                    ((uint32_t)g_kbd.ep_num << USB_ADDR_ENDP1_ENDPOINT_LSB);
	if(g_kbd.preamble)
		addr_reg |= USB_ADDR_ENDP1_INTEP_PREAMBLE_BITS;
	usb_hw->int_ep_addr_ctrl[0] = addr_reg;

	g_kbd_active = 1;
	int_ep1_arm();
	usb_hw_set->int_ep_ctrl = (1u << 1);
}

static void
kbd_stop_polling(void)
{
	g_kbd_active = 0;
	usb_hw_clear->int_ep_ctrl = (1u << 1);
	usb_hw->int_ep_addr_ctrl[0] = 0;
	usbh_dpram->int_ep_ctrl[0].ctrl = 0;
	usbh_dpram->int_ep_buffer_ctrl[0].ctrl = 0;
	usb_hw_clear->buf_status = (1u << 2);
	g_rep_usage = 0;
	g_rep_char = 0;
	memset(g_prev_keys, 0, sizeof(g_prev_keys));
}

/* US QWERTY HID Usage ID -> ASCII translation */
static const uint8_t hid_unshifted[128] = {
	[0x04] = 'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k', 'l', 'm',
	         'n', 'o', 'p', 'q', 'r', 's', 't', 'u', 'v', 'w', 'x', 'y', 'z',
	[0x1E] = '1', '2', '3', '4', '5', '6', '7', '8', '9', '0',
	[0x28] = '\n', 0x1B, '\b', '\t', ' ', '-', '=', '[', ']', '\\', '#', ';', '\'', '`', ',', '.', '/',
	[0x4C] = 0x7F, /* Delete */
	[0x54] = '/', '*', '-', '+', '\n',
	[0x59] = '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '.'
};

static const uint8_t hid_shifted[128] = {
	[0x04] = 'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M',
	         'N', 'O', 'P', 'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X', 'Y', 'Z',
	[0x1E] = '!', '@', '#', '$', '%', '^', '&', '*', '(', ')',
	[0x28] = '\n', 0x1B, '\b', '\t', ' ', '_', '+', '{', '}', '|', '~', ':', '"', '~', '<', '>', '?',
	[0x4C] = 0x7F,
	[0x54] = '/', '*', '-', '+', '\n',
	[0x59] = '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '.'
};

static int
hid_to_char(uint8_t usage, uint8_t mod)
{
	if(usage >= 128)
		return 0;

	bool shift = (mod & 0x22u) != 0; /* LShift or RShift */
	bool ctrl  = (mod & 0x11u) != 0; /* LCtrl or RCtrl */

	/* Letters respect Shift XOR CapsLock */
	if(usage >= 0x04 && usage <= 0x1D){
		if(ctrl)
			return (int)(usage - 0x04 + 1); /* Ctrl+A..Z = 0x01..0x1A */
		bool upper = shift ^ (g_caps_lock != 0);
		return upper ? hid_shifted[usage] : hid_unshifted[usage];
	}

	/* Ctrl+[ = ESC, Ctrl+\ = FS, Ctrl+] = GS */
	if(ctrl){
		if(usage == 0x2F) return 0x1B;
		if(usage == 0x31) return 0x1C;
		if(usage == 0x30) return 0x1D;
		if(usage == 0x2C) return 0x00;
	}

	return shift ? hid_shifted[usage] : hid_unshifted[usage];
}

static bool
in_key_array(uint8_t k, const uint8_t arr[6])
{
	for(int i = 0; i < 6; i++){
		if(arr[i] == k)
			return true;
	}
	return false;
}

static void
process_report(const uint8_t rep[8])
{
	/* Ignore keyboard rollover error reports (all 0x01) */
	if(rep[2] == 0x01)
		return;

	uint8_t mod = rep[0];
	const uint8_t *keys = &rep[2];
	bool leds_changed = false;

	/* Detect newly pressed keys */
	for(int i = 0; i < 6; i++){
		uint8_t u = keys[i];
		if(u == 0 || in_key_array(u, g_prev_keys))
			continue;

		if(u == 0x39){
			g_caps_lock ^= 1u;
			leds_changed = true;
			continue;
		}
		if(u == 0x53){
			g_num_lock ^= 1u;
			leds_changed = true;
			continue;
		}

		int ch = hid_to_char(u, mod);
		if(ch != 0){
			usbkbd_emit(ch);
			g_rep_usage = u;
			g_rep_char = ch;
			g_rep_next_us = time_us_64() + 450000u; /* 450 ms initial repeat delay */
		}
	}

	/* Stop auto-repeat if the repeating key was released */
	if(g_rep_usage != 0 && !in_key_array(g_rep_usage, keys)){
		g_rep_usage = 0;
		g_rep_char = 0;
	}

	memcpy(g_prev_keys, keys, 6);

	if(leds_changed)
		kbd_set_leds();
}

static void
fmt_hex4(char *dst, uint16_t v)
{
	static const char hex[] = "0123456789abcdef";
	dst[0] = hex[(v >> 12) & 0xFu];
	dst[1] = hex[(v >> 8) & 0xFu];
	dst[2] = hex[(v >> 4) & 0xFu];
	dst[3] = hex[v & 0xFu];
}

static void
log_kbd_connected(void)
{
	char msg[80];
	char *p = msg;
	const char *prefix = "usbkbd: connected ";
	while(*prefix) *p++ = *prefix++;
	const char *spd = g_kbd.preamble ? "LS(hub) " : (g_port_speed == 1 ? "LS " : "FS ");
	while(*spd) *p++ = *spd++;
	*p++ = 'v'; *p++ = 'i'; *p++ = 'd'; *p++ = '=';
	fmt_hex4(p, g_kbd.vid); p += 4;
	*p++ = ' '; *p++ = 'p'; *p++ = 'i'; *p++ = 'd'; *p++ = '=';
	fmt_hex4(p, g_kbd.pid); p += 4;
	*p++ = '\n';
	*p = '\0';
	usbkbd_log(msg);
}

/* Main kproc loop: handles hot-plug, enumeration, report decoding, and auto-repeat */
void
usbkbd_task(void)
{
	UsbKbdDev root_hub;
	bool have_hub = false;
	uint8_t hub_root_spd = 0;
	uint64_t next_hub_scan_us = 0;

	for(;;){
		/* Handle root port connect / disconnect */
		if(g_port_changed){
			g_port_changed = 0;
			uint8_t spd = read_root_speed();
			g_port_speed = spd;

			if(spd == 0){
				have_hub = false;
				if(g_kbd_active){
					kbd_stop_polling();
					usbkbd_log("usbkbd: disconnected\n");
				}
			}else if(!g_kbd_active){
				/* Debounce newly plugged USB device */
				usbkbd_sleep_ms(150);
				spd = read_root_speed();
				if(spd == 0)
					continue;

				usb_root_reset();
				spd = g_port_speed;
				if(spd == 0)
					continue;

				UsbKbdDev rootdev;
				int rc = enumerate_device(1, 0, &rootdev);
				if(rc == 1){
					g_kbd = rootdev;
					kbd_start_polling();
					kbd_set_leds();
					log_kbd_connected();
				}else if(rc == 2){
					/* Root device is a USB hub — scan its ports for a keyboard */
					root_hub = rootdev;
					have_hub = true;
					hub_root_spd = spd;
					UsbKbdDev hubkbd;
					if(enumerate_hub(&root_hub, spd, &hubkbd)){
						g_kbd = hubkbd;
						kbd_start_polling();
						kbd_set_leds();
						log_kbd_connected();
					}else{
						usbkbd_log("usbkbd: USB hub detected, waiting for keyboard...\n");
						next_hub_scan_us = time_us_64() + 500000u;
					}
				}else{
					usbkbd_log("usbkbd: USB device attached (not a HID keyboard)\n");
				}
			}
		}

		/* If a USB hub is attached with no active keyboard yet, periodically rescan ports */
		if(have_hub && !g_kbd_active && read_root_speed() != 0){
			uint64_t now = time_us_64();
			if(now >= next_hub_scan_us){
				UsbKbdDev hubkbd;
				if(enumerate_hub(&root_hub, hub_root_spd, &hubkbd)){
					g_kbd = hubkbd;
					kbd_start_polling();
					kbd_set_leds();
					log_kbd_connected();
				}else{
					next_hub_scan_us = time_us_64() + 500000u;
				}
			}
		}

		/* Drain any queued HID reports */
		while(g_rep_tail != g_rep_head){
			uint8_t rep[8];
			for(int i = 0; i < 8; i++)
				rep[i] = g_rep_q[g_rep_tail][i];
			g_rep_tail = (g_rep_tail + 1u) & (REP_Q_SIZE - 1u);
			process_report(rep);
		}

		/* Key auto-repeat */
		if(g_kbd_active && g_rep_usage != 0){
			uint64_t now = time_us_64();
			if(now >= g_rep_next_us){
				usbkbd_emit(g_rep_char);
				g_rep_next_us = now + 40000u; /* 25 Hz repeat */
			}
		}

		/* Catch silent disconnects even if IRQ edge was missed */
		if((g_kbd_active || have_hub) && read_root_speed() == 0){
			g_port_changed = 1;
			continue;
		}

		usbkbd_wait_ms(g_rep_usage ? 20 : 50);
	}
}
