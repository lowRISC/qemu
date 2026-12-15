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

#include "qemu/osdep.h"
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include "qemu/bswap.h"
#include "qemu/main-loop.h"
#include "qemu/notify.h"
#include "qemu/queue.h"
#include "qemu/sockets.h"
#include "qemu/timer.h"
#include "hw/opentitan/ot_common.h"
#include "hw/opentitan/ot_usb_rpc.h"
#include "ot_usb_host.h"
#include "system/system.h"

#define OT_USB_HOST_DEV_ADDR          42u
#define OT_USB_HOST_MAX_CLIENT_TX_BUF (4u * 1024u * 1024u)
#define OT_USB_HOST_MAX_PENDING_CTRLS 64u
#define OT_USB_HOST_MAX_PENDING_XFRS  256u
#define OT_USB_HOST_ENUM_STEP_MS      500
#define OT_USB_HOST_MAX_ENUM_RETRIES  5u

/* USB 2.0 Hub port status bits */
#define HUB_PORT_STAT_CONNECTION (1u << 0u)
#define HUB_PORT_STAT_ENABLE     (1u << 1u)
#define HUB_PORT_STAT_SUSPEND    (1u << 2u)
#define HUB_PORT_STAT_RESET      (1u << 4u)
#define HUB_PORT_STAT_POWER      (1u << 8u)

/* USB 2.0 Hub port change bits */
#define HUB_PORT_CHG_CONNECTION (1u << 0u)
#define HUB_PORT_CHG_SUSPEND    (1u << 2u)
#define HUB_PORT_CHG_RESET      (1u << 4u)

/* Hub port feature selectors */
#define HUB_FEAT_PORT_SUSPEND        2u
#define HUB_FEAT_PORT_RESET          4u
#define HUB_FEAT_PORT_POWER          8u
#define HUB_FEAT_C_PORT_CONNECTION   16u
#define HUB_FEAT_C_PORT_ENABLE       17u
#define HUB_FEAT_C_PORT_SUSPEND      18u
#define HUB_FEAT_C_PORT_OVER_CURRENT 19u
#define HUB_FEAT_C_PORT_RESET        20u

typedef enum {
    ENUM_IDLE = 0,
    ENUM_ATTACH_DEBOUNCE,
    ENUM_WAIT_RESET,
    ENUM_RETRY_WAIT,
    ENUM_GET_DEV_DESC_8_DATA,
    ENUM_GET_DEV_DESC_8_STATUS,
    ENUM_SET_ADDR_STATUS,
    ENUM_WAIT_SET_ADDR,
    ENUM_GET_DEV_DESC_18_DATA,
    ENUM_GET_DEV_DESC_18_STATUS,
    ENUM_GET_CFG_DESC_9_DATA,
    ENUM_GET_CFG_DESC_9_STATUS,
    ENUM_GET_CFG_DESC_FULL_DATA,
    ENUM_GET_CFG_DESC_FULL_STATUS,
    ENUM_SET_CFG_STATUS,
    ENUM_DONE,
} EnumState;

typedef struct OtUsbClient OtUsbClient;

typedef struct OtUsbPendingCtrl {
    QTAILQ_ENTRY(OtUsbPendingCtrl) entry;
    OtUsbClient *client;
    uint32_t rpc_id;
    uint8_t setup[8];
    uint8_t bm_req_type;
    uint8_t b_req;
    uint16_t w_value;
    uint16_t w_index;
    uint16_t w_length;
    uint8_t *out_data;
    bool in_data_stage;
    bool cancelled;
    uint32_t pkt_id;
    uint8_t *in_buf;
    size_t in_len;
} OtUsbPendingCtrl;

typedef struct OtUsbPendingXfr {
    QTAILQ_ENTRY(OtUsbPendingXfr) entry;
    OtUsbClient *client;
    uint32_t rpc_id;
    uint32_t pkt_id;
    uint8_t ep;
    bool zlp;
    bool injected;
    uint32_t xfer_len;
    uint8_t *out_data;
} OtUsbPendingXfr;

struct OtUsbClient {
    QLIST_ENTRY(OtUsbClient) entry;
    OtUsbHostState *host;
    int fd;
    bool dead;
    bool write_watched;
    uint8_t *rx_buf;
    size_t rx_len;
    size_t rx_cap;
    uint8_t *tx_buf;
    size_t tx_off;
    size_t tx_len;
    size_t tx_cap;
};

struct OtUsbHostState {
    char *sock_path;
    int listen_fd;
    OtUsbHostInjectFn inject_fn;
    void *inject_opaque;
    Notifier exit_notifier;

    uint32_t next_pkt_id;
    EnumState enum_state;
    uint32_t enum_pkt_id;
    uint8_t enum_retries;
    bool device_connected;
    QEMUTimer enum_timer;

    bool enumerated;
    uint8_t dev_addr;
    uint8_t ep0_mps;
    uint8_t active_cfg_val;
    uint16_t ep_mps_in[OT_USBDEV_N_ENDPOINTS];
    uint16_t ep_mps_out[OT_USBDEV_N_ENDPOINTS];
    uint8_t dev_desc[18];
    uint8_t *cfg_desc;
    uint16_t cfg_desc_len;
    uint16_t hub_port_status;
    uint16_t hub_port_change;
    bool hub_reset_pending;

    QLIST_HEAD(, OtUsbClient) clients;
    QEMUBH *reap_bh;
    OtUsbPendingCtrl *active_ctrl;
    QTAILQ_HEAD(, OtUsbPendingCtrl) pending_ctrls;
    uint32_t pending_ctrl_count;
    QTAILQ_HEAD(, OtUsbPendingXfr) pending_xfrs;
    uint32_t pending_xfr_count;
    OtUsbClient *reset_client;
    uint32_t reset_rpc_id;
};

static void client_close(OtUsbClient *c);
static void client_read_cb(void *opaque);
static void client_write_cb(void *opaque);
static void start_next_ctrl(OtUsbHostState *h);

static bool is_wouldblock(int err)
{
#if EWOULDBLOCK != EAGAIN
    return err == EAGAIN || err == EWOULDBLOCK;
#else
    return err == EAGAIN;
#endif
}

static uint32_t alloc_pkt_id(OtUsbHostState *h)
{
    uint32_t id = h->next_pkt_id++;
    if (id == 0u) {
        id = h->next_pkt_id++;
    }
    return id;
}

static uint8_t udcx_status_to_rpc(uint8_t st)
{
    switch (st) {
    case OT_USBDEV_SERVER_STATUS_SUCCESS:
        return OT_USB_RPC_STATUS_COMPLETED;
    case OT_USBDEV_SERVER_STATUS_STALLED:
        return OT_USB_RPC_STATUS_STALL;
    case OT_USBDEV_SERVER_STATUS_CANCELLED:
        return OT_USB_RPC_STATUS_CANCELLED;
    case OT_USBDEV_SERVER_STATUS_OVERFLOW:
        return OT_USB_RPC_STATUS_OVERFLOW;
    case OT_USBDEV_SERVER_STATUS_ERROR:
    default:
        return OT_USB_RPC_STATUS_ERROR;
    }
}

static void client_update_fd_handlers(OtUsbClient *c)
{
    if (c->fd < 0 || c->dead) {
        return;
    }
    bool want_write = c->tx_off < c->tx_len;
    if (want_write == c->write_watched) {
        return;
    }
    c->write_watched = want_write;
    qemu_set_fd_handler(c->fd, client_read_cb,
                        want_write ? client_write_cb : NULL, c);
}

static void client_reap_bh(void *opaque)
{
    OtUsbHostState *h = opaque;
    OtUsbClient *c;
    OtUsbClient *c_next;
    QLIST_FOREACH_SAFE(c, &h->clients, entry, c_next) {
        if (c->dead) {
            client_close(c);
        }
    }
}

static void client_mark_dead(OtUsbClient *c)
{
    if (c->dead) {
        return;
    }
    c->dead = true;
    c->write_watched = false;
    if (c->fd >= 0) {
        qemu_set_fd_handler(c->fd, NULL, NULL, NULL);
    }
    if (c->host->reap_bh) {
        qemu_bh_schedule(c->host->reap_bh);
    }
}

static void client_flush_tx(OtUsbClient *c)
{
    while (c->tx_off < c->tx_len && !c->dead && c->fd >= 0) {
        ssize_t n =
            send(c->fd, c->tx_buf + c->tx_off, c->tx_len - c->tx_off, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (is_wouldblock(errno)) {
                break;
            }
            client_mark_dead(c);
            return;
        }
        if (n == 0) {
            client_mark_dead(c);
            return;
        }
        c->tx_off += (size_t)n;
    }
    if (!c->dead) {
        if (c->tx_off == c->tx_len) {
            c->tx_off = 0;
            c->tx_len = 0;
        } else if (c->tx_off > 4096u && c->tx_off >= c->tx_len / 2u) {
            size_t rem = c->tx_len - c->tx_off;
            memmove(c->tx_buf, c->tx_buf + c->tx_off, rem);
            c->tx_off = 0;
            c->tx_len = rem;
        }
        client_update_fd_handlers(c);
    }
}

static void client_write_cb(void *opaque)
{
    OtUsbClient *c = opaque;
    client_flush_tx(c);
}

static void client_send_rpc(OtUsbClient *c, uint8_t op, uint8_t flags,
                            uint8_t ep, uint8_t reserved, uint32_t id,
                            const void *payload, uint32_t payload_len)
{
    if (!c || c->fd < 0 || c->dead) {
        return;
    }
    g_assert(payload_len == 0u || payload != NULL);
    OtUsbRpcHdr hdr = {
        .op = op,
        .flags = flags,
        .ep = ep,
        .reserved = reserved,
        .id = id,
        .payload_len = payload_len,
    };

    size_t frame_len = sizeof(hdr) + payload_len;
    size_t queued = c->tx_len - c->tx_off;
    if (queued + frame_len > OT_USB_HOST_MAX_CLIENT_TX_BUF) {
        client_mark_dead(c);
        return;
    }
    if (c->tx_len + frame_len > c->tx_cap) {
        if (c->tx_off > 0) {
            memmove(c->tx_buf, c->tx_buf + c->tx_off, queued);
            c->tx_off = 0;
            c->tx_len = queued;
        }
        if (c->tx_len + frame_len > c->tx_cap) {
            size_t new_cap = MAX(c->tx_cap * 2u, c->tx_len + frame_len);
            c->tx_buf = g_realloc(c->tx_buf, new_cap);
            c->tx_cap = new_cap;
        }
    }
    memcpy(c->tx_buf + c->tx_len, &hdr, sizeof(hdr));
    c->tx_len += sizeof(hdr);
    if (payload_len > 0) {
        memcpy(c->tx_buf + c->tx_len, payload, payload_len);
        c->tx_len += payload_len;
    }
    client_flush_tx(c);
}

static void host_inject_cancel(OtUsbHostState *h, uint32_t xfer_id)
{
    if (!h->inject_fn || xfer_id == 0u) {
        return;
    }
    OtUsbdevServerCancelPkt cp = {
        .xfer_id = xfer_id,
    };
    h->inject_fn(h->inject_opaque, OT_USBDEV_SERVER_CMD_CANCEL, alloc_pkt_id(h),
                 (const uint8_t *)&cp, sizeof(cp), NULL, 0);
}

static void host_inject_setup(OtUsbHostState *h, uint8_t addr,
                              const uint8_t setup[8])
{
    OtUsbdevServerSetupPkt sp;
    memset(&sp, 0, sizeof(sp));
    sp.address = addr;
    sp.endpoint = 0;
    memcpy(sp.setup, setup, OT_USBDEV_SETUP_PACKET_SIZE);
    h->inject_fn(h->inject_opaque, OT_USBDEV_SERVER_CMD_SETUP, alloc_pkt_id(h),
                 (const uint8_t *)&sp, sizeof(sp), NULL, 0);
}

static void host_inject_transfer_with_id(
    OtUsbHostState *h, uint32_t id, uint8_t addr, uint8_t ep, uint16_t mps,
    uint8_t flags, const uint8_t *out_data, uint32_t len)
{
    OtUsbdevServerTransferPkt tp;
    memset(&tp, 0, sizeof(tp));
    tp.address = addr;
    tp.endpoint = ep;
    tp.packet_size = mps;
    tp.flags = flags;
    tp.transfer_size = len;

    h->inject_fn(h->inject_opaque, OT_USBDEV_SERVER_CMD_TRANSFER, id,
                 (const uint8_t *)&tp, sizeof(tp),
                 (out_data && len > 0) ? out_data : NULL,
                 (out_data && len > 0) ? len : 0);
}

static void inject_pending_xfr(OtUsbHostState *h, OtUsbPendingXfr *px,
                               const uint8_t *direct_out)
{
    bool is_in = (px->ep & OT_USBDEV_EP_DIR_IN) != 0u;
    uint8_t ep_num = px->ep & 0x0fu;
    uint16_t mps = is_in ? h->ep_mps_in[ep_num] : h->ep_mps_out[ep_num];
    uint8_t flags = (!is_in && px->zlp) ? OT_USBDEV_SERVER_FLAG_ZLP : 0u;
    uint32_t pkt_id = alloc_pkt_id(h);
    uint32_t xfer_len = px->xfer_len;
    uint8_t *owned_out = px->out_data;
    const uint8_t *out_data = direct_out ? direct_out : owned_out;
    px->out_data = NULL;
    px->pkt_id = pkt_id;
    px->injected = true;
    host_inject_transfer_with_id(h, pkt_id, h->dev_addr, px->ep, mps, flags,
                                 is_in ? NULL : out_data, xfer_len);
    g_free(owned_out);
}

static void maybe_inject_next_xfr(OtUsbHostState *h, uint8_t ep)
{
    if (!h->enumerated) {
        return;
    }
    OtUsbPendingXfr *head = NULL;
    OtUsbPendingXfr *px;
    QTAILQ_FOREACH(px, &h->pending_xfrs, entry) {
        if (px->ep == ep) {
            if (px->injected) {
                return;
            }
            if (!head) {
                head = px;
            }
        }
    }
    if (!head) {
        return;
    }
    inject_pending_xfr(h, head, NULL);
}

static uint16_t clamp_ep_mps(uint16_t raw_mps)
{
    uint16_t mps = (uint16_t)((unsigned)raw_mps & 0x07ffu);
    if (mps > OT_USBDEV_MAX_PACKET_SIZE) {
        mps = OT_USBDEV_MAX_PACKET_SIZE;
    }
    return mps;
}

static void parse_endpoint_mps(OtUsbHostState *h, const uint8_t *cfg,
                               size_t len)
{
    for (unsigned i = 0; i < OT_USBDEV_N_ENDPOINTS; i++) {
        h->ep_mps_in[i] = OT_USBDEV_MAX_PACKET_SIZE;
        h->ep_mps_out[i] = OT_USBDEV_MAX_PACKET_SIZE;
    }
    uint8_t cur_alt = 0;
    size_t off = 0;
    while (off + 2 <= len) {
        uint8_t blen = cfg[off];
        uint8_t btype = cfg[off + 1];
        if (blen < 2 || off + blen > len) {
            break;
        }
        if (btype == 4u && blen >= 9) { /* USB_DT_INTERFACE */
            cur_alt = cfg[off + 3];
        } else if (btype == 5u && blen >= 7 && cur_alt == 0u) {
            /* USB_DT_ENDPOINT */
            uint8_t addr = cfg[off + 2];
            uint8_t ep_num = addr & 0x0fu;
            uint16_t mps = clamp_ep_mps((uint16_t)lduw_le_p(cfg + off + 4));
            if (ep_num < OT_USBDEV_N_ENDPOINTS && mps > 0u) {
                if (addr & OT_USBDEV_EP_DIR_IN) {
                    h->ep_mps_in[ep_num] = mps;
                } else {
                    h->ep_mps_out[ep_num] = mps;
                }
            }
        }
        off += blen;
    }
}

static void apply_alt_setting_mps(OtUsbHostState *h, uint8_t intf_num,
                                  uint8_t alt_num)
{
    if (!h->cfg_desc || h->cfg_desc_len < 9u) {
        return;
    }
    bool match = false;
    size_t off = 0;
    while (off + 2 <= h->cfg_desc_len) {
        uint8_t blen = h->cfg_desc[off];
        uint8_t btype = h->cfg_desc[off + 1];
        if (blen < 2 || off + blen > h->cfg_desc_len) {
            break;
        }
        if (btype == 4u && blen >= 9) { /* USB_DT_INTERFACE */
            match = (h->cfg_desc[off + 2] == intf_num &&
                     h->cfg_desc[off + 3] == alt_num);
        } else if (btype == 5u && blen >= 7 && match) {
            uint8_t addr = h->cfg_desc[off + 2];
            uint8_t ep_num = addr & 0x0fu;
            uint16_t mps =
                clamp_ep_mps((uint16_t)lduw_le_p(h->cfg_desc + off + 4));
            if (ep_num < OT_USBDEV_N_ENDPOINTS && mps > 0u) {
                if (addr & OT_USBDEV_EP_DIR_IN) {
                    h->ep_mps_in[ep_num] = mps;
                } else {
                    h->ep_mps_out[ep_num] = mps;
                }
            }
        }
        off += blen;
    }
}

static void reply_reset_client(OtUsbHostState *h, uint8_t status)
{
    if (!h->reset_client) {
        return;
    }
    OtUsbClient *rc = h->reset_client;
    uint32_t rid = h->reset_rpc_id;
    h->reset_client = NULL;
    client_send_rpc(rc, OT_USB_RPC_OP_RESET_REPLY, status, 0, 0, rid, NULL, 0);
}

static void arm_enum_step_timer(OtUsbHostState *h)
{
    timer_mod(&h->enum_timer,
              qemu_clock_get_ms(OT_VIRTUAL_CLOCK) + OT_USB_HOST_ENUM_STEP_MS);
}

static void start_enum_get_desc(OtUsbHostState *h, uint8_t addr, uint16_t wval,
                                uint16_t wlen, EnumState next_state)
{
    uint8_t setup[8] = {
        0x80, 0x06, (uint8_t)(wval & 0xffu), (uint8_t)(wval >> 8u),
        0,    0,    (uint8_t)(wlen & 0xffu), (uint8_t)(wlen >> 8u),
    };
    h->enum_state = next_state;
    arm_enum_step_timer(h);
    host_inject_setup(h, addr, setup);
    h->enum_pkt_id = alloc_pkt_id(h);
    host_inject_transfer_with_id(h, h->enum_pkt_id, addr, 0x80, h->ep0_mps, 0,
                                 NULL, wlen);
}

static void enum_start(OtUsbHostState *h)
{
    timer_del(&h->enum_timer);
    h->enumerated = false;
    h->dev_addr = 0;
    h->ep0_mps = 8;
    h->active_cfg_val = 0;
    h->enum_state = ENUM_WAIT_RESET;
    h->enum_pkt_id = 0;
    timer_mod(&h->enum_timer, qemu_clock_get_ms(OT_VIRTUAL_CLOCK) + 20);
    h->inject_fn(h->inject_opaque, OT_USBDEV_SERVER_CMD_RESET, alloc_pkt_id(h),
                 NULL, 0, NULL, 0);
}

static void enum_retry_or_fail(OtUsbHostState *h)
{
    if (h->device_connected && h->enum_retries < OT_USB_HOST_MAX_ENUM_RETRIES) {
        h->enum_retries++;
        h->enum_state = ENUM_RETRY_WAIT;
        h->enum_pkt_id = 0;
        timer_mod(&h->enum_timer, qemu_clock_get_ms(OT_VIRTUAL_CLOCK) + 50);
        return;
    }
    timer_del(&h->enum_timer);
    h->enum_state = ENUM_IDLE;
    h->enum_pkt_id = 0;
    if (h->hub_reset_pending) {
        h->hub_port_change |= HUB_PORT_CHG_RESET;
        h->hub_reset_pending = false;
    }
    h->hub_port_status &= (uint16_t)~HUB_PORT_STAT_RESET;
    reply_reset_client(h, OT_USB_RPC_STATUS_ERROR);
}

static void enum_timer_cb(void *opaque)
{
    OtUsbHostState *h = opaque;
    if (h->enum_state == ENUM_IDLE) {
        if (h->hub_reset_pending) {
            h->hub_port_change |= HUB_PORT_CHG_RESET;
            h->hub_reset_pending = false;
        }
        h->hub_port_status &= (uint16_t)~HUB_PORT_STAT_RESET;
        return;
    }
    if (h->enum_state == ENUM_ATTACH_DEBOUNCE ||
        h->enum_state == ENUM_RETRY_WAIT) {
        if (h->device_connected) {
            enum_start(h);
        } else {
            h->enum_state = ENUM_IDLE;
        }
        return;
    }
    if (h->enum_state == ENUM_WAIT_RESET) {
        start_enum_get_desc(h, 0, 0x0100, 8, ENUM_GET_DEV_DESC_8_DATA);
        return;
    }
    if (h->enum_state == ENUM_WAIT_SET_ADDR) {
        h->dev_addr = OT_USB_HOST_DEV_ADDR;
        start_enum_get_desc(h, h->dev_addr, 0x0100, 18,
                            ENUM_GET_DEV_DESC_18_DATA);
        return;
    }
    if (h->enum_state != ENUM_DONE) {
        /* Step timed out (e.g. SETUP was dropped while RX FIFO was busy) */
        uint32_t stale_id = h->enum_pkt_id;
        h->enum_pkt_id = 0;
        if (stale_id != 0u) {
            host_inject_cancel(h, stale_id);
        }
        enum_retry_or_fail(h);
    }
}

static void enum_handle_complete(OtUsbHostState *h, uint8_t status,
                                 const uint8_t *payload, size_t payload_len)
{
    timer_del(&h->enum_timer);
    h->enum_pkt_id = 0;

    if (status != OT_USBDEV_SERVER_STATUS_SUCCESS) {
        enum_retry_or_fail(h);
        return;
    }

    switch (h->enum_state) {
    case ENUM_GET_DEV_DESC_8_DATA: {
        if (!payload || payload_len < 8) {
            enum_retry_or_fail(h);
            return;
        }
        uint8_t mps0 = payload[7];
        if (mps0 == 0u || mps0 > OT_USBDEV_MAX_PACKET_SIZE) {
            mps0 = OT_USBDEV_MAX_PACKET_SIZE;
        }
        h->ep0_mps = mps0;
        h->enum_state = ENUM_GET_DEV_DESC_8_STATUS;
        h->enum_pkt_id = alloc_pkt_id(h);
        arm_enum_step_timer(h);
        host_inject_transfer_with_id(h, h->enum_pkt_id, 0, 0x00, h->ep0_mps, 0,
                                     NULL, 0);
        break;
    }
    case ENUM_GET_DEV_DESC_8_STATUS: {
        uint8_t setup[8] = { 0x00, 0x05, OT_USB_HOST_DEV_ADDR, 0, 0, 0, 0, 0 };
        h->enum_state = ENUM_SET_ADDR_STATUS;
        arm_enum_step_timer(h);
        host_inject_setup(h, 0, setup);
        h->enum_pkt_id = alloc_pkt_id(h);
        host_inject_transfer_with_id(h, h->enum_pkt_id, 0, 0x80, h->ep0_mps, 0,
                                     NULL, 0);
        break;
    }
    case ENUM_SET_ADDR_STATUS:
        h->enum_state = ENUM_WAIT_SET_ADDR;
        timer_mod(&h->enum_timer, qemu_clock_get_ms(OT_VIRTUAL_CLOCK) + 10);
        break;
    case ENUM_GET_DEV_DESC_18_DATA:
        if (!payload || payload_len < 18) {
            enum_retry_or_fail(h);
            return;
        }
        memcpy(h->dev_desc, payload, 18);
        h->enum_state = ENUM_GET_DEV_DESC_18_STATUS;
        h->enum_pkt_id = alloc_pkt_id(h);
        arm_enum_step_timer(h);
        host_inject_transfer_with_id(h, h->enum_pkt_id, h->dev_addr, 0x00,
                                     h->ep0_mps, 0, NULL, 0);
        break;
    case ENUM_GET_DEV_DESC_18_STATUS:
        start_enum_get_desc(h, h->dev_addr, 0x0200, 9,
                            ENUM_GET_CFG_DESC_9_DATA);
        break;
    case ENUM_GET_CFG_DESC_9_DATA: {
        if (!payload || payload_len < 9) {
            enum_retry_or_fail(h);
            return;
        }
        uint16_t tot_len = (uint16_t)lduw_le_p(payload + 2);
        if (tot_len < 9u) {
            enum_retry_or_fail(h);
            return;
        }
        g_free(h->cfg_desc);
        h->cfg_desc = NULL;
        h->cfg_desc_len = tot_len;
        h->enum_state = ENUM_GET_CFG_DESC_9_STATUS;
        h->enum_pkt_id = alloc_pkt_id(h);
        arm_enum_step_timer(h);
        host_inject_transfer_with_id(h, h->enum_pkt_id, h->dev_addr, 0x00,
                                     h->ep0_mps, 0, NULL, 0);
        break;
    }
    case ENUM_GET_CFG_DESC_9_STATUS:
        start_enum_get_desc(h, h->dev_addr, 0x0200, h->cfg_desc_len,
                            ENUM_GET_CFG_DESC_FULL_DATA);
        break;
    case ENUM_GET_CFG_DESC_FULL_DATA:
        if (!payload || payload_len < h->cfg_desc_len ||
            payload_len > UINT16_MAX || payload[0] < 9u || payload[1] != 2u) {
            enum_retry_or_fail(h);
            return;
        }
        g_free(h->cfg_desc);
        h->cfg_desc = g_memdup2(payload, h->cfg_desc_len);
        parse_endpoint_mps(h, h->cfg_desc, h->cfg_desc_len);
        h->enum_state = ENUM_GET_CFG_DESC_FULL_STATUS;
        h->enum_pkt_id = alloc_pkt_id(h);
        arm_enum_step_timer(h);
        host_inject_transfer_with_id(h, h->enum_pkt_id, h->dev_addr, 0x00,
                                     h->ep0_mps, 0, NULL, 0);
        break;
    case ENUM_GET_CFG_DESC_FULL_STATUS: {
        uint8_t cfg_val = h->cfg_desc[5];
        uint8_t setup[8] = { 0x00, 0x09, cfg_val, 0, 0, 0, 0, 0 };
        h->active_cfg_val = cfg_val;
        h->enum_state = ENUM_SET_CFG_STATUS;
        arm_enum_step_timer(h);
        host_inject_setup(h, h->dev_addr, setup);
        h->enum_pkt_id = alloc_pkt_id(h);
        host_inject_transfer_with_id(h, h->enum_pkt_id, h->dev_addr, 0x80,
                                     h->ep0_mps, 0, NULL, 0);
        break;
    }
    case ENUM_SET_CFG_STATUS:
        h->enum_state = ENUM_DONE;
        h->enumerated = true;
        if (h->hub_reset_pending) {
            h->hub_port_change |= HUB_PORT_CHG_RESET;
            h->hub_reset_pending = false;
        }
        h->hub_port_status &= (uint16_t)~HUB_PORT_STAT_RESET;
        reply_reset_client(h, OT_USB_RPC_STATUS_COMPLETED);
        break;
    default:
        break;
    }
}

static void start_ctrl_transfer(OtUsbHostState *h, OtUsbPendingCtrl *pc,
                                const uint8_t *direct_out)
{
    h->active_ctrl = pc;
    bool data_in = (pc->bm_req_type & 0x80u) != 0u;
    host_inject_setup(h, h->dev_addr, pc->setup);
    pc->pkt_id = alloc_pkt_id(h);
    if (pc->w_length > 0u) {
        pc->in_data_stage = true;
        uint8_t ep = data_in ? 0x80 : 0x00;
        uint8_t *owned_out = pc->out_data;
        const uint8_t *out_data = direct_out ? direct_out : owned_out;
        pc->out_data = NULL;
        host_inject_transfer_with_id(h, pc->pkt_id, h->dev_addr, ep, h->ep0_mps,
                                     0, data_in ? NULL : out_data,
                                     pc->w_length);
        g_free(owned_out);
    } else {
        pc->in_data_stage = false;
        host_inject_transfer_with_id(h, pc->pkt_id, h->dev_addr, 0x80,
                                     h->ep0_mps, 0, NULL, 0);
    }
}

static void start_next_ctrl(OtUsbHostState *h)
{
    if (!h->enumerated || h->active_ctrl) {
        return;
    }
    OtUsbPendingCtrl *pc = QTAILQ_FIRST(&h->pending_ctrls);
    if (!pc) {
        return;
    }
    QTAILQ_REMOVE(&h->pending_ctrls, pc, entry);
    h->pending_ctrl_count--;
    start_ctrl_transfer(h, pc, NULL);
}

static void fail_all_pending(OtUsbHostState *h, uint8_t rpc_status)
{
    if (h->active_ctrl) {
        OtUsbPendingCtrl *pc = h->active_ctrl;
        h->active_ctrl = NULL;
        client_send_rpc(pc->client, OT_USB_RPC_OP_CONTROL_REPLY, rpc_status, 0,
                        0, pc->rpc_id, NULL, 0);
        g_free(pc->out_data);
        g_free(pc->in_buf);
        g_free(pc);
    }
    OtUsbPendingCtrl *pc;
    OtUsbPendingCtrl *pc_next;
    QTAILQ_FOREACH_SAFE(pc, &h->pending_ctrls, entry, pc_next) {
        QTAILQ_REMOVE(&h->pending_ctrls, pc, entry);
        h->pending_ctrl_count--;
        client_send_rpc(pc->client, OT_USB_RPC_OP_CONTROL_REPLY, rpc_status, 0,
                        0, pc->rpc_id, NULL, 0);
        g_free(pc->out_data);
        g_free(pc->in_buf);
        g_free(pc);
    }
    OtUsbPendingXfr *px;
    OtUsbPendingXfr *px_next;
    QTAILQ_FOREACH_SAFE(px, &h->pending_xfrs, entry, px_next) {
        QTAILQ_REMOVE(&h->pending_xfrs, px, entry);
        h->pending_xfr_count--;
        client_send_rpc(px->client, OT_USB_RPC_OP_TRANSFER_COMPLETE, rpc_status,
                        px->ep, 0, px->rpc_id, NULL, 0);
        g_free(px->out_data);
        g_free(px);
    }
}

void ot_usb_host_on_device_event(OtUsbHostState *h, uint32_t cmd, uint32_t id,
                                 const uint8_t *data0, size_t size0,
                                 const uint8_t *data1, size_t size1)
{
    if (!h) {
        return;
    }

    if (cmd == OT_USBDEV_SERVER_CMD_CONNECT) {
        h->device_connected = true;
        h->enum_retries = 0;
        uint16_t keep_reset = h->hub_reset_pending ? HUB_PORT_STAT_RESET : 0u;
        h->hub_port_status = HUB_PORT_STAT_POWER | HUB_PORT_STAT_CONNECTION |
                             HUB_PORT_STAT_ENABLE | keep_reset;
        h->hub_port_change |= HUB_PORT_CHG_CONNECTION;
        timer_del(&h->enum_timer);
        h->enumerated = false;
        /*
         * USB 2.0 §7.1.7.3 (T_ATTDB): debounce attach before driving SE0 bus
         * reset, shortened to 10 ms virtual time for simulation speed.
         */
        h->enum_state = ENUM_ATTACH_DEBOUNCE;
        h->enum_pkt_id = 0;
        timer_mod(&h->enum_timer, qemu_clock_get_ms(OT_VIRTUAL_CLOCK) + 10);
        return;
    }
    if (cmd == OT_USBDEV_SERVER_CMD_DISCONNECT) {
        h->device_connected = false;
        uint16_t keep_power = h->hub_port_status & HUB_PORT_STAT_POWER;
        uint16_t keep_reset = (h->enum_state == ENUM_WAIT_RESET) ?
                                  (h->hub_port_status & HUB_PORT_STAT_RESET) :
                                  0u;
        h->hub_port_status = keep_power | keep_reset;
        h->hub_port_change |= HUB_PORT_CHG_CONNECTION;
        timer_del(&h->enum_timer);
        h->enum_state = ENUM_IDLE;
        h->enum_pkt_id = 0;
        if (keep_reset != 0u) {
            /*
             * Keep PORT_RESET visible briefly for AON-wake reset polls, then
             * clear it if the device does not reconnect.
             */
            timer_mod(&h->enum_timer, qemu_clock_get_ms(OT_VIRTUAL_CLOCK) + 50);
        } else {
            h->hub_reset_pending = false;
        }
        h->enumerated = false;
        h->dev_addr = 0;
        reply_reset_client(h, OT_USB_RPC_STATUS_NO_DEVICE);
        fail_all_pending(h, OT_USB_RPC_STATUS_NO_DEVICE);
        return;
    }
    if (cmd != OT_USBDEV_SERVER_CMD_COMPLETE ||
        size0 < sizeof(OtUsbdevServerCompletePkt)) {
        return;
    }

    OtUsbdevServerCompletePkt cp;
    memcpy(&cp, data0, sizeof(cp));
    const uint8_t *payload = data1;
    size_t payload_len = size1;

    /* 1. Enumeration state machine? */
    if (h->enum_state != ENUM_IDLE && h->enum_state != ENUM_DONE &&
        h->enum_pkt_id != 0u && id == h->enum_pkt_id) {
        enum_handle_complete(h, cp.status, payload, payload_len);
        return;
    }

    /* 2. Active client control transfer? */
    if (h->active_ctrl && id == h->active_ctrl->pkt_id) {
        OtUsbPendingCtrl *pc = h->active_ctrl;
        if (pc->cancelled || cp.status != OT_USBDEV_SERVER_STATUS_SUCCESS) {
            uint8_t rpc_st = pc->cancelled ? OT_USB_RPC_STATUS_CANCELLED :
                                             udcx_status_to_rpc(cp.status);
            h->active_ctrl = NULL;
            client_send_rpc(pc->client, OT_USB_RPC_OP_CONTROL_REPLY, rpc_st, 0,
                            0, pc->rpc_id, NULL, 0);
            g_free(pc->out_data);
            g_free(pc->in_buf);
            g_free(pc);
            start_next_ctrl(h);
            return;
        }
        if (pc->in_data_stage) {
            bool data_in = (pc->bm_req_type & 0x80u) != 0u;
            if (data_in && payload && payload_len > 0) {
                pc->in_buf = g_memdup2(payload, payload_len);
                pc->in_len = payload_len;
            }
            pc->in_data_stage = false;
            uint8_t status_ep = data_in ? 0x00 : 0x80;
            pc->pkt_id = alloc_pkt_id(h);
            host_inject_transfer_with_id(h, pc->pkt_id, h->dev_addr, status_ep,
                                         h->ep0_mps, 0, NULL, 0);
            return;
        }
        /* Status stage done */
        if (pc->bm_req_type == 0x00u && pc->b_req == 0x09u) {
            h->active_cfg_val = (uint8_t)(pc->w_value & 0xffu);
        } else if (pc->bm_req_type == 0x01u && pc->b_req == 0x0bu) {
            apply_alt_setting_mps(h, (uint8_t)(pc->w_index & 0xffu),
                                  (uint8_t)(pc->w_value & 0xffu));
        }
        h->active_ctrl = NULL;
        client_send_rpc(pc->client, OT_USB_RPC_OP_CONTROL_REPLY,
                        OT_USB_RPC_STATUS_COMPLETED, 0, 0, pc->rpc_id,
                        pc->in_buf, (uint32_t)pc->in_len);
        g_free(pc->out_data);
        g_free(pc->in_buf);
        g_free(pc);
        start_next_ctrl(h);
        return;
    }

    /* 3. Pending bulk/interrupt/iso transfer? */
    OtUsbPendingXfr *px;
    QTAILQ_FOREACH(px, &h->pending_xfrs, entry) {
        if (px->injected && px->pkt_id == id) {
            QTAILQ_REMOVE(&h->pending_xfrs, px, entry);
            h->pending_xfr_count--;
            uint8_t ep = px->ep;
            uint8_t rpc_st = udcx_status_to_rpc(cp.status);
            if (ep & OT_USBDEV_EP_DIR_IN) {
                client_send_rpc(px->client, OT_USB_RPC_OP_TRANSFER_COMPLETE,
                                rpc_st, ep, 0, px->rpc_id,
                                payload_len > 0u ? payload : NULL,
                                (uint32_t)payload_len);
            } else {
                uint8_t len_buf[4];
                stl_le_p(len_buf, cp.transfer_size);
                client_send_rpc(px->client, OT_USB_RPC_OP_TRANSFER_COMPLETE,
                                rpc_st, ep, 0, px->rpc_id, len_buf, 4);
            }
            g_free(px->out_data);
            g_free(px);
            maybe_inject_next_xfr(h, ep);
            return;
        }
    }
}

static void handle_hub_control(OtUsbClient *c, const OtUsbRpcHdr *hdr,
                               uint8_t bm, uint8_t req, uint16_t wval,
                               uint16_t widx, uint16_t wlen)
{
    OtUsbHostState *h = c->host;
    bool data_in = (bm & 0x80u) != 0u;

    if (data_in) {
        if (bm == 0x80u && req == 0x06u) {
            /* Standard GET_DESCRIPTOR on virtual root hub */
            uint8_t dtype = (uint8_t)(wval >> 8u);
            if (dtype == 1u) {
                static const uint8_t hub_dev_desc[18] =
                    OT_USB_HUB_DEV_DESC_INIT;
                uint32_t n =
                    MIN((uint32_t)wlen, (uint32_t)sizeof(hub_dev_desc));
                client_send_rpc(c, OT_USB_RPC_OP_CONTROL_REPLY,
                                OT_USB_RPC_STATUS_COMPLETED, 0, 0, hdr->id,
                                hub_dev_desc, n);
                return;
            }
            if (dtype == 2u) {
                static const uint8_t hub_cfg_desc[25] =
                    OT_USB_HUB_CFG_DESC_INIT;
                uint32_t n =
                    MIN((uint32_t)wlen, (uint32_t)sizeof(hub_cfg_desc));
                client_send_rpc(c, OT_USB_RPC_OP_CONTROL_REPLY,
                                OT_USB_RPC_STATUS_COMPLETED, 0, 0, hdr->id,
                                hub_cfg_desc, n);
                return;
            }
            client_send_rpc(c, OT_USB_RPC_OP_CONTROL_REPLY,
                            OT_USB_RPC_STATUS_STALL, 0, 0, hdr->id, NULL, 0);
            return;
        }
        if (bm == 0xa0u && req == 0x06u) {
            /* Class GET_HUB_DESCRIPTOR */
            static const uint8_t hub_cls_desc[9] = OT_USB_HUB_CLS_DESC_INIT;
            uint32_t n = MIN((uint32_t)wlen, (uint32_t)sizeof(hub_cls_desc));
            client_send_rpc(c, OT_USB_RPC_OP_CONTROL_REPLY,
                            OT_USB_RPC_STATUS_COMPLETED, 0, 0, hdr->id,
                            hub_cls_desc, n);
            return;
        }
        if (bm == 0xa3u && req == 0x00u && widx == 1u) {
            /* Class GET_PORT_STATUS */
            uint8_t st[4] = { 0, 0, 0, 0 };
            stw_le_p(st, h->hub_port_status);
            stw_le_p(st + 2, h->hub_port_change);
            uint32_t n = MIN((uint32_t)wlen, 4u);
            client_send_rpc(c, OT_USB_RPC_OP_CONTROL_REPLY,
                            OT_USB_RPC_STATUS_COMPLETED, 0, 0, hdr->id, st, n);
            return;
        }
        if (bm == 0xa0u && req == 0x00u) {
            /* Class GET_HUB_STATUS */
            uint8_t st[4] = { 0, 0, 0, 0 };
            uint32_t n = MIN((uint32_t)wlen, 4u);
            client_send_rpc(c, OT_USB_RPC_OP_CONTROL_REPLY,
                            OT_USB_RPC_STATUS_COMPLETED, 0, 0, hdr->id, st, n);
            return;
        }
        client_send_rpc(c, OT_USB_RPC_OP_CONTROL_REPLY, OT_USB_RPC_STATUS_STALL,
                        0, 0, hdr->id, NULL, 0);
        return;
    }

    if (bm == 0x00u && req == 0x09u) {
        /* Standard SET_CONFIGURATION on hub */
        client_send_rpc(c, OT_USB_RPC_OP_CONTROL_REPLY,
                        OT_USB_RPC_STATUS_COMPLETED, 0, 0, hdr->id, NULL, 0);
        return;
    }
    if (bm == 0x23u && (req == 1u || req == 3u) && widx == 1u) {
        bool set_feat = (req == 3u);
        switch (wval) {
        case HUB_FEAT_PORT_SUSPEND:
            if (set_feat) {
                if (h->device_connected) {
                    h->hub_port_status |= HUB_PORT_STAT_SUSPEND;
                    h->inject_fn(h->inject_opaque, OT_USBDEV_SERVER_CMD_SUSPEND,
                                 alloc_pkt_id(h), NULL, 0, NULL, 0);
                }
            } else {
                h->hub_port_status &= (uint16_t)~HUB_PORT_STAT_SUSPEND;
                h->hub_port_change |= HUB_PORT_CHG_SUSPEND;
                if (h->device_connected) {
                    h->inject_fn(h->inject_opaque, OT_USBDEV_SERVER_CMD_RESUME,
                                 alloc_pkt_id(h), NULL, 0, NULL, 0);
                }
            }
            break;
        case HUB_FEAT_PORT_RESET:
            if (set_feat && h->device_connected) {
                h->hub_port_status &= (uint16_t)~HUB_PORT_STAT_SUSPEND;
                h->hub_port_status |= HUB_PORT_STAT_RESET;
                h->hub_reset_pending = true;
                fail_all_pending(h, OT_USB_RPC_STATUS_CANCELLED);
                h->enum_retries = 0;
                enum_start(h);
            }
            break;
        case HUB_FEAT_PORT_POWER:
            if (set_feat) {
                h->hub_port_status |= HUB_PORT_STAT_POWER;
                h->inject_fn(h->inject_opaque, OT_USBDEV_SERVER_CMD_VBUS_ON,
                             alloc_pkt_id(h), NULL, 0, NULL, 0);
            } else {
                h->hub_port_status = 0u;
                h->hub_reset_pending = false;
                h->inject_fn(h->inject_opaque, OT_USBDEV_SERVER_CMD_VBUS_OFF,
                             alloc_pkt_id(h), NULL, 0, NULL, 0);
            }
            break;
        case HUB_FEAT_C_PORT_CONNECTION:
        case HUB_FEAT_C_PORT_ENABLE:
        case HUB_FEAT_C_PORT_SUSPEND:
        case HUB_FEAT_C_PORT_OVER_CURRENT:
        case HUB_FEAT_C_PORT_RESET:
            if (!set_feat) {
                h->hub_port_change &= (uint16_t)~(1u << (wval - 16u));
            }
            break;
        default:
            client_send_rpc(c, OT_USB_RPC_OP_CONTROL_REPLY,
                            OT_USB_RPC_STATUS_STALL, 0, 0, hdr->id, NULL, 0);
            return;
        }
        client_send_rpc(c, OT_USB_RPC_OP_CONTROL_REPLY,
                        OT_USB_RPC_STATUS_COMPLETED, 0, 0, hdr->id, NULL, 0);
        return;
    }

    client_send_rpc(c, OT_USB_RPC_OP_CONTROL_REPLY, OT_USB_RPC_STATUS_STALL, 0,
                    0, hdr->id, NULL, 0);
}

static bool ep_has_pending_xfr(OtUsbHostState *h, uint8_t ep)
{
    OtUsbPendingXfr *px;
    QTAILQ_FOREACH(px, &h->pending_xfrs, entry) {
        if (px->ep == ep) {
            return true;
        }
    }
    return false;
}

static void handle_client_rpc(OtUsbClient *c, const OtUsbRpcHdr *hdr,
                              const uint8_t *payload)
{
    OtUsbHostState *h = c->host;

    switch (hdr->op) {
    case OT_USB_RPC_OP_GET_DEVICE_INFO: {
        if (!h->enumerated) {
            client_send_rpc(c, OT_USB_RPC_OP_DEVICE_INFO_REPLY, 0, 0, 0,
                            hdr->id, NULL, 0);
            return;
        }
        size_t total = 2 + 18 + 2 + h->cfg_desc_len + 1;
        uint8_t *buf = g_malloc(total);
        size_t off = 0;
        stw_le_p(buf + off, 18);
        off += 2;
        memcpy(buf + off, h->dev_desc, 18);
        off += 18;
        stw_le_p(buf + off, h->cfg_desc_len);
        off += 2;
        if (h->cfg_desc_len > 0 && h->cfg_desc) {
            memcpy(buf + off, h->cfg_desc, h->cfg_desc_len);
            off += h->cfg_desc_len;
        }
        buf[off++] = h->active_cfg_val;
        client_send_rpc(c, OT_USB_RPC_OP_DEVICE_INFO_REPLY, 1, h->dev_addr, 0,
                        hdr->id, buf, (uint32_t)off);
        g_free(buf);
        break;
    }
    case OT_USB_RPC_OP_CONTROL_TRANSFER: {
        bool is_hub = (hdr->flags & OT_USB_RPC_FLAG_HUB) != 0u;
        if (!payload || hdr->payload_len < 8u) {
            client_send_rpc(c, OT_USB_RPC_OP_CONTROL_REPLY,
                            OT_USB_RPC_STATUS_ERROR, 0, 0, hdr->id, NULL, 0);
            return;
        }
        uint8_t bm = payload[0];
        uint8_t req = payload[1];
        uint16_t wval = (uint16_t)lduw_le_p(payload + 2);
        uint16_t widx = (uint16_t)lduw_le_p(payload + 4);
        uint16_t wlen = (uint16_t)lduw_le_p(payload + 6);
        bool data_in = (bm & 0x80u) != 0u;

        if (is_hub) {
            handle_hub_control(c, hdr, bm, req, wval, widx, wlen);
            return;
        }

        if (!h->enumerated) {
            client_send_rpc(c, OT_USB_RPC_OP_CONTROL_REPLY,
                            OT_USB_RPC_STATUS_NO_DEVICE, 0, 0, hdr->id, NULL,
                            0);
            return;
        }
        if (!data_in && hdr->payload_len < 8u + (uint32_t)wlen) {
            client_send_rpc(c, OT_USB_RPC_OP_CONTROL_REPLY,
                            OT_USB_RPC_STATUS_ERROR, 0, 0, hdr->id, NULL, 0);
            return;
        }
        if (h->pending_ctrl_count >= OT_USB_HOST_MAX_PENDING_CTRLS) {
            client_send_rpc(c, OT_USB_RPC_OP_CONTROL_REPLY,
                            OT_USB_RPC_STATUS_ERROR, 0, 0, hdr->id, NULL, 0);
            return;
        }

        OtUsbPendingCtrl *pc = g_new0(OtUsbPendingCtrl, 1);
        pc->client = c;
        pc->rpc_id = hdr->id;
        memcpy(pc->setup, payload, 8);
        pc->bm_req_type = bm;
        pc->b_req = req;
        pc->w_value = wval;
        pc->w_index = widx;
        pc->w_length = wlen;
        if (!h->active_ctrl && QTAILQ_EMPTY(&h->pending_ctrls)) {
            start_ctrl_transfer(h, pc,
                                (!data_in && wlen > 0u) ? payload + 8 : NULL);
        } else {
            if (!data_in && wlen > 0u) {
                pc->out_data = g_memdup2(payload + 8, wlen);
            }
            QTAILQ_INSERT_TAIL(&h->pending_ctrls, pc, entry);
            h->pending_ctrl_count++;
        }
        break;
    }
    case OT_USB_RPC_OP_SUBMIT_TRANSFER: {
        if (!h->enumerated) {
            client_send_rpc(c, OT_USB_RPC_OP_TRANSFER_COMPLETE,
                            OT_USB_RPC_STATUS_NO_DEVICE, hdr->ep, 0, hdr->id,
                            NULL, 0);
            return;
        }
        uint8_t ep_num = hdr->ep & 0x0fu;
        if ((hdr->ep & 0x70u) != 0u || ep_num == 0u ||
            ep_num >= OT_USBDEV_N_ENDPOINTS) {
            client_send_rpc(c, OT_USB_RPC_OP_TRANSFER_COMPLETE,
                            OT_USB_RPC_STATUS_ERROR, hdr->ep, 0, hdr->id, NULL,
                            0);
            return;
        }
        bool is_in = (hdr->ep & OT_USBDEV_EP_DIR_IN) != 0u;
        uint32_t xfer_len;
        if (is_in) {
            if (!payload || hdr->payload_len < 4u) {
                client_send_rpc(c, OT_USB_RPC_OP_TRANSFER_COMPLETE,
                                OT_USB_RPC_STATUS_ERROR, hdr->ep, 0, hdr->id,
                                NULL, 0);
                return;
            }
            xfer_len = (uint32_t)ldl_le_p(payload);
            if (xfer_len > OT_USB_RPC_MAX_PAYLOAD) {
                client_send_rpc(c, OT_USB_RPC_OP_TRANSFER_COMPLETE,
                                OT_USB_RPC_STATUS_ERROR, hdr->ep, 0, hdr->id,
                                NULL, 0);
                return;
            }
        } else {
            xfer_len = hdr->payload_len;
        }
        if (h->pending_xfr_count >= OT_USB_HOST_MAX_PENDING_XFRS) {
            client_send_rpc(c, OT_USB_RPC_OP_TRANSFER_COMPLETE,
                            OT_USB_RPC_STATUS_ERROR, hdr->ep, 0, hdr->id, NULL,
                            0);
            return;
        }
        bool idle = !ep_has_pending_xfr(h, hdr->ep);
        OtUsbPendingXfr *px = g_new0(OtUsbPendingXfr, 1);
        px->client = c;
        px->rpc_id = hdr->id;
        px->ep = hdr->ep;
        px->zlp = (hdr->flags & OT_USB_RPC_FLAG_ZLP) != 0u;
        px->xfer_len = xfer_len;
        QTAILQ_INSERT_TAIL(&h->pending_xfrs, px, entry);
        h->pending_xfr_count++;
        if (idle) {
            inject_pending_xfr(h, px,
                               (!is_in && xfer_len > 0u) ? payload : NULL);
        } else if (!is_in && xfer_len > 0u && payload) {
            px->out_data = g_memdup2(payload, xfer_len);
        }
        break;
    }
    case OT_USB_RPC_OP_CANCEL_TRANSFER: {
        if (h->active_ctrl && h->active_ctrl->client == c &&
            h->active_ctrl->rpc_id == hdr->id) {
            h->active_ctrl->cancelled = true;
            host_inject_cancel(h, h->active_ctrl->pkt_id);
            return;
        }
        OtUsbPendingCtrl *pc;
        QTAILQ_FOREACH(pc, &h->pending_ctrls, entry) {
            if (pc->client == c && pc->rpc_id == hdr->id) {
                QTAILQ_REMOVE(&h->pending_ctrls, pc, entry);
                h->pending_ctrl_count--;
                client_send_rpc(c, OT_USB_RPC_OP_CONTROL_REPLY,
                                OT_USB_RPC_STATUS_CANCELLED, 0, 0, pc->rpc_id,
                                NULL, 0);
                g_free(pc->out_data);
                g_free(pc->in_buf);
                g_free(pc);
                return;
            }
        }
        OtUsbPendingXfr *px;
        QTAILQ_FOREACH(px, &h->pending_xfrs, entry) {
            if (px->client == c && px->rpc_id == hdr->id) {
                if (px->injected) {
                    host_inject_cancel(h, px->pkt_id);
                } else {
                    QTAILQ_REMOVE(&h->pending_xfrs, px, entry);
                    h->pending_xfr_count--;
                    client_send_rpc(c, OT_USB_RPC_OP_TRANSFER_COMPLETE,
                                    OT_USB_RPC_STATUS_CANCELLED, px->ep, 0,
                                    px->rpc_id, NULL, 0);
                    g_free(px->out_data);
                    g_free(px);
                }
                return;
            }
        }
        /* Already completed or unknown ID; do not send duplicate CANCELLED. */
        break;
    }
    case OT_USB_RPC_OP_RESET_DEVICE: {
        if (!h->device_connected) {
            client_send_rpc(c, OT_USB_RPC_OP_RESET_REPLY,
                            OT_USB_RPC_STATUS_NO_DEVICE, 0, 0, hdr->id, NULL,
                            0);
            return;
        }
        if (h->reset_client) {
            client_send_rpc(c, OT_USB_RPC_OP_RESET_REPLY,
                            OT_USB_RPC_STATUS_ERROR, 0, 0, hdr->id, NULL, 0);
            return;
        }
        fail_all_pending(h, OT_USB_RPC_STATUS_CANCELLED);
        h->reset_client = c;
        h->reset_rpc_id = hdr->id;
        h->enum_retries = 0;
        enum_start(h);
        break;
    }
    default:
        break;
    }
}

static void client_close(OtUsbClient *c)
{
    OtUsbHostState *h = c->host;
    c->write_watched = false;
    if (c->fd >= 0) {
        qemu_set_fd_handler(c->fd, NULL, NULL, NULL);
        close(c->fd);
        c->fd = -1;
    }

    if (h->active_ctrl && h->active_ctrl->client == c) {
        h->active_ctrl->client = NULL;
        h->active_ctrl->cancelled = true;
        host_inject_cancel(h, h->active_ctrl->pkt_id);
    }
    OtUsbPendingCtrl *pc;
    OtUsbPendingCtrl *pc_next;
    QTAILQ_FOREACH_SAFE(pc, &h->pending_ctrls, entry, pc_next) {
        if (pc->client == c) {
            QTAILQ_REMOVE(&h->pending_ctrls, pc, entry);
            h->pending_ctrl_count--;
            g_free(pc->out_data);
            g_free(pc->in_buf);
            g_free(pc);
        }
    }
    if (h->reset_client == c) {
        h->reset_client = NULL;
    }

    OtUsbPendingXfr *px;
    OtUsbPendingXfr *px_next;
    QTAILQ_FOREACH_SAFE(px, &h->pending_xfrs, entry, px_next) {
        if (px->client == c) {
            if (px->injected && h->inject_fn) {
                /*
                 * Keep entry until CANCELLED arrives so completion advances
                 * the per-endpoint queue for other clients.
                 */
                px->client = NULL;
                host_inject_cancel(h, px->pkt_id);
            } else {
                QTAILQ_REMOVE(&h->pending_xfrs, px, entry);
                h->pending_xfr_count--;
                g_free(px->out_data);
                g_free(px);
            }
        }
    }

    QLIST_REMOVE(c, entry);
    g_free(c->rx_buf);
    g_free(c->tx_buf);
    g_free(c);
}

static void client_read_cb(void *opaque)
{
    OtUsbClient *c = opaque;
    uint8_t tmp[4096];
    ssize_t n = recv(c->fd, tmp, sizeof(tmp), 0);
    if (n <= 0) {
        if (n < 0 && (errno == EINTR || is_wouldblock(errno))) {
            return;
        }
        client_close(c);
        return;
    }

    if (c->rx_len + (size_t)n > c->rx_cap) {
        size_t new_cap = (c->rx_len + (size_t)n) * 2u;
        c->rx_buf = g_realloc(c->rx_buf, new_cap);
        c->rx_cap = new_cap;
    }
    memcpy(c->rx_buf + c->rx_len, tmp, (size_t)n);
    c->rx_len += (size_t)n;

    while (!c->dead && c->rx_len >= sizeof(OtUsbRpcHdr)) {
        OtUsbRpcHdr hdr;
        memcpy(&hdr, c->rx_buf, sizeof(hdr));
        if (hdr.payload_len > OT_USB_RPC_MAX_PAYLOAD) {
            client_mark_dead(c);
            break;
        }
        size_t frame_len = sizeof(hdr) + hdr.payload_len;
        if (c->rx_len < frame_len) {
            break;
        }
        const uint8_t *payload =
            hdr.payload_len > 0u ? c->rx_buf + sizeof(hdr) : NULL;
        handle_client_rpc(c, &hdr, payload);
        size_t rem = c->rx_len - frame_len;
        if (rem > 0u) {
            memmove(c->rx_buf, c->rx_buf + frame_len, rem);
        }
        c->rx_len = rem;
    }
}

static void listen_accept_cb(void *opaque)
{
    OtUsbHostState *h = opaque;
    int cfd = qemu_accept(h->listen_fd, NULL, NULL);
    if (cfd < 0) {
        return;
    }
    if (!qemu_set_blocking(cfd, false, NULL)) {
        close(cfd);
        return;
    }
    OtUsbClient *c = g_new0(OtUsbClient, 1);
    c->host = h;
    c->fd = cfd;
    QLIST_INSERT_HEAD(&h->clients, c, entry);
    qemu_set_fd_handler(cfd, client_read_cb, NULL, c);
}

static void ot_usb_host_exit_cb(Notifier *notifier, void *data)
{
    OtUsbHostState *h = container_of(notifier, OtUsbHostState, exit_notifier);
    (void)data;
    if (h->sock_path) {
        unlink(h->sock_path);
    }
}

OtUsbHostState *ot_usb_host_create(const char *sock_path,
                                   OtUsbHostInjectFn inject_fn, void *opaque,
                                   Error **errp)
{
    int fd = qemu_socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        error_setg_errno(errp, errno, "ot-usb-host: socket() failed");
        return NULL;
    }
    if (!qemu_set_blocking(fd, false, errp)) {
        close(fd);
        return NULL;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    size_t path_len = strlen(sock_path);
    if (path_len >= sizeof(addr.sun_path)) {
        error_setg(errp, "ot-usb-host: socket path too long: %s", sock_path);
        close(fd);
        return NULL;
    }
    memcpy(addr.sun_path, sock_path, path_len + 1u);

    struct stat st;
    if (lstat(sock_path, &st) == 0 && S_ISSOCK(st.st_mode)) {
        int probe = qemu_socket(AF_UNIX, SOCK_STREAM, 0);
        if (probe >= 0) {
            if (qemu_set_blocking(probe, false, NULL)) {
                int prc =
                    connect(probe, (struct sockaddr *)&addr, sizeof(addr));
                if (prc == 0 || errno == EINPROGRESS || is_wouldblock(errno)) {
                    close(probe);
                    close(fd);
                    error_setg_errno(errp, EADDRINUSE,
                                     "ot-usb-host: socket %s is already active",
                                     sock_path);
                    return NULL;
                }
            }
            close(probe);
        }
        unlink(sock_path);
    }
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        error_setg_errno(errp, errno, "ot-usb-host: bind %s failed", sock_path);
        close(fd);
        return NULL;
    }
    if (listen(fd, 16) < 0) {
        error_setg_errno(errp, errno, "ot-usb-host: listen %s failed",
                         sock_path);
        close(fd);
        unlink(sock_path);
        return NULL;
    }

    OtUsbHostState *h = g_new0(OtUsbHostState, 1);
    h->sock_path = g_strdup(sock_path);
    h->listen_fd = fd;
    h->inject_fn = inject_fn;
    h->inject_opaque = opaque;
    h->next_pkt_id = 1;
    h->hub_port_status = HUB_PORT_STAT_POWER;
    QLIST_INIT(&h->clients);
    h->reap_bh = qemu_bh_new(client_reap_bh, h);
    QTAILQ_INIT(&h->pending_ctrls);
    QTAILQ_INIT(&h->pending_xfrs);
    timer_init_ms(&h->enum_timer, OT_VIRTUAL_CLOCK, enum_timer_cb, h);
    qemu_set_fd_handler(fd, listen_accept_cb, NULL, h);
    h->exit_notifier.notify = ot_usb_host_exit_cb;
    qemu_add_exit_notifier(&h->exit_notifier);
    return h;
}

void ot_usb_host_destroy(OtUsbHostState *h)
{
    if (!h) {
        return;
    }
    qemu_remove_exit_notifier(&h->exit_notifier);
    timer_del(&h->enum_timer);
    g_clear_pointer(&h->reap_bh, qemu_bh_delete);
    h->inject_fn = NULL;
    OtUsbClient *c;
    OtUsbClient *c_next;
    QLIST_FOREACH_SAFE(c, &h->clients, entry, c_next) {
        client_close(c);
    }
    fail_all_pending(h, OT_USB_RPC_STATUS_NO_DEVICE);
    if (h->listen_fd >= 0) {
        qemu_set_fd_handler(h->listen_fd, NULL, NULL, NULL);
        close(h->listen_fd);
    }
    if (h->sock_path) {
        unlink(h->sock_path);
        g_free(h->sock_path);
    }
    g_free(h->cfg_desc);
    g_free(h);
}
