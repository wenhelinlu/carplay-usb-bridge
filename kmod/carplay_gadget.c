// SPDX-License-Identifier: GPL-2.0
/*
 * carplay_gadget.c — Standalone USB gadget driver for wired CarPlay bring-up
 * (M1/M2) on rooted Android DWC3 phones (tested target: Linux 6.12
 * android16-6.12-2026-03 GKI, a600000.dwc3, strict kCFI + extended modversions).
 *
 * v2 changes (after 2016 Peugeot 308 M1 capture):
 *   - Present authentic multi-configuration iPhone (0x05AC:0x12A8) descriptors
 *     with real endpoints (bNumConfigurations=4: PTP, Audio/HID-style+Mux,
 *     PTP+Apple USB Multiplexor, PTP+Mux+Apple Ethernet).
 *   - Serve GET_DESCRIPTOR(CONFIG, idx) per configuration index and log idx.
 *   - Log GET_DESCRIPTOR(STRING, idx) requests.
 *   - Reply to vendor IN 0x53 with 4 bytes [reply_53_byte, 0, 0, 0] (default 0x01)
 *     when wLength >= 4 (or 1 byte when wLength == 1).
 *   - ACK vendor OUT 0x40 (Apple USB charging/current negotiation) when wLength==0.
 *   - Keep role switching in userspace (carplay-usbd) so setup() never sleeps.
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
#define EVENT_FIFO_SIZE 4096

#define STR_MANUFACTURER 1
#define STR_PRODUCT      2
#define STR_SERIAL       3
#define STR_CONFIG_PTP   4
#define STR_CONFIG_IPOD  5
#define STR_CONFIG_MUX   6
#define STR_CONFIG_ETH   7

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

struct cp_dev {
	struct usb_gadget *gadget;
	struct usb_request *ep0_req;
	u8 config;
	bool bound;
	bool pending_vendor_out;
	u8 last_vendor_req;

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

/* Helper macros for compact High-Speed endpoint descriptors (7 bytes each) */
#define CP_EP_DESC(addr, attrs, maxp, interval) \
	7, USB_DT_ENDPOINT, (addr), (attrs), ((maxp) & 0xff), (((maxp) >> 8) & 0xff), (interval)

#define CP_INTF_DESC(num, alt, num_ep, cls, sub, proto, str_idx) \
	USB_DT_INTERFACE_SIZE, USB_DT_INTERFACE, (num), (alt), (num_ep), (cls), (sub), (proto), (str_idx)

#define CP_CFG_DESC(total_len, num_intf, cfg_val, str_idx) \
	USB_DT_CONFIG_SIZE, USB_DT_CONFIG, ((total_len) & 0xff), (((total_len) >> 8) & 0xff), \
	(num_intf), (cfg_val), (str_idx), (USB_CONFIG_ATT_ONE | USB_CONFIG_ATT_SELFPOWER), 250

/* Config 1: PTP (Still Image 06/01/01, 3 EPs) — total 39 bytes */
static const u8 cp_cfg1_ptp[] = {
	CP_CFG_DESC(39, 1, 1, STR_CONFIG_PTP),
	CP_INTF_DESC(0, 0, 3, 0x06, 0x01, 0x01, STR_CONFIG_PTP),
	CP_EP_DESC(0x81, USB_ENDPOINT_XFER_BULK, 512, 0),
	CP_EP_DESC(0x02, USB_ENDPOINT_XFER_BULK, 512, 0),
	CP_EP_DESC(0x83, USB_ENDPOINT_XFER_INT, 64, 10),
};

/* Config 2: Apple USB Multiplexor (FF/FE/02, 2 bulk EPs) — total 32 bytes */
static const u8 cp_cfg2_mux[] = {
	CP_CFG_DESC(32, 1, 2, STR_CONFIG_IPOD),
	CP_INTF_DESC(0, 0, 2, USB_CLASS_VENDOR_SPEC, 0xfe, 0x02, STR_CONFIG_IPOD),
	CP_EP_DESC(0x84, USB_ENDPOINT_XFER_BULK, 512, 0),
	CP_EP_DESC(0x05, USB_ENDPOINT_XFER_BULK, 512, 0),
};

/* Config 3: PTP + Apple USB Multiplexor — total 62 bytes */
static const u8 cp_cfg3_ptp_mux[] = {
	CP_CFG_DESC(62, 2, 3, STR_CONFIG_MUX),
	CP_INTF_DESC(0, 0, 3, 0x06, 0x01, 0x01, STR_CONFIG_PTP),
	CP_EP_DESC(0x81, USB_ENDPOINT_XFER_BULK, 512, 0),
	CP_EP_DESC(0x02, USB_ENDPOINT_XFER_BULK, 512, 0),
	CP_EP_DESC(0x83, USB_ENDPOINT_XFER_INT, 64, 10),
	CP_INTF_DESC(1, 0, 2, USB_CLASS_VENDOR_SPEC, 0xfe, 0x02, STR_CONFIG_MUX),
	CP_EP_DESC(0x84, USB_ENDPOINT_XFER_BULK, 512, 0),
	CP_EP_DESC(0x05, USB_ENDPOINT_XFER_BULK, 512, 0),
};

/* Config 4: PTP + Apple USB Multiplexor + Apple Mobile Device Ethernet (FF/FD/01) — total 71 bytes */
static const u8 cp_cfg4_ptp_mux_eth[] = {
	CP_CFG_DESC(71, 3, 4, STR_CONFIG_ETH),
	CP_INTF_DESC(0, 0, 3, 0x06, 0x01, 0x01, STR_CONFIG_PTP),
	CP_EP_DESC(0x81, USB_ENDPOINT_XFER_BULK, 512, 0),
	CP_EP_DESC(0x02, USB_ENDPOINT_XFER_BULK, 512, 0),
	CP_EP_DESC(0x83, USB_ENDPOINT_XFER_INT, 64, 10),
	CP_INTF_DESC(1, 0, 2, USB_CLASS_VENDOR_SPEC, 0xfe, 0x02, STR_CONFIG_MUX),
	CP_EP_DESC(0x84, USB_ENDPOINT_XFER_BULK, 512, 0),
	CP_EP_DESC(0x05, USB_ENDPOINT_XFER_BULK, 512, 0),
	CP_INTF_DESC(2, 0, 0, USB_CLASS_VENDOR_SPEC, 0xfd, 0x01, STR_CONFIG_ETH),
};

struct cp_cfg_entry {
	const u8 *data;
	u16 len;
};

static const struct cp_cfg_entry cp_configs[] = {
	{ cp_cfg1_ptp,         sizeof(cp_cfg1_ptp) },
	{ cp_cfg2_mux,         sizeof(cp_cfg2_mux) },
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
		cp->pending_vendor_out = false;
		return;
	}

	if (cp->pending_vendor_out) {
		u8 *d = req->buf;
		char hex[96];
		int pos = 0;
		unsigned int i;
		unsigned int n = min_t(unsigned int, req->actual, 24U);

		hex[0] = '\0';
		for (i = 0; i < n && pos + 3 < sizeof(hex); i++)
			pos += scnprintf(hex + pos, sizeof(hex) - pos, "%02x", d[i]);

		cp_emit_event(cp,
			      "{\"event\":\"vendor_out_data\",\"bRequest\":\"0x%02x\",\"actual\":%u,\"hex\":\"%s\"}\n",
			      cp->last_vendor_req, req->actual, hex);
		cp->pending_vendor_out = false;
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
	cp->pending_vendor_out = false;

	if ((type & USB_TYPE_MASK) == USB_TYPE_STANDARD) {
		switch (b_req) {
		case USB_REQ_GET_DESCRIPTOR: {
			u8 desc_type = w_value >> 8;
			u8 desc_idx = w_value & 0xff;

			if (type != (USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE))
				break;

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
			if (type != (USB_DIR_OUT | USB_TYPE_STANDARD | USB_RECIP_DEVICE))
				break;
			cp->config = w_value & 0xff;
			cp_emit_event(cp, "{\"event\":\"set_config\",\"config\":%u}\n", cp->config);
			ret = 0;
			break;
		case USB_REQ_GET_CONFIGURATION:
			if (type != (USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE))
				break;
			buf[0] = cp->config;
			ret = 1;
			break;
		case USB_REQ_SET_INTERFACE:
			cp_emit_event(cp, "{\"event\":\"set_interface\",\"intf\":%u,\"alt\":%u}\n",
				      w_index, w_value);
			ret = 0;
			break;
		case USB_REQ_GET_INTERFACE:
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
					cp->pending_vendor_out = true;
					cp->last_vendor_req = b_req;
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
		} else {
			/* Log any other vendor request (e.g., 0x52, etc.) */
			if (!(type & USB_DIR_IN) && w_length > 0) {
				cp->pending_vendor_out = true;
				cp->last_vendor_req = b_req;
				ret = min_t(u16, w_length, EP0_BUF_SIZE);
			} else {
				ret = -EOPNOTSUPP;
			}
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
	cp->config = 0;
	cp_emit_event(cp, "{\"event\":\"disconnect\"}\n");
}

static void cp_reset(struct usb_gadget *gadget)
{
	struct cp_dev *cp = g_cp;

	if (!cp)
		return;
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

static int cp_bind(struct usb_gadget *gadget, struct usb_gadget_driver *driver)
{
	struct cp_dev *cp = g_cp;
	u8 ncfg = (single_config_idx >= 0 && single_config_idx < ARRAY_SIZE(cp_configs))
		  ? 1 : ARRAY_SIZE(cp_configs);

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

	cp_device_desc.idVendor = cpu_to_le16(vid);
	cp_device_desc.idProduct = cpu_to_le16(pid);
	cp_device_desc.bcdDevice = cpu_to_le16(bcd_device);
	cp_device_desc.bNumConfigurations = ncfg;
	cp_qual_desc.bNumConfigurations = ncfg;
	cp->bound = true;

	cp_emit_event(cp,
		      "{\"event\":\"bound\",\"udc\":\"%s\",\"vid\":\"0x%04x\",\"pid\":\"0x%04x\",\"ncfg\":%u,\"ack_51\":%d,\"reply_53\":%d}\n",
		      gadget->name, vid, pid, ncfg, ack_51, reply_53_byte);
	return 0;
}

static void cp_unbind(struct usb_gadget *gadget)
{
	struct cp_dev *cp = g_cp;

	if (!cp)
		return;
	cp->bound = false;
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
	.function   = DRIVER_NAME,
	.max_speed  = USB_SPEED_HIGH,
	.bind       = cp_bind,
	.unbind     = cp_unbind,
	.setup      = cp_setup,
	.disconnect = cp_disconnect,
	.reset      = cp_reset,
	.suspend    = cp_suspend,
	.resume     = cp_resume,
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

	pr_info(DRIVER_NAME ": loaded (udc=%s vid=0x%04x pid=0x%04x ack_51=%d reply_53=%d)\n",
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
MODULE_DESCRIPTION("Multi-config iPhone USB Gadget driver for wired CarPlay M1/M2 EP0 capture");
MODULE_LICENSE("GPL");
