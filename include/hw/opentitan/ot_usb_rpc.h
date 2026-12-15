/*
 * OpenTitan QEMU USB Host <-> libusb-1.0 Shim RPC Protocol
 *
 * Copyright (c) 2026 lowRISC contributors.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#ifndef HW_OPENTITAN_OT_USB_RPC_H
#define HW_OPENTITAN_OT_USB_RPC_H

#include <stdint.h>

/*
 * Wire protocol between QEMU's in-process ot_usb_host and libot_libusb_shim:
 * each message is a 12-byte little-endian OtUsbRpcHdr followed by payload_len
 * bytes:
 *  - GET_DEVICE_INFO / DEVICE_INFO_REPLY:
 *      reply flags=1 (connected) or 0, ep=dev_addr, reserved=bus; payload is
 *      le16 dev_desc_len, dev_desc, le16 cfg_desc_len, cfg_desc, u8 active_cfg.
 *  - CONTROL_TRANSFER / CONTROL_REPLY:
 *      request flags=OT_USB_RPC_FLAG_HUB for virtual root hub; payload is
 *      8-byte SETUP packet + optional OUT data. Reply flags=status; payload is
 *      IN data (if any).
 *  - SUBMIT_TRANSFER / TRANSFER_COMPLETE:
 *      request ep=endpoint address, flags=OT_USB_RPC_FLAG_ZLP (OUT ZLP);
 *      payload is le32 length (IN) or OUT data bytes. Reply flags=status;
 *      payload is IN data bytes (IN) or le32 transferred length (OUT).
 *  - CANCEL_TRANSFER: id=original RPC id, empty payload.
 *  - RESET_DEVICE / RESET_REPLY: empty payload, reply flags=status.
 */
enum {
    OT_USB_RPC_OP_GET_DEVICE_INFO = 1,
    OT_USB_RPC_OP_CONTROL_TRANSFER = 2,
    OT_USB_RPC_OP_SUBMIT_TRANSFER = 3,
    OT_USB_RPC_OP_CANCEL_TRANSFER = 4,
    OT_USB_RPC_OP_RESET_DEVICE = 5,

    OT_USB_RPC_OP_DEVICE_INFO_REPLY = 0x81,
    OT_USB_RPC_OP_CONTROL_REPLY = 0x82,
    OT_USB_RPC_OP_TRANSFER_COMPLETE = 0x83,
    OT_USB_RPC_OP_RESET_REPLY = 0x85,

    OT_USB_RPC_STATUS_COMPLETED = 0,
    OT_USB_RPC_STATUS_STALL = 1,
    OT_USB_RPC_STATUS_CANCELLED = 2,
    OT_USB_RPC_STATUS_OVERFLOW = 3,
    OT_USB_RPC_STATUS_NO_DEVICE = 4,
    OT_USB_RPC_STATUS_ERROR = 5,

    OT_USB_RPC_FLAG_HUB = 1u << 0u,
    OT_USB_RPC_FLAG_ZLP = 1u << 1u,

    OT_USB_RPC_MAX_PAYLOAD = 1024u * 1024u,
};

typedef struct __attribute__((packed)) {
    uint8_t op;
    uint8_t flags;
    uint8_t ep;
    uint8_t reserved;
    uint32_t id;
    uint32_t payload_len;
} OtUsbRpcHdr;

_Static_assert(sizeof(OtUsbRpcHdr) == 12u, "OtUsbRpcHdr size mismatch");

/* Virtual root hub descriptors (VID 0x1d6b / PID 0x0002, 1-port USB 2.0 hub) */
#define OT_USB_HUB_DEV_DESC_INIT \
    { \
        18,   0x01, 0x00, 0x02, 0x09, 0x00, 0x00, 64, 0x6b, \
        0x1d, 0x02, 0x00, 0x00, 0x01, 0,    0,    0,  1, \
    }

#define OT_USB_HUB_CFG_DESC_INIT \
    { \
        /* Configuration descriptor */ \
        9,    0x02, 25,   0,    1, 1,    0, \
        0xe0, 0, /* Hub interface descriptor */ \
        9,    0x04, 0,    0,    1, 0x09, 0x00, \
        0x00, 0, /* Interrupt IN endpoint */ \
        7,    0x05, 0x81, 0x03, 1, 0,    0xff, \
    }

#define OT_USB_HUB_CLS_DESC_INIT \
    { \
        9, 0x29, 1, 0x00, 0x00, 0x01, 0x00, 0x00, 0xff, \
    }

#endif /* HW_OPENTITAN_OT_USB_RPC_H */
