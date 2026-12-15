/*
 * QEMU OpenTitan In-Process USB Host Server (for libusb-1.0 shim)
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

#ifndef HW_OPENTITAN_OT_USB_HOST_H
#define HW_OPENTITAN_OT_USB_HOST_H

#include "qapi/error.h"

#define OT_USBDEV_N_ENDPOINTS       12u
#define OT_USBDEV_MAX_PACKET_SIZE   64u
#define OT_USBDEV_SETUP_PACKET_SIZE 8u
#define OT_USBDEV_EP_DIR_IN         0x80u
#define OT_USBDEV_EP_NUM_MASK       0x7fu

/*
 * USB server (UDCX) protocol shared between ot_usbdev and ot_usb_host.
 * The protocol is documented in docs/opentitan/ot_usbdev.md.
 */
typedef enum {
    OT_USBDEV_SERVER_CMD_INVALID,
    OT_USBDEV_SERVER_CMD_HELLO,
    OT_USBDEV_SERVER_CMD_VBUS_ON,
    OT_USBDEV_SERVER_CMD_VBUS_OFF,
    OT_USBDEV_SERVER_CMD_CONNECT,
    OT_USBDEV_SERVER_CMD_DISCONNECT,
    OT_USBDEV_SERVER_CMD_RESET,
    OT_USBDEV_SERVER_CMD_RESUME,
    OT_USBDEV_SERVER_CMD_SUSPEND,
    OT_USBDEV_SERVER_CMD_SETUP,
    OT_USBDEV_SERVER_CMD_TRANSFER,
    OT_USBDEV_SERVER_CMD_COMPLETE,
    OT_USBDEV_SERVER_CMD_CANCEL,
} OtUsbdevServerCmd;

typedef struct {
    uint8_t address;
    uint8_t endpoint;
    uint8_t reserved[2];
    uint8_t setup[OT_USBDEV_SETUP_PACKET_SIZE];
} OtUsbdevServerSetupPkt;

static_assert(sizeof(OtUsbdevServerSetupPkt) == 12u,
              "Setup packet has the wrong size");

typedef enum {
    OT_USBDEV_SERVER_FLAG_ZLP = 1u << 0u,
} OtUsbdevServerTransferFlags;

typedef struct {
    uint8_t address;
    uint8_t endpoint;
    uint16_t packet_size;
    uint8_t flags;
    uint8_t reserved[3];
    uint32_t transfer_size;
} OtUsbdevServerTransferPkt;

static_assert(sizeof(OtUsbdevServerTransferPkt) == 12u,
              "Transfer packet has the wrong size");

typedef enum {
    OT_USBDEV_SERVER_STATUS_SUCCESS,
    OT_USBDEV_SERVER_STATUS_STALLED,
    OT_USBDEV_SERVER_STATUS_CANCELLED,
    OT_USBDEV_SERVER_STATUS_ERROR,
    /* Internal to in-process ot_usb_host; PTY clients receive STATUS_ERROR. */
    OT_USBDEV_SERVER_STATUS_OVERFLOW,
} OtUsbdevServerTransferStatus;

typedef struct {
    uint32_t xfer_id;
} OtUsbdevServerCancelPkt;

static_assert(sizeof(OtUsbdevServerCancelPkt) == 4u,
              "Cancel packet has the wrong size");

typedef struct {
    uint8_t status;
    uint8_t reserved[3];
    uint32_t transfer_size;
} OtUsbdevServerCompletePkt;

static_assert(sizeof(OtUsbdevServerCompletePkt) == 8u,
              "Complete packet has the wrong size");

typedef struct OtUsbHostState OtUsbHostState;

typedef void (*OtUsbHostInjectFn)(void *opaque, uint32_t cmd, uint32_t id,
                                  const uint8_t *data0, size_t size0,
                                  const uint8_t *data1, size_t size1);

#ifdef CONFIG_POSIX
OtUsbHostState *ot_usb_host_create(const char *sock_path,
                                   OtUsbHostInjectFn inject_fn, void *opaque,
                                   Error **errp);

void ot_usb_host_destroy(OtUsbHostState *h);

void ot_usb_host_on_device_event(OtUsbHostState *h, uint32_t cmd, uint32_t id,
                                 const uint8_t *data0, size_t size0,
                                 const uint8_t *data1, size_t size1);
#else
static inline OtUsbHostState *
ot_usb_host_create(const char *sock_path, OtUsbHostInjectFn inject_fn,
                   void *opaque, Error **errp)
{
    (void)sock_path;
    (void)inject_fn;
    (void)opaque;
    error_setg(errp, "ot-usb-host: libusb-sock requires a POSIX host");
    return NULL;
}

static inline void ot_usb_host_destroy(OtUsbHostState *h)
{
    (void)h;
}

static inline void ot_usb_host_on_device_event(
    OtUsbHostState *h, uint32_t cmd, uint32_t id, const uint8_t *data0,
    size_t size0, const uint8_t *data1, size_t size1)
{
    (void)h;
    (void)cmd;
    (void)id;
    (void)data0;
    (void)size0;
    (void)data1;
    (void)size1;
}
#endif /* CONFIG_POSIX */

#endif /* HW_OPENTITAN_OT_USB_HOST_H */
