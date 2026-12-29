// SPDX-License-Identifier: GPL-2.0
/*
 * carplay_gadget.c — Standalone USB gadget driver for wired CarPlay bring-up
 * (M1/M2) on rooted Android DWC3 phones (tested target: Linux 6.12
 * android16-6.12-2026-03 GKI, a600000.dwc3, strict kCFI + extended modversions).
 *
 * v3 changes (after 6-way 2016 Peugeot 308 A/B capture):
 *   - Replace fake Config 2 (FF/FE/02 Mux) with authentic iPhone Config 2
 *     ("iPod USB Interface": UAC1 Audio Control + Audio Streaming alt 0/1 +
 *     HID 03/00/00 with vendor-defined 0xFF00 Report Descriptor).
 *   - Add alt 1 (2 bulk EPs) to Config 4 Apple USB Ethernet (FF/FD/01).
 *   - Allocate and enable real USB endpoints via usb_ep_autoconfig() +
 *     usb_ep_enable(), and queue OUT reads on active Bulk endpoints to capture
 *     any non-EP0 traffic (iAP2 detect FF 55 02 00 EE 10, usbmux, etc.).
 *   - Handle GET_DESCRIPTOR(HID=0x21 / HID_REPORT=0x22) on USB_RECIP_INTERFACE,
 *     and log/ACK HID class requests (SET_IDLE, SET_PROTOCOL, SET_REPORT, etc.).
 *   - Fix silent drop bug: log EVERY unhandled standard/class/vendor request.
 */

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kfifo.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/usb/ch9.h>
#include <linux/usb/gadget.h>
#include <linux/wait.h>

#define DRIVER_NAME     "carplay_gadget"
#define EP0_BUF_SIZE    512
#define EP_OUT_BUF_SIZE 512
#define EVENT_FIFO_SIZE 8192

#define STR_MANUFACTURER 1
#define STR_PRODUCT      2
#define STR_SERIAL       3
#define STR_CONFIG_PTP   4
#define STR_CONFIG_IPOD  5
#define STR_CONFIG_MUX   6
#define STR_CONFIG_ETH   7

#define HID_DT_HID       0x21
#define HID_DT_REPORT    0x22

#define HID_REQ_GET_REPORT   0x01
#define HID_REQ_GET_IDLE     0x02
#define HID_REQ_GET_PROTOCOL 0x03
#define HID_REQ_SET_REPORT   0x09
#define HID_REQ_SET_IDLE     0x0a
#define HID_REQ_SET_PROTOCOL 0x0b

static char *udc_name = "a600000.dwc3";
module_param(udc_name, charp, 0444);
MODULE_PARM_DESC(udc_name, "UDC device name to bind (default: a600000.dwc3)");

static ushort vid = 0x05ac;
module_param(vid, ushort, 0444);
MODULE_PARM_DESC(vid, "USB idVendor (default: 0x05ac Apple)");

static ushort pid = 0x12a8;
module_param(pid, ushort, 0444);
MODULE_PARM_DESC(pid, "USB idProduct (default: 0x12a8 iPhone)");

static ushort bcd_device = 0x0f01;
module_param(bcd_device, ushort, 0444);
MODULE_PARM_DESC(bcd_device, "USB bcdDevice (default: 0x0f01)");

static char *serial_str = "00008110000000000000001E";
module_param(serial_str, charp, 0444);
MODULE_PARM_DESC(serial_str, "USB iSerialNumber string");

static int reply_53_byte = 0x01;
module_param(reply_53_byte, int, 0644);
MODULE_PARM_DESC(reply_53_byte,
		 "First byte returned for vendor IN 0x53 (default 0x01; <0 to STALL)");

static int ack_40 = 1;
module_param(ack_40, int, 0644);
MODULE_PARM_DESC(ack_40,
		 "1 = ACK vendor OUT 0x40 (charging/probe), 0 = STALL & log only");

static int ack_51 = 1;
module_param(ack_51, int, 0644);
MODULE_PARM_DESC(ack_51,
		 "1 = ACK vendor 0x51 and emit role_switch_req, 0 = STALL & log only");

static int single_config_idx = -1;
module_param(single_config_idx, int, 0444);
MODULE_PARM_DESC(single_config_idx,
		 "-1 = expose all 4 iPhone configs, 0..3 = expose only that config");

enum cp_ep_slot {
	EP_PTP_IN = 0,
	EP_PTP_OUT,
	EP_PTP_INT,
	EP_MUX_IN,
	EP_MUX_OUT,
	EP_HID_IN,
	EP_ETH_IN,
	EP_ETH_OUT,
	EP_COUNT,
};

struct cp_ep_state {
	struct usb_ep *ep;
	struct usb_request *req;
	bool enabled;
	bool is_out;
	const char *label;
	struct usb_endpoint_descriptor desc;
};

struct cp_dev {
	struct usb_gadget *gadget;
	struct usb_request *ep0_req;
	u8 config;
	u8 eth_alt;
	u8 aud_alt;
	bool bound;
	bool pending_out;
	u8 last_req;
	const char *pending_kind;

	struct cp_ep_state eps[EP_COUNT];
	struct usb_ep *aud_in_ep;
	bool aud_enabled;

	spinlock_t fifo_lock;
	DECLARE_KFIFO(events, char, EVENT_FIFO_SIZE);
	wait_queue_head_t waitq;
};

static struct cp_dev *g_cp;

/* Device descriptor */
static struct usb_device_descriptor cp_device_desc = {
	.bLength            = USB_DT_DEVICE_SIZE,
	.bDescriptorType    = USB_DT_DEVICE,
	.bcdUSB             = cpu_to_le16(0x0200),
	.bDeviceClass       = 0x00,
	.bDeviceSubClass    = 0x00,
	.bDeviceProtocol    = 0x00,
	.bMaxPacketSize0    = 64,
	.idVendor           = cpu_to_le16(0x05ac),
	.idProduct          = cpu_to_le16(0x12a8),
	.bcdDevice          = cpu_to_le16(0x0f01),
	.iManufacturer      = STR_MANUFACTURER,
	.iProduct           = STR_PRODUCT,
	.iSerialNumber      = STR_SERIAL,
	.bNumConfigurations = 4,
};

static struct usb_qualifier_descriptor cp_qual_desc = {
	.bLength            = sizeof(struct usb_qualifier_descriptor),
	.bDescriptorType    = USB_DT_DEVICE_QUALIFIER,
	.bcdUSB             = cpu_to_le16(0x0200),
	.bDeviceClass       = 0x00,
	.bDeviceSubClass    = 0x00,
	.bDeviceProtocol    = 0x00,
	.bMaxPacketSize0    = 64,
	.bNumConfigurations = 4,
	.bRESERVED          = 0,
};

/* Minimal valid Apple iAP-style vendor-defined (0xFF00) HID report descriptor */
static const u8 cp_hid_report_desc[] = {
	0x06, 0x00, 0xff, /* Usage Page (Vendor Defined 0xFF00) */
	0x09, 0x01,       /* Usage (0x01) */
	0xa1, 0x01,       /* Collection (Application) */
	0x15, 0x00,       /*   Logical Minimum (0) */
	0x26, 0xff, 0x00, /*   Logical Maximum (255) */
	0x75, 0x08,       /*   Report Size (8) */
	0x85, 0x01,       /*   Report ID (1) */
	0x95, 0x3f,       /*   Report Count (63) */
	0x09, 0x01,       /*   Usage (0x01) */
	0x81, 0x02,       /*   Input (Data,Var,Abs) */
	0x85, 0x02,       /*   Report ID (2) */
	0x95, 0x3f,       /*   Report Count (63) */
	0x09, 0x01,       /*   Usage (0x01) */
	0x91, 0x02,       /*   Output (Data,Var,Abs) */
	0xc0,             /* End Collection */
};

static const u8 cp_hid_desc[9] = {
	9, HID_DT_HID,
	0x11, 0x01, /* bcdHID 1.11 */
	0x00,       /* bCountryCode */
	0x01,       /* bNumDescriptors */
	HID_DT_REPORT,
	sizeof(cp_hid_report_desc) & 0xff,
	(sizeof(cp_hid_report_desc) >> 8) & 0xff,
};

/* Static High-Speed endpoint descriptor templates (addresses patched on bind) */
static struct usb_endpoint_descriptor cp_tpl_ptp_in = {
	.bLength          = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType  = USB_DT_ENDPOINT,
	.bEndpointAddress = USB_DIR_IN,
	.bmAttributes     = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize   = cpu_to_le16(512),
};

static struct usb_endpoint_descriptor cp_tpl_ptp_out = {
	.bLength          = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType  = USB_DT_ENDPOINT,
	.bEndpointAddress = USB_DIR_OUT,
	.bmAttributes     = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize   = cpu_to_le16(512),
};

static struct usb_endpoint_descriptor cp_tpl_ptp_int = {
	.bLength          = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType  = USB_DT_ENDPOINT,
	.bEndpointAddress = USB_DIR_IN,
	.bmAttributes     = USB_ENDPOINT_XFER_INT,
	.wMaxPacketSize   = cpu_to_le16(64),
	.bInterval        = 10,
};

static struct usb_endpoint_descriptor cp_tpl_mux_in = {
	.bLength          = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType  = USB_DT_ENDPOINT,
	.bEndpointAddress = USB_DIR_IN,
	.bmAttributes     = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize   = cpu_to_le16(512),
};

static struct usb_endpoint_descriptor cp_tpl_mux_out = {
	.bLength          = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType  = USB_DT_ENDPOINT,
	.bEndpointAddress = USB_DIR_OUT,
	.bmAttributes     = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize   = cpu_to_le16(512),
};

static struct usb_endpoint_descriptor cp_tpl_hid_in = {
	.bLength          = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType  = USB_DT_ENDPOINT,
	.bEndpointAddress = USB_DIR_IN,
	.bmAttributes     = USB_ENDPOINT_XFER_INT,
	.wMaxPacketSize   = cpu_to_le16(64),
	.bInterval        = 4,
};

static struct usb_endpoint_descriptor cp_tpl_eth_in = {
	.bLength          = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType  = USB_DT_ENDPOINT,
	.bEndpointAddress = USB_DIR_IN,
	.bmAttributes     = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize   = cpu_to_le16(512),
};

static struct usb_endpoint_descriptor cp_tpl_eth_out = {
	.bLength          = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType  = USB_DT_ENDPOINT,
	.bEndpointAddress = USB_DIR_OUT,
	.bmAttributes     = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize   = cpu_to_le16(512),
};

static struct usb_endpoint_descriptor cp_tpl_aud_in = {
	.bLength          = USB_DT_ENDPOINT_AUDIO_SIZE,
	.bDescriptorType  = USB_DT_ENDPOINT,
	.bEndpointAddress = USB_DIR_IN,
	.bmAttributes     = USB_ENDPOINT_XFER_ISOC | USB_ENDPOINT_SYNC_ASYNC,
	.wMaxPacketSize   = cpu_to_le16(192),
	.bInterval        = 4,
};

/* Helper macros for compact High-Speed descriptors */
#define CP_EP_DESC(addr, attrs, maxp, interval) \
	7, USB_DT_ENDPOINT, (addr), (attrs), ((maxp) & 0xff), (((maxp) >> 8) & 0xff), (interval)

#define CP_INTF_DESC(num, alt, num_ep, cls, sub, proto, str_idx) \
	USB_DT_INTERFACE_SIZE, USB_DT_INTERFACE, (num), (alt), (num_ep), (cls), (sub), (proto), (str_idx)

#define CP_CFG_DESC(total_len, num_intf, cfg_val, str_idx) \
	USB_DT_CONFIG_SIZE, USB_DT_CONFIG, ((total_len) & 0xff), (((total_len) >> 8) & 0xff), \
	(num_intf), (cfg_val), (str_idx), (USB_CONFIG_ATT_ONE | USB_CONFIG_ATT_SELFPOWER), 250

/* Mutable config descriptor buffers so endpoint addresses match autoconfig */

/* Config 1: PTP (Still Image 06/01/01, 3 EPs) — total 39 bytes */
static u8 cp_cfg1_ptp[] = {
	CP_CFG_DESC(39, 1, 1, STR_CONFIG_PTP),
	CP_INTF_DESC(0, 0, 3, 0x06, 0x01, 0x01, STR_CONFIG_PTP),
	CP_EP_DESC(0x81, USB_ENDPOINT_XFER_BULK, 512, 0), /* [20] ptp_in */
	CP_EP_DESC(0x01, USB_ENDPOINT_XFER_BULK, 512, 0), /* [27] ptp_out */
	CP_EP_DESC(0x82, USB_ENDPOINT_XFER_INT, 64, 10),  /* [34] ptp_int */
};

/*
 * Config 2: "iPod USB Interface" — authentic UAC1 Audio + HID
 *   Intf 0: Audio Control (01/01/00)                  = 9 + 30 = 39B
 *   Intf 1: Audio Streaming (01/02/00) alt 0 + alt 1  = 9 + 43 = 52B
 *   Intf 2: HID (03/00/00) + HID desc + Int IN EP     = 9 + 9 + 7 = 25B
 *   Total = 9 + 39 + 52 + 25 = 125 bytes
 */
#define CFG2_OFF_AUD_IN 86 /* 9+39+9+9+7+11+2 */
#define CFG2_OFF_HID_IN 120 /* 9+39+52+9+9+2 */
static u8 cp_cfg2_ipod[] = {
	CP_CFG_DESC(125, 3, 2, STR_CONFIG_IPOD),
	/* Intf 0: Audio Control (9 + 9 + 12 + 9 = 39B) */
	CP_INTF_DESC(0, 0, 0, 0x01, 0x01, 0x00, STR_CONFIG_IPOD),
	9, 0x24, 0x01, 0x00, 0x01, 0x1e, 0x00, 0x01, 0x01, /* AC Header (wTotalLength=30) */
	12, 0x24, 0x02, 0x01, 0x01, 0x02, 0x00, 0x02, 0x03, 0x00, 0x00, 0x00, /* Input Term (Mic) */
	9, 0x24, 0x03, 0x02, 0x01, 0x01, 0x00, 0x01, 0x00, /* Output Term (USB Streaming) */
	/* Intf 1: Audio Streaming alt 0 (9B) */
	CP_INTF_DESC(1, 0, 0, 0x01, 0x02, 0x00, 0),
	/* Intf 1: Audio Streaming alt 1 (9 + 7 + 11 + 9 + 7 = 43B) */
	CP_INTF_DESC(1, 1, 1, 0x01, 0x02, 0x00, 0),
	7, 0x24, 0x01, 0x02, 0x01, 0x01, 0x00,             /* AS General (PCM) */
	11, 0x24, 0x02, 0x01, 0x02, 0x02, 0x10, 0x01, 0x44, 0xac, 0x00, /* Type I, 2ch, 16b, 44.1kHz */
	9, USB_DT_ENDPOINT, 0x83, 0x05, 0xc0, 0x00, 0x04, 0x00, 0x00,   /* [86] Isoch IN 192B */
	7, 0x25, 0x01, 0x01, 0x00, 0x00, 0x00,             /* CS AS Endpoint */
	/* Intf 2: HID (9 + 9 + 7 = 25B) */
	CP_INTF_DESC(2, 0, 1, 0x03, 0x00, 0x00, 0),
	9, HID_DT_HID, 0x11, 0x01, 0x00, 0x01, HID_DT_REPORT,
	sizeof(cp_hid_report_desc) & 0xff, (sizeof(cp_hid_report_desc) >> 8) & 0xff,
	CP_EP_DESC(0x84, USB_ENDPOINT_XFER_INT, 64, 4),    /* [120] hid_in */
};

/* Config 3: PTP + Apple USB Multiplexor — total 62 bytes */
static u8 cp_cfg3_ptp_mux[] = {
	CP_CFG_DESC(62, 2, 3, STR_CONFIG_MUX),
	CP_INTF_DESC(0, 0, 3, 0x06, 0x01, 0x01, STR_CONFIG_PTP),
	CP_EP_DESC(0x81, USB_ENDPOINT_XFER_BULK, 512, 0), /* [20] ptp_in */
	CP_EP_DESC(0x01, USB_ENDPOINT_XFER_BULK, 512, 0), /* [27] ptp_out */
	CP_EP_DESC(0x82, USB_ENDPOINT_XFER_INT, 64, 10),  /* [34] ptp_int */
	CP_INTF_DESC(1, 0, 2, USB_CLASS_VENDOR_SPEC, 0xfe, 0x02, STR_CONFIG_MUX),
	CP_EP_DESC(0x85, USB_ENDPOINT_XFER_BULK, 512, 0), /* [50] mux_in */
	CP_EP_DESC(0x02, USB_ENDPOINT_XFER_BULK, 512, 0), /* [57] mux_out */
};

/*
 * Config 4: PTP + Apple USB Multiplexor + Apple USB Ethernet (FF/FD/01 alt 0 + alt 1)
 * Total = 62 + 9 (alt 0) + 9 + 7 + 7 (alt 1) = 94 bytes
 */
static u8 cp_cfg4_ptp_mux_eth[] = {
	CP_CFG_DESC(94, 3, 4, STR_CONFIG_ETH),
	CP_INTF_DESC(0, 0, 3, 0x06, 0x01, 0x01, STR_CONFIG_PTP),
	CP_EP_DESC(0x81, USB_ENDPOINT_XFER_BULK, 512, 0), /* [20] ptp_in */
	CP_EP_DESC(0x01, USB_ENDPOINT_XFER_BULK, 512, 0), /* [27] ptp_out */
	CP_EP_DESC(0x82, USB_ENDPOINT_XFER_INT, 64, 10),  /* [34] ptp_int */
	CP_INTF_DESC(1, 0, 2, USB_CLASS_VENDOR_SPEC, 0xfe, 0x02, STR_CONFIG_MUX),
	CP_EP_DESC(0x85, USB_ENDPOINT_XFER_BULK, 512, 0), /* [50] mux_in */
	CP_EP_DESC(0x02, USB_ENDPOINT_XFER_BULK, 512, 0), /* [57] mux_out */
	CP_INTF_DESC(2, 0, 0, USB_CLASS_VENDOR_SPEC, 0xfd, 0x01, STR_CONFIG_ETH),
	CP_INTF_DESC(2, 1, 2, USB_CLASS_VENDOR_SPEC, 0xfd, 0x01, STR_CONFIG_ETH),
	CP_EP_DESC(0x86, USB_ENDPOINT_XFER_BULK, 512, 0), /* [82] eth_in */
	CP_EP_DESC(0x03, USB_ENDPOINT_XFER_BULK, 512, 0), /* [89] eth_out */
};

struct cp_cfg_entry {
	u8 *data;
	u16 len;
};

static const struct cp_cfg_entry cp_configs[] = {
	{ cp_cfg1_ptp,         sizeof(cp_cfg1_ptp) },
	{ cp_cfg2_ipod,        sizeof(cp_cfg2_ipod) },
	{ cp_cfg3_ptp_mux,     sizeof(cp_cfg3_ptp_mux) },
	{ cp_cfg4_ptp_mux_eth, sizeof(cp_cfg4_ptp_mux_eth) },
};

/* Event ring helper (safe from IRQ context) */
static void cp_emit_event(struct cp_dev *cp, const char *fmt, ...)
{
	char line[256];
	va_list args;
	unsigned long flags;
	int len;

	if (!cp)
		return;

	va_start(args, fmt);
	len = vscnprintf(line, sizeof(line), fmt, args);
	va_end(args);

	if (len <= 0)
		return;

	pr_info(DRIVER_NAME ": %s", line);

	spin_lock_irqsave(&cp->fifo_lock, flags);
	if (kfifo_avail(&cp->events) >= len)
		kfifo_in(&cp->events, line, len);
	spin_unlock_irqrestore(&cp->fifo_lock, flags);

	wake_up_interruptible(&cp->waitq);
}

static void cp_emit_hex(struct cp_dev *cp, const char *ev, const char *tag,
			const u8 *d, unsigned int actual)
{
	char hex[96];
	int pos = 0;
	unsigned int i;
	unsigned int n = min_t(unsigned int, actual, 32U);

	hex[0] = '\0';
	for (i = 0; i < n && pos + 3 < sizeof(hex); i++)
		pos += scnprintf(hex + pos, sizeof(hex) - pos, "%02x", d[i]);

	cp_emit_event(cp, "{\"event\":\"%s\",\"tag\":\"%s\",\"actual\":%u,\"hex\":\"%s\"}\n",
		      ev, tag, actual, hex);
}

/* Active endpoint OUT reader */
static void cp_ep_out_complete(struct usb_ep *ep, struct usb_request *req)
{
	struct cp_dev *cp = g_cp;
	struct cp_ep_state *slot = req->context;

	if (!cp || !slot)
		return;

	if (req->status == 0 && req->actual > 0) {
		cp_emit_hex(cp, "ep_out", slot->label, req->buf, req->actual);
	} else if (req->status != 0 && req->status != -ESHUTDOWN && req->status != -ECONNRESET) {
		cp_emit_event(cp, "{\"event\":\"ep_out_err\",\"tag\":\"%s\",\"status\":%d}\n",
			      slot->label, req->status);
	}

	if (slot->enabled && req->status == 0 && cp->bound) {
		req->length = EP_OUT_BUF_SIZE;
		usb_ep_queue(ep, req, GFP_ATOMIC);
	}
}

static void cp_ep_slot_disable(struct cp_ep_state *slot)
{
	if (!slot->ep || !slot->enabled)
		return;
	slot->enabled = false;
	usb_ep_disable(slot->ep);
}

static void cp_ep_slot_enable(struct cp_dev *cp, struct cp_ep_state *slot)
{
	int ret;

	if (!slot->ep || slot->enabled)
		return;

	ret = usb_ep_enable(slot->ep);
	if (ret) {
		cp_emit_event(cp, "{\"event\":\"ep_enable_err\",\"tag\":\"%s\",\"err\":%d}\n",
			      slot->label, ret);
		return;
	}
	slot->enabled = true;

	if (slot->is_out && slot->req) {
		slot->req->length = EP_OUT_BUF_SIZE;
		slot->req->complete = cp_ep_out_complete;
		slot->req->context = slot;
		ret = usb_ep_queue(slot->ep, slot->req, GFP_ATOMIC);
		if (ret)
			cp_emit_event(cp, "{\"event\":\"ep_queue_err\",\"tag\":\"%s\",\"err\":%d}\n",
				      slot->label, ret);
	}
}

static void cp_disable_all_eps(struct cp_dev *cp)
{
	int i;

	for (i = 0; i < EP_COUNT; i++)
		cp_ep_slot_disable(&cp->eps[i]);

	if (cp->aud_in_ep && cp->aud_enabled) {
		cp->aud_enabled = false;
		usb_ep_disable(cp->aud_in_ep);
	}
	cp->eth_alt = 0;
	cp->aud_alt = 0;
}

static void cp_apply_config_eps(struct cp_dev *cp, u8 cfg_val)
{
	u8 real_cfg = cfg_val;

	cp_disable_all_eps(cp);
	if (cfg_val == 0)
		return;

	if (single_config_idx >= 0 && single_config_idx < ARRAY_SIZE(cp_configs))
		real_cfg = (u8)(single_config_idx + 1);

	switch (real_cfg) {
	case 1: /* PTP */
		cp_ep_slot_enable(cp, &cp->eps[EP_PTP_IN]);
		cp_ep_slot_enable(cp, &cp->eps[EP_PTP_OUT]);
		cp_ep_slot_enable(cp, &cp->eps[EP_PTP_INT]);
		break;
	case 2: /* iPod Audio + HID */
		cp_ep_slot_enable(cp, &cp->eps[EP_HID_IN]);
		break;
	case 3: /* PTP + Mux */
		cp_ep_slot_enable(cp, &cp->eps[EP_PTP_IN]);
		cp_ep_slot_enable(cp, &cp->eps[EP_PTP_OUT]);
		cp_ep_slot_enable(cp, &cp->eps[EP_PTP_INT]);
		cp_ep_slot_enable(cp, &cp->eps[EP_MUX_IN]);
		cp_ep_slot_enable(cp, &cp->eps[EP_MUX_OUT]);
		break;
	case 4: /* PTP + Mux + Eth (alt 0 idle) */
		cp_ep_slot_enable(cp, &cp->eps[EP_PTP_IN]);
		cp_ep_slot_enable(cp, &cp->eps[EP_PTP_OUT]);
		cp_ep_slot_enable(cp, &cp->eps[EP_PTP_INT]);
		cp_ep_slot_enable(cp, &cp->eps[EP_MUX_IN]);
		cp_ep_slot_enable(cp, &cp->eps[EP_MUX_OUT]);
		break;
	default:
		break;
	}
}

static void cp_patch_desc_addrs(struct cp_dev *cp)
{
	u8 a_ptp_in  = cp->eps[EP_PTP_IN].ep  ? cp->eps[EP_PTP_IN].ep->address  : 0x81;
	u8 a_ptp_out = cp->eps[EP_PTP_OUT].ep ? cp->eps[EP_PTP_OUT].ep->address : 0x01;
	u8 a_ptp_int = cp->eps[EP_PTP_INT].ep ? cp->eps[EP_PTP_INT].ep->address : 0x82;
	u8 a_mux_in  = cp->eps[EP_MUX_IN].ep  ? cp->eps[EP_MUX_IN].ep->address  : 0x85;
	u8 a_mux_out = cp->eps[EP_MUX_OUT].ep ? cp->eps[EP_MUX_OUT].ep->address : 0x02;
	u8 a_hid_in  = cp->eps[EP_HID_IN].ep  ? cp->eps[EP_HID_IN].ep->address  : 0x84;
	u8 a_eth_in  = cp->eps[EP_ETH_IN].ep  ? cp->eps[EP_ETH_IN].ep->address  : 0x86;
	u8 a_eth_out = cp->eps[EP_ETH_OUT].ep ? cp->eps[EP_ETH_OUT].ep->address : 0x03;
	u8 a_aud_in  = cp->aud_in_ep          ? cp->aud_in_ep->address          : 0x83;

	/* Config 1: PTP */
	cp_cfg1_ptp[20] = a_ptp_in;
	cp_cfg1_ptp[27] = a_ptp_out;
	cp_cfg1_ptp[34] = a_ptp_int;

	/* Config 2: Audio + HID */
	cp_cfg2_ipod[CFG2_OFF_AUD_IN] = a_aud_in;
	cp_cfg2_ipod[CFG2_OFF_HID_IN] = a_hid_in;

	/* Config 3: PTP + Mux */
	cp_cfg3_ptp_mux[20] = a_ptp_in;
	cp_cfg3_ptp_mux[27] = a_ptp_out;
	cp_cfg3_ptp_mux[34] = a_ptp_int;
	cp_cfg3_ptp_mux[50] = a_mux_in;
	cp_cfg3_ptp_mux[57] = a_mux_out;

	/* Config 4: PTP + Mux + Eth */
	cp_cfg4_ptp_mux_eth[20] = a_ptp_in;
	cp_cfg4_ptp_mux_eth[27] = a_ptp_out;
	cp_cfg4_ptp_mux_eth[34] = a_ptp_int;
	cp_cfg4_ptp_mux_eth[50] = a_mux_in;
	cp_cfg4_ptp_mux_eth[57] = a_mux_out;
	cp_cfg4_ptp_mux_eth[82] = a_eth_in;
	cp_cfg4_ptp_mux_eth[89] = a_eth_out;
}

static int cp_encode_utf16_string(u8 *buf, int max_len, const char *s)
{
	int slen = strlen(s);
	int i;
	int total = 2 + slen * 2;

	if (total > max_len) {
		slen = (max_len - 2) / 2;
		total = 2 + slen * 2;
	}
	if (total < 2)
		return -EINVAL;

	buf[0] = (u8)total;
	buf[1] = USB_DT_STRING;
	for (i = 0; i < slen; i++) {
		buf[2 + i * 2] = (u8)s[i];
		buf[3 + i * 2] = 0x00;
	}
	return total;
}

static int cp_handle_string(u8 *buf, int max_len, u8 idx)
{
	switch (idx) {
	case 0:
		if (max_len < 4)
			return -EINVAL;
		buf[0] = 4;
		buf[1] = USB_DT_STRING;
		buf[2] = 0x09; /* en-US 0x0409 LE */
		buf[3] = 0x04;
		return 4;
	case STR_MANUFACTURER:
		return cp_encode_utf16_string(buf, max_len, "Apple Inc.");
	case STR_PRODUCT:
		return cp_encode_utf16_string(buf, max_len, "iPhone");
	case STR_SERIAL:
		return cp_encode_utf16_string(buf, max_len, serial_str ? serial_str : "00008110");
	case STR_CONFIG_PTP:
		return cp_encode_utf16_string(buf, max_len, "PTP");
	case STR_CONFIG_IPOD:
		return cp_encode_utf16_string(buf, max_len, "iPod USB Interface");
	case STR_CONFIG_MUX:
		return cp_encode_utf16_string(buf, max_len, "PTP + Apple Mobile Device");
	case STR_CONFIG_ETH:
		return cp_encode_utf16_string(buf, max_len, "PTP + Apple Mobile Device + Apple USB Ethernet");
	default:
		return -EOPNOTSUPP;
	}
}

static void cp_ep0_complete(struct usb_ep *ep, struct usb_request *req)
{
	struct cp_dev *cp = g_cp;

	if (!cp)
		return;

	if (req->status != 0) {
		cp_emit_event(cp, "{\"event\":\"ep0_err\",\"status\":%d,\"actual\":%u}\n",
			      req->status, req->actual);
		cp->pending_out = false;
		return;
	}

	if (cp->pending_out) {
		char tag[24];

		scnprintf(tag, sizeof(tag), "%s_0x%02x",
			  cp->pending_kind ? cp->pending_kind : "out", cp->last_req);
		cp_emit_hex(cp, "ep0_out_data", tag, req->buf, req->actual);
		cp->pending_out = false;
	}
}

static int cp_queue_ep0(struct usb_gadget *gadget, struct usb_request *req, int len, u16 w_length)
{
	if (len < 0)
		return len;

	req->length = min_t(unsigned int, len, w_length);
	req->zero = (len < w_length) && (len > 0) && (len % gadget->ep0->maxpacket == 0);
	req->complete = cp_ep0_complete;
	return usb_ep_queue(gadget->ep0, req, GFP_ATOMIC);
}

static int cp_setup(struct usb_gadget *gadget, const struct usb_ctrlrequest *ctrl)
{
	struct cp_dev *cp = g_cp;
	struct usb_request *req;
	u8 type = ctrl->bRequestType;
	u8 b_req = ctrl->bRequest;
	u16 w_value = le16_to_cpu(ctrl->wValue);
	u16 w_index = le16_to_cpu(ctrl->wIndex);
	u16 w_length = le16_to_cpu(ctrl->wLength);
	int ret = -EOPNOTSUPP;
	u8 *buf;

	if (!cp || !cp->ep0_req)
		return -ENODEV;

	req = cp->ep0_req;
	buf = req->buf;
	cp->pending_out = false;

	if ((type & USB_TYPE_MASK) == USB_TYPE_STANDARD) {
		switch (b_req) {
		case USB_REQ_GET_DESCRIPTOR: {
			u8 desc_type = w_value >> 8;
			u8 desc_idx = w_value & 0xff;

			if ((type & USB_RECIP_MASK) == USB_RECIP_INTERFACE) {
				if (desc_type == HID_DT_HID) {
					memcpy(buf, cp_hid_desc, sizeof(cp_hid_desc));
					ret = sizeof(cp_hid_desc);
				} else if (desc_type == HID_DT_REPORT) {
					memcpy(buf, cp_hid_report_desc, sizeof(cp_hid_report_desc));
					ret = sizeof(cp_hid_report_desc);
				}
				cp_emit_event(cp,
					      "{\"event\":\"get_intf_desc\",\"bmRequestType\":\"0x%02x\",\"type\":\"0x%02x\",\"idx\":%u,\"intf\":%u,\"wLength\":%u,\"len\":%d}\n",
					      type, desc_type, desc_idx, w_index, w_length, ret);
				break;
			}

			if (type != (USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE)) {
				cp_emit_event(cp,
					      "{\"event\":\"std_unhandled\",\"bmRequestType\":\"0x%02x\",\"bRequest\":\"0x%02x\",\"wValue\":\"0x%04x\",\"wIndex\":\"0x%04x\",\"wLength\":%u}\n",
					      type, b_req, w_value, w_index, w_length);
				break;
			}

			switch (desc_type) {
			case USB_DT_DEVICE:
				cp_device_desc.bMaxPacketSize0 = gadget->ep0->maxpacket;
				memcpy(buf, &cp_device_desc, sizeof(cp_device_desc));
				ret = sizeof(cp_device_desc);
				cp_emit_event(cp, "{\"event\":\"get_device_desc\",\"wLength\":%u}\n",
					      w_length);
				break;
			case USB_DT_DEVICE_QUALIFIER:
				cp_qual_desc.bMaxPacketSize0 = gadget->ep0->maxpacket;
				memcpy(buf, &cp_qual_desc, sizeof(cp_qual_desc));
				ret = sizeof(cp_qual_desc);
				break;
			case USB_DT_CONFIG:
			case USB_DT_OTHER_SPEED_CONFIG: {
				u8 cfg_i = (single_config_idx >= 0 && single_config_idx < ARRAY_SIZE(cp_configs))
					   ? (u8)single_config_idx : desc_idx;

				if (cfg_i < ARRAY_SIZE(cp_configs)) {
					memcpy(buf, cp_configs[cfg_i].data, cp_configs[cfg_i].len);
					buf[1] = desc_type;
					if (single_config_idx >= 0)
						buf[5] = 1; /* bConfigurationValue=1 in single mode */
					ret = cp_configs[cfg_i].len;
				}
				cp_emit_event(cp,
					      "{\"event\":\"get_config_desc\",\"type\":%u,\"idx\":%u,\"wLength\":%u,\"len\":%d}\n",
					      desc_type, desc_idx, w_length, ret);
				break;
			}
			case USB_DT_STRING:
				ret = cp_handle_string(buf, EP0_BUF_SIZE, desc_idx);
				cp_emit_event(cp,
					      "{\"event\":\"get_string_desc\",\"idx\":%u,\"wLength\":%u,\"len\":%d}\n",
					      desc_idx, w_length, ret);
				break;
			default:
				cp_emit_event(cp,
					      "{\"event\":\"get_desc_unknown\",\"type\":\"0x%02x\",\"idx\":%u,\"wLength\":%u}\n",
					      desc_type, desc_idx, w_length);
				break;
			}
			break;
		}
		case USB_REQ_SET_CONFIGURATION:
			if (type != (USB_DIR_OUT | USB_TYPE_STANDARD | USB_RECIP_DEVICE)) {
				cp_emit_event(cp,
					      "{\"event\":\"std_unhandled\",\"bmRequestType\":\"0x%02x\",\"bRequest\":\"0x%02x\",\"wValue\":\"0x%04x\",\"wIndex\":\"0x%04x\",\"wLength\":%u}\n",
					      type, b_req, w_value, w_index, w_length);
				break;
			}
			cp->config = w_value & 0xff;
			cp_apply_config_eps(cp, cp->config);
			cp_emit_event(cp, "{\"event\":\"set_config\",\"config\":%u}\n", cp->config);
			ret = 0;
			break;
		case USB_REQ_GET_CONFIGURATION:
			if (type != (USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE))
				break;
			buf[0] = cp->config;
			ret = 1;
			break;
		case USB_REQ_SET_INTERFACE: {
			u8 real_cfg = (single_config_idx >= 0 && single_config_idx < ARRAY_SIZE(cp_configs))
				      ? (u8)(single_config_idx + 1) : cp->config;

			cp_emit_event(cp, "{\"event\":\"set_interface\",\"intf\":%u,\"alt\":%u}\n",
				      w_index, w_value);
			if (real_cfg == 4 && w_index == 2) {
				if (w_value == 1) {
					cp_ep_slot_enable(cp, &cp->eps[EP_ETH_IN]);
					cp_ep_slot_enable(cp, &cp->eps[EP_ETH_OUT]);
					cp->eth_alt = 1;
				} else {
					cp_ep_slot_disable(&cp->eps[EP_ETH_IN]);
					cp_ep_slot_disable(&cp->eps[EP_ETH_OUT]);
					cp->eth_alt = 0;
				}
			} else if (real_cfg == 2 && w_index == 1 && cp->aud_in_ep) {
				if (w_value == 1 && !cp->aud_enabled) {
					if (!usb_ep_enable(cp->aud_in_ep))
						cp->aud_enabled = true;
					cp->aud_alt = 1;
				} else if (w_value == 0 && cp->aud_enabled) {
					cp->aud_enabled = false;
					usb_ep_disable(cp->aud_in_ep);
					cp->aud_alt = 0;
				}
			}
			ret = 0;
			break;
		}
		case USB_REQ_GET_INTERFACE:
			if (w_index == 2)
				buf[0] = cp->eth_alt;
			else if (w_index == 1)
				buf[0] = cp->aud_alt;
			else
				buf[0] = 0;
			ret = 1;
			break;
		case USB_REQ_GET_STATUS:
			buf[0] = (type & USB_RECIP_MASK) == USB_RECIP_DEVICE ? 0x01 : 0x00;
			buf[1] = 0x00;
			ret = 2;
			break;
		default:
			cp_emit_event(cp,
				      "{\"event\":\"std_unknown\",\"bmRequestType\":\"0x%02x\",\"bRequest\":\"0x%02x\",\"wValue\":\"0x%04x\",\"wIndex\":\"0x%04x\",\"wLength\":%u}\n",
				      type, b_req, w_value, w_index, w_length);
			break;
		}
	} else if ((type & USB_TYPE_MASK) == USB_TYPE_CLASS) {
		cp_emit_event(cp,
			      "{\"event\":\"class_req\",\"bmRequestType\":\"0x%02x\",\"bRequest\":\"0x%02x\",\"wValue\":\"0x%04x\",\"wIndex\":\"0x%04x\",\"wLength\":%u}\n",
			      type, b_req, w_value, w_index, w_length);
		if (b_req == HID_REQ_SET_IDLE || b_req == HID_REQ_SET_PROTOCOL) {
			ret = 0;
		} else if (b_req == HID_REQ_GET_IDLE || b_req == HID_REQ_GET_PROTOCOL) {
			buf[0] = (b_req == HID_REQ_GET_PROTOCOL) ? 1 : 0;
			ret = 1;
		} else if (b_req == HID_REQ_SET_REPORT && !(type & USB_DIR_IN) && w_length > 0) {
			cp->pending_out = true;
			cp->last_req = b_req;
			cp->pending_kind = "hid";
			ret = min_t(u16, w_length, EP0_BUF_SIZE);
		} else if (b_req == HID_REQ_GET_REPORT && (type & USB_DIR_IN) && w_length > 0) {
			u16 n = min_t(u16, w_length, EP0_BUF_SIZE);

			memset(buf, 0, n);
			ret = n;
		} else if (!(type & USB_DIR_IN) && w_length > 0) {
			cp->pending_out = true;
			cp->last_req = b_req;
			cp->pending_kind = "cls";
			ret = min_t(u16, w_length, EP0_BUF_SIZE);
		} else if (w_length == 0) {
			ret = 0;
		}
	} else if ((type & USB_TYPE_MASK) == USB_TYPE_VENDOR) {
		cp_emit_event(cp,
			      "{\"event\":\"vendor_req\",\"bmRequestType\":\"0x%02x\",\"bRequest\":\"0x%02x\",\"wValue\":\"0x%04x\",\"wIndex\":\"0x%04x\",\"wLength\":%u}\n",
			      type, b_req, w_value, w_index, w_length);

		if (b_req == 0x53 && (type & USB_DIR_IN)) {
			if (reply_53_byte >= 0 && w_length >= 1) {
				u16 n = min_t(u16, w_length, 4);

				memset(buf, 0, n);
				buf[0] = (u8)reply_53_byte;
				ret = n;
			} else if (reply_53_byte >= 0 && w_length == 0) {
				ret = 0;
			} else {
				ret = -EOPNOTSUPP;
			}
		} else if (b_req == 0x40 && !(type & USB_DIR_IN) && w_length == 0) {
			ret = ack_40 ? 0 : -EOPNOTSUPP;
		} else if (b_req == 0x51) {
			if (ack_51) {
				if ((type & USB_DIR_IN) && w_length > 0) {
					memset(buf, 0, min_t(u16, w_length, EP0_BUF_SIZE));
					ret = min_t(u16, w_length, EP0_BUF_SIZE);
				} else if (!(type & USB_DIR_IN) && w_length > 0) {
					cp->pending_out = true;
					cp->last_req = b_req;
					cp->pending_kind = "vnd";
					ret = min_t(u16, w_length, EP0_BUF_SIZE);
				} else {
					ret = 0;
				}
				cp_emit_event(cp,
					      "{\"event\":\"role_switch_req\",\"bRequest\":\"0x51\",\"wValue\":\"0x%04x\",\"wIndex\":\"0x%04x\",\"wLength\":%u}\n",
					      w_value, w_index, w_length);
			} else {
				ret = -EOPNOTSUPP;
			}
		} else if (!(type & USB_DIR_IN) && w_length > 0) {
			cp->pending_out = true;
			cp->last_req = b_req;
			cp->pending_kind = "vnd";
			ret = min_t(u16, w_length, EP0_BUF_SIZE);
		}
	} else {
		cp_emit_event(cp,
			      "{\"event\":\"other_req\",\"bmRequestType\":\"0x%02x\",\"bRequest\":\"0x%02x\",\"wValue\":\"0x%04x\",\"wIndex\":\"0x%04x\",\"wLength\":%u}\n",
			      type, b_req, w_value, w_index, w_length);
	}

	if (ret >= 0) {
		int qret = cp_queue_ep0(gadget, req, ret, w_length);

		if (qret < 0) {
			cp_emit_event(cp, "{\"event\":\"ep0_queue_err\",\"err\":%d}\n", qret);
			return qret;
		}
		return 0;
	}

	return ret;
}

static void cp_disconnect(struct usb_gadget *gadget)
{
	struct cp_dev *cp = g_cp;

	if (!cp)
		return;
	cp_disable_all_eps(cp);
	cp->config = 0;
	cp_emit_event(cp, "{\"event\":\"disconnect\"}\n");
}

static void cp_reset(struct usb_gadget *gadget)
{
	struct cp_dev *cp = g_cp;

	if (!cp)
		return;
	cp_disable_all_eps(cp);
	cp->config = 0;
	cp_emit_event(cp, "{\"event\":\"bus_reset\",\"speed\":%d}\n", gadget->speed);
}

static void cp_suspend(struct usb_gadget *gadget)
{
	cp_emit_event(g_cp, "{\"event\":\"suspend\"}\n");
}

static void cp_resume(struct usb_gadget *gadget)
{
	cp_emit_event(g_cp, "{\"event\":\"resume\"}\n");
}

static int cp_alloc_ep_slot(struct usb_gadget *gadget, struct cp_ep_state *slot,
			    struct usb_endpoint_descriptor *tpl, bool is_out,
			    const char *label)
{
	struct usb_ep *ep;

	slot->desc = *tpl;
	slot->is_out = is_out;
	slot->label = label;
	slot->enabled = false;

	ep = usb_ep_autoconfig(gadget, &slot->desc);
	if (!ep) {
		pr_warn(DRIVER_NAME ": autoconfig failed for %s\n", label);
		return -ENODEV;
	}
	ep->desc = &slot->desc;
	slot->ep = ep;

	if (is_out) {
		slot->req = usb_ep_alloc_request(ep, GFP_KERNEL);
		if (!slot->req)
			return -ENOMEM;
		slot->req->buf = kmalloc(EP_OUT_BUF_SIZE, GFP_KERNEL);
		if (!slot->req->buf) {
			usb_ep_free_request(ep, slot->req);
			slot->req = NULL;
			return -ENOMEM;
		}
	}
	return 0;
}

static void cp_free_eps(struct cp_dev *cp)
{
	int i;

	cp_disable_all_eps(cp);
	for (i = 0; i < EP_COUNT; i++) {
		struct cp_ep_state *slot = &cp->eps[i];

		if (slot->ep && slot->req) {
			kfree(slot->req->buf);
			usb_ep_free_request(slot->ep, slot->req);
			slot->req = NULL;
		}
		if (slot->ep) {
			slot->ep->claimed = false;
			slot->ep->desc = NULL;
			slot->ep = NULL;
		}
	}
	if (cp->aud_in_ep) {
		cp->aud_in_ep->claimed = false;
		cp->aud_in_ep->desc = NULL;
		cp->aud_in_ep = NULL;
	}
}

static int cp_bind(struct usb_gadget *gadget, struct usb_gadget_driver *driver)
{
	struct cp_dev *cp = g_cp;
	u8 ncfg = (single_config_idx >= 0 && single_config_idx < ARRAY_SIZE(cp_configs))
		  ? 1 : ARRAY_SIZE(cp_configs);
	struct usb_endpoint_descriptor aud_desc;
	int ret;

	if (!cp)
		return -ENODEV;

	cp->gadget = gadget;
	cp->ep0_req = usb_ep_alloc_request(gadget->ep0, GFP_KERNEL);
	if (!cp->ep0_req)
		return -ENOMEM;

	cp->ep0_req->buf = kmalloc(EP0_BUF_SIZE, GFP_KERNEL);
	if (!cp->ep0_req->buf) {
		usb_ep_free_request(gadget->ep0, cp->ep0_req);
		cp->ep0_req = NULL;
		return -ENOMEM;
	}

	/* Allocate real gadget endpoints (best-effort so bind stays resilient) */
	cp_alloc_ep_slot(gadget, &cp->eps[EP_PTP_IN],  &cp_tpl_ptp_in,  false, "ptp_in");
	cp_alloc_ep_slot(gadget, &cp->eps[EP_PTP_OUT], &cp_tpl_ptp_out, true,  "ptp_out");
	cp_alloc_ep_slot(gadget, &cp->eps[EP_PTP_INT], &cp_tpl_ptp_int, false, "ptp_int");
	cp_alloc_ep_slot(gadget, &cp->eps[EP_MUX_IN],  &cp_tpl_mux_in,  false, "mux_in");
	cp_alloc_ep_slot(gadget, &cp->eps[EP_MUX_OUT], &cp_tpl_mux_out, true,  "mux_out");
	cp_alloc_ep_slot(gadget, &cp->eps[EP_HID_IN],  &cp_tpl_hid_in,  false, "hid_in");
	cp_alloc_ep_slot(gadget, &cp->eps[EP_ETH_IN],  &cp_tpl_eth_in,  false, "eth_in");
	cp_alloc_ep_slot(gadget, &cp->eps[EP_ETH_OUT], &cp_tpl_eth_out, true,  "eth_out");

	aud_desc = cp_tpl_aud_in;
	cp->aud_in_ep = usb_ep_autoconfig(gadget, &aud_desc);
	if (cp->aud_in_ep) {
		cp_tpl_aud_in = aud_desc;
		cp->aud_in_ep->desc = &cp_tpl_aud_in;
	}

	cp_patch_desc_addrs(cp);

	cp_device_desc.idVendor = cpu_to_le16(vid);
	cp_device_desc.idProduct = cpu_to_le16(pid);
	cp_device_desc.bcdDevice = cpu_to_le16(bcd_device);
	cp_device_desc.bNumConfigurations = ncfg;
	cp_qual_desc.bNumConfigurations = ncfg;
	cp->bound = true;

	ret = (cp->eps[EP_HID_IN].ep ? 1 : 0) | (cp->aud_in_ep ? 2 : 0) |
	      (cp->eps[EP_MUX_OUT].ep ? 4 : 0) | (cp->eps[EP_ETH_OUT].ep ? 8 : 0);

	cp_emit_event(cp,
		      "{\"event\":\"bound\",\"udc\":\"%s\",\"vid\":\"0x%04x\",\"pid\":\"0x%04x\",\"ncfg\":%u,\"ack_51\":%d,\"reply_53\":%d,\"ep_mask\":%d}\n",
		      gadget->name, vid, pid, ncfg, ack_51, reply_53_byte, ret);
	return 0;
}

static void cp_unbind(struct usb_gadget *gadget)
{
	struct cp_dev *cp = g_cp;

	if (!cp)
		return;
	cp->bound = false;
	cp_free_eps(cp);
	if (cp->ep0_req) {
		usb_ep_dequeue(gadget->ep0, cp->ep0_req);
		kfree(cp->ep0_req->buf);
		usb_ep_free_request(gadget->ep0, cp->ep0_req);
		cp->ep0_req = NULL;
	}
	cp->gadget = NULL;
	cp_emit_event(cp, "{\"event\":\"unbound\"}\n");
}

static struct usb_gadget_driver cp_gadget_driver = {
	.function            = DRIVER_NAME,
	.max_speed           = USB_SPEED_HIGH,
	.match_existing_only = 1,
	.bind                = cp_bind,
	.unbind              = cp_unbind,
	.setup               = cp_setup,
	.disconnect          = cp_disconnect,
	.reset               = cp_reset,
	.suspend             = cp_suspend,
	.resume              = cp_resume,
	.driver = {
		.name  = DRIVER_NAME,
		.owner = THIS_MODULE,
	},
};

/* /dev/carplay_gadget misc char device for userspace event consumption */
static ssize_t cp_dev_read(struct file *file, char __user *buf, size_t count, loff_t *ppos)
{
	struct cp_dev *cp = g_cp;
	unsigned int copied = 0;
	int ret;

	if (!cp)
		return -ENODEV;

	if (kfifo_is_empty(&cp->events)) {
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(cp->waitq, !kfifo_is_empty(&cp->events));
		if (ret)
			return ret;
	}

	ret = kfifo_to_user(&cp->events, buf, count, &copied);
	return ret ? ret : copied;
}

static __poll_t cp_dev_poll(struct file *file, poll_table *wait)
{
	struct cp_dev *cp = g_cp;
	__poll_t mask = 0;

	if (!cp)
		return EPOLLERR;

	poll_wait(file, &cp->waitq, wait);
	if (!kfifo_is_empty(&cp->events))
		mask |= EPOLLIN | EPOLLRDNORM;
	return mask;
}

static const struct file_operations cp_fops = {
	.owner = THIS_MODULE,
	.read  = cp_dev_read,
	.poll  = cp_dev_poll,
};

static struct miscdevice cp_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name  = DRIVER_NAME,
	.fops  = &cp_fops,
};

static int __init cp_init(void)
{
	int ret;

	g_cp = kzalloc(sizeof(*g_cp), GFP_KERNEL);
	if (!g_cp)
		return -ENOMEM;

	spin_lock_init(&g_cp->fifo_lock);
	INIT_KFIFO(g_cp->events);
	init_waitqueue_head(&g_cp->waitq);

	ret = misc_register(&cp_misc);
	if (ret) {
		pr_err(DRIVER_NAME ": misc_register failed: %d\n", ret);
		goto err_free;
	}

	cp_gadget_driver.udc_name = udc_name;
	ret = usb_gadget_register_driver(&cp_gadget_driver);
	if (ret) {
		pr_err(DRIVER_NAME ": usb_gadget_register_driver(%s) failed: %d\n",
		       udc_name, ret);
		goto err_misc;
	}

	pr_info(DRIVER_NAME ": v3 loaded (udc=%s vid=0x%04x pid=0x%04x ack_51=%d reply_53=%d)\n",
		udc_name, vid, pid, ack_51, reply_53_byte);
	return 0;

err_misc:
	misc_deregister(&cp_misc);
err_free:
	kfree(g_cp);
	g_cp = NULL;
	return ret;
}

static void __exit cp_exit(void)
{
	usb_gadget_unregister_driver(&cp_gadget_driver);
	misc_deregister(&cp_misc);
	kfree(g_cp);
	g_cp = NULL;
	pr_info(DRIVER_NAME ": unloaded\n");
}

module_init(cp_init);
module_exit(cp_exit);

MODULE_AUTHOR("carplay-usb-bridge");
MODULE_DESCRIPTION("Multi-config iPhone (UAC1+HID+PTP+Mux+Eth) USB Gadget driver for wired CarPlay M1/M2");
MODULE_LICENSE("GPL");
