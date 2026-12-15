/*
 * OpenTitan QEMU Userspace LD_PRELOAD libusb-1.0 Shim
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

#include <errno.h>
#include <libusb.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "hw/opentitan/ot_usb_rpc.h"

#define NS_PER_MS  1000000ULL
#define NS_PER_SEC 1000000000ULL

typedef struct RpcFrame {
    OtUsbRpcHdr hdr;
    uint8_t *payload;
    struct RpcFrame *next;
} RpcFrame;

typedef struct SyncWaiter {
    uint8_t expected_op;
    uint32_t expected_id;
    int done;
    RpcFrame reply;
    struct SyncWaiter *next;
} SyncWaiter;

typedef struct PendingXfr {
    uint32_t id;
    uint8_t ep;
    int submitted;
    int cancel_requested;
    int timed_out;
    uint64_t deadline_ns;
    struct libusb_transfer *xfr;
    struct PendingXfr *next;
} PendingXfr;

struct libusb_device {
    pthread_mutex_t lock;
    struct libusb_context *ctx;
    int refcnt;
    int is_hub;
    uint8_t bus;
    uint8_t addr;
    uint8_t active_cfg_val;
    uint8_t dev_desc[18];
    uint8_t *cfg_desc;
    uint16_t cfg_desc_len;
    struct libusb_device *parent;
};

struct libusb_device_handle {
    struct libusb_device *dev;
};

struct libusb_context {
    pthread_mutex_t lock;
    pthread_mutex_t tx_lock;
    pthread_cond_t cond;
    int sock_fd;
    int wakeup_fd;
    uint32_t next_id;
    int reader_active;
    int callbacks_in_flight;
    pthread_t callback_thread;
    int io_error;
    SyncWaiter *waiters;
    PendingXfr *pending;
    RpcFrame *completed_head;
    RpcFrame *completed_tail;
};

static pthread_mutex_t g_default_ctx_lock = PTHREAD_MUTEX_INITIALIZER;
static struct libusb_context *g_default_ctx;
static int g_default_ctx_refcnt;

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8u));
}

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) | ((uint32_t)p[2] << 16u) |
           ((uint32_t)p[3] << 24u);
}

static struct libusb_context *resolve_ctx(struct libusb_context *ctx)
{
    if (ctx) {
        return ctx;
    }
    pthread_mutex_lock(&g_default_ctx_lock);
    struct libusb_context *def = g_default_ctx;
    pthread_mutex_unlock(&g_default_ctx_lock);
    return def;
}

static uint32_t next_rpc_id(struct libusb_context *ctx)
{
    uint32_t id = ctx->next_id++;
    if (id == 0u) {
        id = ctx->next_id++;
    }
    return id;
}

static int read_exact(int fd, void *buf, size_t len)
{
    uint8_t *p = buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = recv(fd, p + off, len - off, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static int write_exact(int fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, p + off, len - off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static void signal_wakeup(struct libusb_context *ctx)
{
    if (ctx->wakeup_fd >= 0) {
        uint64_t one = 1;
        ssize_t n = write(ctx->wakeup_fd, &one, sizeof(one));
        (void)n;
    }
}

static void drain_wakeup(int wakeup_fd)
{
    if (wakeup_fd >= 0) {
        uint64_t val;
        while (read(wakeup_fd, &val, sizeof(val)) > 0) {
        }
    }
}

static int send_rpc(struct libusb_context *ctx, uint8_t op, uint8_t flags,
                    uint8_t ep, uint32_t id, const void *payload,
                    uint32_t payload_len)
{
    if (payload_len > 0u && !payload) {
        return -1;
    }
    OtUsbRpcHdr hdr = {
        .op = op,
        .flags = flags,
        .ep = ep,
        .reserved = 0,
        .id = id,
        .payload_len = payload_len,
    };

    pthread_mutex_lock(&ctx->tx_lock);
    int rc = write_exact(ctx->sock_fd, &hdr, sizeof(hdr));
    if (rc == 0 && payload_len > 0u) {
        rc = write_exact(ctx->sock_fd, payload, payload_len);
    }
    pthread_mutex_unlock(&ctx->tx_lock);
    if (rc < 0) {
        pthread_mutex_lock(&ctx->lock);
        ctx->io_error = 1;
        pthread_cond_broadcast(&ctx->cond);
        pthread_mutex_unlock(&ctx->lock);
        signal_wakeup(ctx);
    }
    return rc;
}

static int recv_rpc(int sock_fd, RpcFrame *out)
{
    memset(out, 0, sizeof(*out));
    if (read_exact(sock_fd, &out->hdr, sizeof(out->hdr)) < 0) {
        return -1;
    }
    if (out->hdr.payload_len > OT_USB_RPC_MAX_PAYLOAD) {
        return -1;
    }
    if (out->hdr.payload_len > 0u) {
        out->payload = malloc(out->hdr.payload_len);
        if (!out->payload) {
            return -1;
        }
        if (read_exact(sock_fd, out->payload, out->hdr.payload_len) < 0) {
            free(out->payload);
            out->payload = NULL;
            return -1;
        }
    }
    return 0;
}

static void enqueue_completed_locked(struct libusb_context *ctx,
                                     RpcFrame *frame)
{
    frame->next = NULL;
    if (ctx->completed_tail) {
        ctx->completed_tail->next = frame;
        ctx->completed_tail = frame;
    } else {
        ctx->completed_head = frame;
        ctx->completed_tail = frame;
    }
}

static int has_pending_xfr_locked(struct libusb_context *ctx, uint32_t id)
{
    for (PendingXfr *cur = ctx->pending; cur; cur = cur->next) {
        if (cur->id == id) {
            return 1;
        }
    }
    return 0;
}

/*
 * Route an incoming frame under ctx->lock. If owns_frame is non-zero, this
 * function takes ownership of the heap-allocated RpcFrame (either enqueuing
 * or freeing it).
 */
static void route_frame_locked(struct libusb_context *ctx, RpcFrame *frame,
                               int owns_frame)
{
    for (SyncWaiter *w = ctx->waiters; w; w = w->next) {
        if (!w->done && frame->hdr.op == w->expected_op &&
            frame->hdr.id == w->expected_id) {
            w->reply = *frame;
            w->reply.next = NULL;
            w->done = 1;
            if (owns_frame) {
                free(frame);
            }
            return;
        }
    }
    if (frame->hdr.op == OT_USB_RPC_OP_TRANSFER_COMPLETE &&
        has_pending_xfr_locked(ctx, frame->hdr.id)) {
        if (owns_frame) {
            enqueue_completed_locked(ctx, frame);
            return;
        }
        RpcFrame *q = malloc(sizeof(RpcFrame));
        if (q) {
            *q = *frame;
            enqueue_completed_locked(ctx, q);
            return;
        }
    }
    free(frame->payload);
    if (owns_frame) {
        free(frame);
    }
}

static uint64_t monotonic_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * NS_PER_SEC + (uint64_t)ts.tv_nsec;
}

static uint64_t add_sat_u64(uint64_t a, uint64_t b)
{
    return (UINT64_MAX - a < b) ? UINT64_MAX : (a + b);
}

static void monotonic_deadline_ts(uint64_t deadline_ns, struct timespec *ts)
{
    uint64_t sec = deadline_ns / NS_PER_SEC;
    if (sec > (uint64_t)INT64_MAX) {
        sec = (uint64_t)INT64_MAX;
    }
    ts->tv_sec = (time_t)sec;
    ts->tv_nsec = (long)(deadline_ns % NS_PER_SEC);
}

static int clamp_poll_ms_ns(uint64_t rem_ns)
{
    uint64_t rem_ms = (rem_ns + NS_PER_MS - 1ULL) / NS_PER_MS;
    return rem_ms > (uint64_t)INT_MAX ? INT_MAX : (int)rem_ms;
}

static void wait_sync_locked(struct libusb_context *ctx, SyncWaiter *waiter,
                             int sock_fd, int has_deadline,
                             uint64_t deadline_ns)
{
    while (!waiter->done && !ctx->io_error) {
        int poll_ms = -1;
        if (has_deadline) {
            uint64_t now = monotonic_ns();
            if (now >= deadline_ns) {
                return;
            }
            poll_ms = clamp_poll_ms_ns(deadline_ns - now);
        }

        if (!ctx->reader_active) {
            ctx->reader_active = 1;
            pthread_mutex_unlock(&ctx->lock);

            struct pollfd pfd = { sock_fd, POLLIN, 0 };
            int prc = poll(&pfd, 1, poll_ms);
            RpcFrame frame;
            int got_frame = 0;
            int read_err = 0;
            if (prc > 0) {
                if (recv_rpc(sock_fd, &frame) < 0) {
                    read_err = 1;
                } else {
                    got_frame = 1;
                }
            } else if (prc < 0 && errno != EINTR) {
                read_err = 1;
            }

            pthread_mutex_lock(&ctx->lock);
            ctx->reader_active = 0;
            if (read_err) {
                ctx->io_error = 1;
            } else if (got_frame) {
                route_frame_locked(ctx, &frame, 0);
            }
            pthread_cond_broadcast(&ctx->cond);
        } else if (has_deadline) {
            struct timespec ts;
            monotonic_deadline_ts(deadline_ns, &ts);
            pthread_cond_timedwait(&ctx->cond, &ctx->lock, &ts);
        } else {
            pthread_cond_wait(&ctx->cond, &ctx->lock);
        }
    }
}

/*
 * Send a synchronous RPC and wait for its matching reply without holding
 * ctx->lock across blocking poll()/recv().
 */
static int
sync_rpc_call(struct libusb_context *ctx, uint8_t req_op, uint8_t req_flags,
              uint8_t req_ep, const void *req_payload, uint32_t req_len,
              uint8_t expected_op, unsigned int timeout_ms,
              int cancel_on_timeout, RpcFrame *reply)
{
    SyncWaiter waiter;
    memset(&waiter, 0, sizeof(waiter));

    pthread_mutex_lock(&ctx->lock);
    uint32_t id = next_rpc_id(ctx);
    waiter.expected_op = expected_op;
    waiter.expected_id = id;
    waiter.next = ctx->waiters;
    ctx->waiters = &waiter;
    int sock_fd = ctx->sock_fd;
    pthread_mutex_unlock(&ctx->lock);

    if (send_rpc(ctx, req_op, req_flags, req_ep, id, req_payload, req_len) <
        0) {
        pthread_mutex_lock(&ctx->lock);
        SyncWaiter **pp = &ctx->waiters;
        while (*pp) {
            if (*pp == &waiter) {
                *pp = waiter.next;
                break;
            }
            pp = &(*pp)->next;
        }
        if (waiter.done) {
            free(waiter.reply.payload);
        }
        pthread_mutex_unlock(&ctx->lock);
        return LIBUSB_ERROR_IO;
    }

    int has_deadline = timeout_ms > 0u;
    uint64_t deadline_ns =
        has_deadline ?
            add_sat_u64(monotonic_ns(), (uint64_t)timeout_ms * NS_PER_MS) :
            0u;

    pthread_mutex_lock(&ctx->lock);
    wait_sync_locked(ctx, &waiter, sock_fd, has_deadline, deadline_ns);

    int timed_out = !waiter.done && !ctx->io_error && has_deadline;
    if (timed_out && cancel_on_timeout) {
        /*
         * Keep the waiter registered while cancelling so we either consume
         * the CANCELLED reply or return IN data that completed before cancel.
         */
        pthread_mutex_unlock(&ctx->lock);
        send_rpc(ctx, OT_USB_RPC_OP_CANCEL_TRANSFER, 0, req_ep, id, NULL, 0);
        pthread_mutex_lock(&ctx->lock);
        uint64_t grace_ns = add_sat_u64(monotonic_ns(), 500ULL * NS_PER_MS);
        wait_sync_locked(ctx, &waiter, sock_fd, 1, grace_ns);
    }

    SyncWaiter **pp = &ctx->waiters;
    while (*pp) {
        if (*pp == &waiter) {
            *pp = waiter.next;
            break;
        }
        pp = &(*pp)->next;
    }

    int rc;
    if (waiter.done) {
        if (timed_out &&
            waiter.reply.hdr.flags == OT_USB_RPC_STATUS_CANCELLED) {
            free(waiter.reply.payload);
            rc = LIBUSB_ERROR_TIMEOUT;
        } else {
            *reply = waiter.reply;
            rc = LIBUSB_SUCCESS;
        }
    } else if (timed_out) {
        rc = LIBUSB_ERROR_TIMEOUT;
    } else {
        rc = LIBUSB_ERROR_IO;
    }
    pthread_mutex_unlock(&ctx->lock);
    return rc;
}

static int rpc_status_to_libusb_err(uint8_t st)
{
    switch (st) {
    case OT_USB_RPC_STATUS_COMPLETED:
        return LIBUSB_SUCCESS;
    case OT_USB_RPC_STATUS_STALL:
        return LIBUSB_ERROR_PIPE;
    case OT_USB_RPC_STATUS_OVERFLOW:
        return LIBUSB_ERROR_OVERFLOW;
    case OT_USB_RPC_STATUS_NO_DEVICE:
        return LIBUSB_ERROR_NO_DEVICE;
    default:
        return LIBUSB_ERROR_IO;
    }
}

static enum libusb_transfer_status rpc_status_to_xfr_status(uint8_t st)
{
    switch (st) {
    case OT_USB_RPC_STATUS_COMPLETED:
        return LIBUSB_TRANSFER_COMPLETED;
    case OT_USB_RPC_STATUS_STALL:
        return LIBUSB_TRANSFER_STALL;
    case OT_USB_RPC_STATUS_CANCELLED:
        return LIBUSB_TRANSFER_CANCELLED;
    case OT_USB_RPC_STATUS_OVERFLOW:
        return LIBUSB_TRANSFER_OVERFLOW;
    case OT_USB_RPC_STATUS_NO_DEVICE:
        return LIBUSB_TRANSFER_NO_DEVICE;
    default:
        return LIBUSB_TRANSFER_ERROR;
    }
}

static void dispatch_transfer_complete(struct libusb_context *ctx,
                                       const RpcFrame *frame)
{
    pthread_mutex_lock(&ctx->lock);
    PendingXfr **pp = &ctx->pending;
    PendingXfr *found = NULL;
    while (*pp) {
        if ((*pp)->id == frame->hdr.id) {
            found = *pp;
            *pp = found->next;
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&ctx->lock);

    if (!found) {
        return;
    }
    struct libusb_transfer *xfr = found->xfr;
    int was_timed_out = found->timed_out;
    free(found);

    enum libusb_transfer_status st = rpc_status_to_xfr_status(frame->hdr.flags);
    if (was_timed_out && st == LIBUSB_TRANSFER_CANCELLED) {
        st = LIBUSB_TRANSFER_TIMED_OUT;
    }
    xfr->status = st;
    if (xfr->endpoint & LIBUSB_ENDPOINT_IN) {
        int copy_len = (int)frame->hdr.payload_len;
        if (copy_len > xfr->length) {
            copy_len = xfr->length;
        }
        if (copy_len > 0 && xfr->buffer && frame->payload) {
            memcpy(xfr->buffer, frame->payload, (size_t)copy_len);
        }
        xfr->actual_length = copy_len;
        if (st == LIBUSB_TRANSFER_COMPLETED &&
            (xfr->flags & LIBUSB_TRANSFER_SHORT_NOT_OK) &&
            copy_len < xfr->length) {
            xfr->status = LIBUSB_TRANSFER_ERROR;
        }
    } else if (frame->hdr.payload_len >= 4u && frame->payload) {
        xfr->actual_length = (int)read_le32(frame->payload);
    } else if (st == LIBUSB_TRANSFER_COMPLETED) {
        xfr->actual_length = xfr->length;
    } else {
        xfr->actual_length = 0;
    }

    if (xfr->type == LIBUSB_TRANSFER_TYPE_ISOCHRONOUS &&
        xfr->num_iso_packets > 0) {
        xfr->iso_packet_desc[0].status = xfr->status;
        xfr->iso_packet_desc[0].actual_length =
            (unsigned int)xfr->actual_length;
        for (int i = 1; i < xfr->num_iso_packets; i++) {
            xfr->iso_packet_desc[i].status = xfr->status;
            xfr->iso_packet_desc[i].actual_length = 0;
        }
    }

    uint8_t flags = xfr->flags;
    if (xfr->callback) {
        xfr->callback(xfr);
    }
    if (flags & LIBUSB_TRANSFER_FREE_TRANSFER) {
        libusb_free_transfer(xfr);
    }
}

static struct libusb_context *create_context(int *err_out)
{
    const char *sock_path = getenv("OT_QEMU_USB_SOCK");
    if (!sock_path || !sock_path[0]) {
        (void)fprintf(stderr,
                      "libot_libusb_shim: OT_QEMU_USB_SOCK is not set\n");
        *err_out = LIBUSB_ERROR_OTHER;
        return NULL;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        *err_out = LIBUSB_ERROR_IO;
        return NULL;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    size_t path_len = strlen(sock_path);
    if (path_len >= sizeof(addr.sun_path)) {
        close(fd);
        *err_out = LIBUSB_ERROR_INVALID_PARAM;
        return NULL;
    }
    memcpy(addr.sun_path, sock_path, path_len + 1u);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        *err_out = LIBUSB_ERROR_IO;
        return NULL;
    }

    int wfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wfd < 0) {
        close(fd);
        *err_out = LIBUSB_ERROR_IO;
        return NULL;
    }

    struct libusb_context *ctx = calloc(1, sizeof(struct libusb_context));
    if (!ctx) {
        close(wfd);
        close(fd);
        *err_out = LIBUSB_ERROR_NO_MEM;
        return NULL;
    }
    pthread_mutex_init(&ctx->lock, NULL);
    pthread_mutex_init(&ctx->tx_lock, NULL);
    pthread_condattr_t cattr;
    pthread_condattr_init(&cattr);
    pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
    pthread_cond_init(&ctx->cond, &cattr);
    pthread_condattr_destroy(&cattr);
    ctx->sock_fd = fd;
    ctx->wakeup_fd = wfd;
    ctx->next_id = 1;
    *err_out = LIBUSB_SUCCESS;
    return ctx;
}

static void destroy_context(struct libusb_context *ctx)
{
    if (ctx->sock_fd >= 0) {
        close(ctx->sock_fd);
    }
    if (ctx->wakeup_fd >= 0) {
        close(ctx->wakeup_fd);
    }
    while (ctx->pending) {
        PendingXfr *n = ctx->pending->next;
        free(ctx->pending);
        ctx->pending = n;
    }
    while (ctx->completed_head) {
        RpcFrame *n = ctx->completed_head->next;
        free(ctx->completed_head->payload);
        free(ctx->completed_head);
        ctx->completed_head = n;
    }
    pthread_cond_destroy(&ctx->cond);
    pthread_mutex_destroy(&ctx->tx_lock);
    pthread_mutex_destroy(&ctx->lock);
    free(ctx);
}

int libusb_init(libusb_context **ctx)
{
    if (!ctx) {
        pthread_mutex_lock(&g_default_ctx_lock);
        if (g_default_ctx) {
            g_default_ctx_refcnt++;
            pthread_mutex_unlock(&g_default_ctx_lock);
            return LIBUSB_SUCCESS;
        }
        int err = LIBUSB_SUCCESS;
        struct libusb_context *new_ctx = create_context(&err);
        if (new_ctx) {
            g_default_ctx = new_ctx;
            g_default_ctx_refcnt = 1;
        }
        pthread_mutex_unlock(&g_default_ctx_lock);
        return err;
    }

    int err = LIBUSB_SUCCESS;
    struct libusb_context *new_ctx = create_context(&err);
    if (!new_ctx) {
        return err;
    }
    *ctx = new_ctx;
    return LIBUSB_SUCCESS;
}

void libusb_exit(libusb_context *ctx)
{
    pthread_mutex_lock(&g_default_ctx_lock);
    if (!ctx || ctx == g_default_ctx) {
        if (!g_default_ctx) {
            pthread_mutex_unlock(&g_default_ctx_lock);
            return;
        }
        g_default_ctx_refcnt--;
        if (g_default_ctx_refcnt > 0) {
            pthread_mutex_unlock(&g_default_ctx_lock);
            return;
        }
        ctx = g_default_ctx;
        g_default_ctx = NULL;
    }
    pthread_mutex_unlock(&g_default_ctx_lock);

    destroy_context(ctx);
}

int libusb_set_option(libusb_context *ctx, enum libusb_option option, ...)
{
    (void)ctx;
    (void)option;
    return LIBUSB_SUCCESS;
}

const struct libusb_version *libusb_get_version(void)
{
    static const struct libusb_version ver = {
        1, 0, 26, 0, "-ot-qemu", "ot-qemu",
    };
    return &ver;
}

const char *libusb_error_name(int errcode)
{
    switch (errcode) {
    case LIBUSB_SUCCESS:
        return "LIBUSB_SUCCESS";
    case LIBUSB_ERROR_IO:
        return "LIBUSB_ERROR_IO";
    case LIBUSB_ERROR_INVALID_PARAM:
        return "LIBUSB_ERROR_INVALID_PARAM";
    case LIBUSB_ERROR_ACCESS:
        return "LIBUSB_ERROR_ACCESS";
    case LIBUSB_ERROR_NO_DEVICE:
        return "LIBUSB_ERROR_NO_DEVICE";
    case LIBUSB_ERROR_NOT_FOUND:
        return "LIBUSB_ERROR_NOT_FOUND";
    case LIBUSB_ERROR_BUSY:
        return "LIBUSB_ERROR_BUSY";
    case LIBUSB_ERROR_TIMEOUT:
        return "LIBUSB_ERROR_TIMEOUT";
    case LIBUSB_ERROR_OVERFLOW:
        return "LIBUSB_ERROR_OVERFLOW";
    case LIBUSB_ERROR_PIPE:
        return "LIBUSB_ERROR_PIPE";
    case LIBUSB_ERROR_INTERRUPTED:
        return "LIBUSB_ERROR_INTERRUPTED";
    case LIBUSB_ERROR_NO_MEM:
        return "LIBUSB_ERROR_NO_MEM";
    case LIBUSB_ERROR_NOT_SUPPORTED:
        return "LIBUSB_ERROR_NOT_SUPPORTED";
    default:
        return "LIBUSB_ERROR_OTHER";
    }
}

libusb_device *libusb_ref_device(libusb_device *dev)
{
    if (dev) {
        __atomic_add_fetch(&dev->refcnt, 1, __ATOMIC_RELAXED);
    }
    return dev;
}

void libusb_unref_device(libusb_device *dev)
{
    while (dev) {
        if (__atomic_sub_fetch(&dev->refcnt, 1, __ATOMIC_ACQ_REL) > 0) {
            return;
        }
        struct libusb_device *parent = dev->parent;
        pthread_mutex_destroy(&dev->lock);
        free(dev->cfg_desc);
        free(dev);
        dev = parent;
    }
}

libusb_device *libusb_get_device(libusb_device_handle *dev_handle)
{
    return dev_handle ? dev_handle->dev : NULL;
}

static struct libusb_device *make_hub_device(struct libusb_context *ctx)
{
    static const uint8_t hub_dev_desc[18] = OT_USB_HUB_DEV_DESC_INIT;
    static const uint8_t hub_cfg_desc[25] = OT_USB_HUB_CFG_DESC_INIT;
    struct libusb_device *hub = calloc(1, sizeof(struct libusb_device));
    if (!hub) {
        return NULL;
    }
    hub->cfg_desc = malloc(sizeof(hub_cfg_desc));
    if (!hub->cfg_desc) {
        free(hub);
        return NULL;
    }
    pthread_mutex_init(&hub->lock, NULL);
    hub->ctx = ctx;
    hub->refcnt = 1;
    hub->is_hub = 1;
    hub->bus = 0;
    hub->addr = 1;
    hub->active_cfg_val = 1;
    memcpy(hub->dev_desc, hub_dev_desc, sizeof(hub_dev_desc));
    memcpy(hub->cfg_desc, hub_cfg_desc, sizeof(hub_cfg_desc));
    hub->cfg_desc_len = sizeof(hub_cfg_desc);
    return hub;
}

static int parse_device_info_reply(struct libusb_device *dev,
                                   const RpcFrame *reply)
{
    if (reply->hdr.payload_len < 4u || !reply->payload) {
        return LIBUSB_ERROR_IO;
    }
    size_t off = 0;
    uint16_t dd_len = read_le16(reply->payload + off);
    off += 2;
    if (off + dd_len > reply->hdr.payload_len || dd_len < 18u) {
        return LIBUSB_ERROR_IO;
    }
    uint8_t new_dev_desc[18];
    memcpy(new_dev_desc, reply->payload + off, 18);
    off += dd_len;

    if (off + 2u > reply->hdr.payload_len) {
        return LIBUSB_ERROR_IO;
    }
    uint16_t clen = read_le16(reply->payload + off);
    off += 2;
    if (off + clen > reply->hdr.payload_len) {
        return LIBUSB_ERROR_IO;
    }
    uint8_t *new_cfg = NULL;
    if (clen > 0u) {
        new_cfg = malloc(clen);
        if (!new_cfg) {
            return LIBUSB_ERROR_NO_MEM;
        }
        memcpy(new_cfg, reply->payload + off, clen);
        off += clen;
    }
    uint8_t new_cfg_val =
        (off < reply->hdr.payload_len) ? reply->payload[off] : 1u;

    pthread_mutex_lock(&dev->lock);
    uint8_t *old_cfg = dev->cfg_desc;
    memcpy(dev->dev_desc, new_dev_desc, sizeof(new_dev_desc));
    dev->cfg_desc = new_cfg;
    dev->cfg_desc_len = clen;
    dev->bus = reply->hdr.reserved;
    dev->addr = reply->hdr.ep;
    dev->active_cfg_val = new_cfg_val;
    pthread_mutex_unlock(&dev->lock);
    free(old_cfg);
    return LIBUSB_SUCCESS;
}

ssize_t libusb_get_device_list(libusb_context *ctx, libusb_device ***list)
{
    ctx = resolve_ctx(ctx);
    if (!ctx || !list) {
        return LIBUSB_ERROR_INVALID_PARAM;
    }

    RpcFrame reply;
    int rc = sync_rpc_call(ctx, OT_USB_RPC_OP_GET_DEVICE_INFO, 0, 0, NULL, 0,
                           OT_USB_RPC_OP_DEVICE_INFO_REPLY, 5000, 0, &reply);
    if (rc != LIBUSB_SUCCESS) {
        return rc;
    }

    if (reply.hdr.flags == 0u || reply.hdr.payload_len < 4u) {
        free(reply.payload);
        libusb_device **empty = calloc(1, sizeof(libusb_device *));
        if (!empty) {
            return LIBUSB_ERROR_NO_MEM;
        }
        *list = empty;
        return 0;
    }

    struct libusb_device *dev = calloc(1, sizeof(struct libusb_device));
    if (!dev) {
        free(reply.payload);
        return LIBUSB_ERROR_NO_MEM;
    }
    pthread_mutex_init(&dev->lock, NULL);
    dev->ctx = ctx;
    dev->refcnt = 1;
    dev->is_hub = 0;
    dev->parent = make_hub_device(ctx);
    if (!dev->parent) {
        free(reply.payload);
        libusb_unref_device(dev);
        return LIBUSB_ERROR_NO_MEM;
    }

    rc = parse_device_info_reply(dev, &reply);
    free(reply.payload);
    if (rc != LIBUSB_SUCCESS) {
        libusb_unref_device(dev);
        return rc;
    }

    libusb_device **arr = calloc(2, sizeof(libusb_device *));
    if (!arr) {
        libusb_unref_device(dev);
        return LIBUSB_ERROR_NO_MEM;
    }
    arr[0] = dev;
    arr[1] = NULL;
    *list = arr;
    return 1;
}

void libusb_free_device_list(libusb_device **list, int unref_devices)
{
    if (!list) {
        return;
    }
    if (unref_devices) {
        for (size_t i = 0; list[i] != NULL; i++) {
            libusb_unref_device(list[i]);
        }
    }
    free(list);
}

uint8_t libusb_get_bus_number(libusb_device *dev)
{
    if (!dev) {
        return 0;
    }
    pthread_mutex_lock(&dev->lock);
    uint8_t bus = dev->bus;
    pthread_mutex_unlock(&dev->lock);
    return bus;
}

uint8_t libusb_get_device_address(libusb_device *dev)
{
    if (!dev) {
        return 0;
    }
    pthread_mutex_lock(&dev->lock);
    uint8_t addr = dev->addr;
    pthread_mutex_unlock(&dev->lock);
    return addr;
}

uint8_t libusb_get_port_number(libusb_device *dev)
{
    return (dev && !dev->is_hub) ? 1 : 0;
}

int libusb_get_port_numbers(libusb_device *dev, uint8_t *port_numbers,
                            int port_numbers_len)
{
    if (!dev || dev->is_hub) {
        return 0;
    }
    if (!port_numbers || port_numbers_len < 1) {
        return LIBUSB_ERROR_OVERFLOW;
    }
    port_numbers[0] = 1;
    return 1;
}

libusb_device *libusb_get_parent(libusb_device *dev)
{
    return dev ? dev->parent : NULL;
}

int libusb_get_device_descriptor(libusb_device *dev,
                                 struct libusb_device_descriptor *desc)
{
    if (!dev || !desc) {
        return LIBUSB_ERROR_INVALID_PARAM;
    }
    uint8_t d[18];
    pthread_mutex_lock(&dev->lock);
    memcpy(d, dev->dev_desc, sizeof(d));
    pthread_mutex_unlock(&dev->lock);
    desc->bLength = d[0];
    desc->bDescriptorType = d[1];
    desc->bcdUSB = read_le16(d + 2);
    desc->bDeviceClass = d[4];
    desc->bDeviceSubClass = d[5];
    desc->bDeviceProtocol = d[6];
    desc->bMaxPacketSize0 = d[7];
    desc->idVendor = read_le16(d + 8);
    desc->idProduct = read_le16(d + 10);
    desc->bcdDevice = read_le16(d + 12);
    desc->iManufacturer = d[14];
    desc->iProduct = d[15];
    desc->iSerialNumber = d[16];
    desc->bNumConfigurations = d[17];
    return LIBUSB_SUCCESS;
}

static int append_extra(const unsigned char **extra_ptr, int *extra_len,
                        const uint8_t *src, uint8_t len)
{
    size_t old_len = (size_t)(*extra_len);
    unsigned char *buf = realloc((void *)*extra_ptr, old_len + len);
    if (!buf) {
        return LIBUSB_ERROR_NO_MEM;
    }
    memcpy(buf + old_len, src, len);
    *extra_ptr = buf;
    *extra_len = (int)(old_len + len);
    return LIBUSB_SUCCESS;
}

void libusb_free_config_descriptor(struct libusb_config_descriptor *config)
{
    if (!config) {
        return;
    }
    if (config->interface) {
        for (int i = 0; i < config->bNumInterfaces; i++) {
            const struct libusb_interface *iface = &config->interface[i];
            if (iface->altsetting) {
                for (int j = 0; j < iface->num_altsetting; j++) {
                    const struct libusb_interface_descriptor *alt =
                        &iface->altsetting[j];
                    if (alt->endpoint) {
                        for (int k = 0; k < alt->bNumEndpoints; k++) {
                            free((void *)alt->endpoint[k].extra);
                        }
                        free((void *)alt->endpoint);
                    }
                    free((void *)alt->extra);
                }
                free((void *)iface->altsetting);
            }
        }
        free((void *)config->interface);
    }
    free((void *)config->extra);
    free(config);
}

static int
parse_config_descriptor_locked(const uint8_t *raw, size_t raw_len,
                               struct libusb_config_descriptor **config_out)
{
    if (!raw || raw_len < 9u) {
        return LIBUSB_ERROR_NOT_FOUND;
    }
    if (raw[0] < 9u || raw[0] > raw_len) {
        return LIBUSB_ERROR_IO;
    }

    struct libusb_config_descriptor *cfg =
        calloc(1, sizeof(struct libusb_config_descriptor));
    if (!cfg) {
        return LIBUSB_ERROR_NO_MEM;
    }
    cfg->bLength = raw[0];
    cfg->bDescriptorType = raw[1];
    cfg->wTotalLength = read_le16(raw + 2);
    cfg->bNumInterfaces = raw[4];
    cfg->bConfigurationValue = raw[5];
    cfg->iConfiguration = raw[6];
    cfg->bmAttributes = raw[7];
    cfg->MaxPower = raw[8];

    struct libusb_interface *ifaces = NULL;
    if (cfg->bNumInterfaces > 0u) {
        ifaces = calloc(cfg->bNumInterfaces, sizeof(struct libusb_interface));
        if (!ifaces) {
            free(cfg);
            return LIBUSB_ERROR_NO_MEM;
        }
    }
    cfg->interface = ifaces;

    size_t off = raw[0];
    int max_alts[256] = { 0 };
    int intf_map[256];
    memset(intf_map, -1, sizeof(intf_map));
    int next_intf_slot = 0;
    while (off + 2u <= raw_len) {
        uint8_t blen = raw[off];
        uint8_t btype = raw[off + 1];
        if (blen < 2u || off + blen > raw_len) {
            break;
        }
        if (btype == LIBUSB_DT_INTERFACE && blen >= 9u) {
            uint8_t num = raw[off + 2];
            if (intf_map[num] < 0 && next_intf_slot < cfg->bNumInterfaces) {
                intf_map[num] = next_intf_slot++;
            }
            if (intf_map[num] >= 0) {
                max_alts[intf_map[num]]++;
            }
        }
        off += blen;
    }

    for (int i = 0; i < cfg->bNumInterfaces; i++) {
        if (max_alts[i] > 0) {
            ifaces[i].altsetting =
                calloc((size_t)max_alts[i],
                       sizeof(struct libusb_interface_descriptor));
            if (!ifaces[i].altsetting) {
                libusb_free_config_descriptor(cfg);
                return LIBUSB_ERROR_NO_MEM;
            }
        }
    }

    struct libusb_interface_descriptor *cur_alt = NULL;
    struct libusb_endpoint_descriptor *cur_ep = NULL;
    int cur_ep_idx = 0;
    int skip_intf = 0;
    off = raw[0];
    while (off + 2u <= raw_len) {
        uint8_t blen = raw[off];
        uint8_t btype = raw[off + 1];
        if (blen < 2u || off + blen > raw_len) {
            break;
        }
        if (btype == LIBUSB_DT_INTERFACE && blen >= 9u) {
            uint8_t num = raw[off + 2];
            int slot = intf_map[num];
            cur_alt = NULL;
            cur_ep = NULL;
            cur_ep_idx = 0;
            skip_intf = (slot < 0 || !ifaces);
            if (!skip_intf) {
                int alt_idx = ifaces[slot].num_altsetting++;
                cur_alt = (struct libusb_interface_descriptor *)&ifaces[slot]
                              .altsetting[alt_idx];
                cur_alt->bLength = raw[off];
                cur_alt->bDescriptorType = raw[off + 1];
                cur_alt->bInterfaceNumber = raw[off + 2];
                cur_alt->bAlternateSetting = raw[off + 3];
                cur_alt->bNumEndpoints = raw[off + 4];
                cur_alt->bInterfaceClass = raw[off + 5];
                cur_alt->bInterfaceSubClass = raw[off + 6];
                cur_alt->bInterfaceProtocol = raw[off + 7];
                cur_alt->iInterface = raw[off + 8];
                if (cur_alt->bNumEndpoints > 0u) {
                    cur_alt->endpoint =
                        calloc(cur_alt->bNumEndpoints,
                               sizeof(struct libusb_endpoint_descriptor));
                    if (!cur_alt->endpoint) {
                        libusb_free_config_descriptor(cfg);
                        return LIBUSB_ERROR_NO_MEM;
                    }
                }
            }
        } else if (skip_intf) {
            /* Ignore descriptors belonging to an out-of-range interface. */
        } else if (btype == LIBUSB_DT_ENDPOINT && blen >= 7u) {
            if (cur_alt && cur_ep_idx < cur_alt->bNumEndpoints) {
                cur_ep = (struct libusb_endpoint_descriptor *)&cur_alt
                             ->endpoint[cur_ep_idx++];
                cur_ep->bLength = raw[off];
                cur_ep->bDescriptorType = raw[off + 1];
                cur_ep->bEndpointAddress = raw[off + 2];
                cur_ep->bmAttributes = raw[off + 3];
                cur_ep->wMaxPacketSize = read_le16(raw + off + 4);
                cur_ep->bInterval = raw[off + 6];
            } else {
                cur_ep = NULL;
            }
        } else {
            int rc;
            if (cur_ep) {
                rc = append_extra(&cur_ep->extra, &cur_ep->extra_length,
                                  raw + off, blen);
            } else if (cur_alt) {
                rc = append_extra(&cur_alt->extra, &cur_alt->extra_length,
                                  raw + off, blen);
            } else {
                rc = append_extra(&cfg->extra, &cfg->extra_length, raw + off,
                                  blen);
            }
            if (rc != LIBUSB_SUCCESS) {
                libusb_free_config_descriptor(cfg);
                return rc;
            }
        }
        off += blen;
    }

    *config_out = cfg;
    return LIBUSB_SUCCESS;
}

int libusb_get_config_descriptor(libusb_device *dev, uint8_t config_index,
                                 struct libusb_config_descriptor **config)
{
    if (!dev || !config) {
        return LIBUSB_ERROR_INVALID_PARAM;
    }
    if (config_index != 0u) {
        return LIBUSB_ERROR_NOT_FOUND;
    }
    pthread_mutex_lock(&dev->lock);
    int rc = parse_config_descriptor_locked(dev->cfg_desc, dev->cfg_desc_len,
                                            config);
    pthread_mutex_unlock(&dev->lock);
    return rc;
}

int libusb_get_active_config_descriptor(
    libusb_device *dev, struct libusb_config_descriptor **config)
{
    if (!dev || !config) {
        return LIBUSB_ERROR_INVALID_PARAM;
    }
    pthread_mutex_lock(&dev->lock);
    int rc;
    if (dev->active_cfg_val == 0u || !dev->cfg_desc || dev->cfg_desc_len < 9u ||
        dev->cfg_desc[5] != dev->active_cfg_val) {
        rc = LIBUSB_ERROR_NOT_FOUND;
    } else {
        rc = parse_config_descriptor_locked(dev->cfg_desc, dev->cfg_desc_len,
                                            config);
    }
    pthread_mutex_unlock(&dev->lock);
    return rc;
}

int libusb_get_string_descriptor_ascii(libusb_device_handle *dev_handle,
                                       uint8_t desc_index, unsigned char *data,
                                       int length)
{
    if (!dev_handle || !data || length <= 0) {
        return LIBUSB_ERROR_INVALID_PARAM;
    }
    uint16_t langid = 0x0409u;
    unsigned char lang_buf[255] = { 0 };
    int lrc = libusb_control_transfer(dev_handle, 0x80, 0x06,
                                      (uint16_t)(LIBUSB_DT_STRING << 8), 0,
                                      lang_buf, sizeof(lang_buf), 5000);
    if (lrc < 0) {
        return lrc;
    }
    if (lrc >= 4 && lang_buf[1] == LIBUSB_DT_STRING) {
        langid = read_le16(lang_buf + 2);
    }

    unsigned char buf[256] = { 0 };
    int rc = libusb_control_transfer(dev_handle, 0x80, 0x06,
                                     (uint16_t)((LIBUSB_DT_STRING << 8) |
                                                desc_index),
                                     langid, buf, sizeof(buf), 5000);
    if (rc < 0) {
        return rc;
    }
    if (rc < 2 || buf[1] != LIBUSB_DT_STRING) {
        return LIBUSB_ERROR_IO;
    }
    int desc_len = buf[0] < rc ? buf[0] : rc;
    int out_idx = 0;
    for (int i = 2; i + 1 < desc_len && out_idx + 1 < length; i += 2) {
        data[out_idx++] = (buf[i + 1] == 0 && buf[i] < 0x80) ? buf[i] : '?';
    }
    data[out_idx] = '\0';
    return out_idx;
}

int libusb_open(libusb_device *dev, libusb_device_handle **dev_handle)
{
    if (!dev || !dev_handle) {
        return LIBUSB_ERROR_INVALID_PARAM;
    }
    struct libusb_device_handle *h =
        calloc(1, sizeof(struct libusb_device_handle));
    if (!h) {
        return LIBUSB_ERROR_NO_MEM;
    }
    h->dev = libusb_ref_device(dev);
    *dev_handle = h;
    return LIBUSB_SUCCESS;
}

void libusb_close(libusb_device_handle *dev_handle)
{
    if (!dev_handle) {
        return;
    }
    libusb_unref_device(dev_handle->dev);
    free(dev_handle);
}

int libusb_get_configuration(libusb_device_handle *dev, int *config)
{
    if (!dev || !dev->dev || !config) {
        return LIBUSB_ERROR_INVALID_PARAM;
    }
    pthread_mutex_lock(&dev->dev->lock);
    *config = dev->dev->active_cfg_val;
    pthread_mutex_unlock(&dev->dev->lock);
    return LIBUSB_SUCCESS;
}

int libusb_set_configuration(libusb_device_handle *dev_handle,
                             int configuration)
{
    if (!dev_handle || !dev_handle->dev) {
        return LIBUSB_ERROR_INVALID_PARAM;
    }
    uint16_t cfg = configuration < 0 ? 0 : (uint16_t)configuration;
    int rc =
        libusb_control_transfer(dev_handle, 0x00, 0x09, cfg, 0, NULL, 0, 5000);
    if (rc < 0) {
        return rc;
    }
    pthread_mutex_lock(&dev_handle->dev->lock);
    dev_handle->dev->active_cfg_val = (uint8_t)(cfg & 0xffu);
    pthread_mutex_unlock(&dev_handle->dev->lock);
    return LIBUSB_SUCCESS;
}

int libusb_claim_interface(libusb_device_handle *dev_handle,
                           int interface_number)
{
    (void)dev_handle;
    (void)interface_number;
    return LIBUSB_SUCCESS;
}

int libusb_release_interface(libusb_device_handle *dev_handle,
                             int interface_number)
{
    (void)dev_handle;
    (void)interface_number;
    return LIBUSB_SUCCESS;
}

int libusb_set_interface_alt_setting(libusb_device_handle *dev_handle,
                                     int interface_number,
                                     int alternate_setting)
{
    if (!dev_handle) {
        return LIBUSB_ERROR_INVALID_PARAM;
    }
    int rc = libusb_control_transfer(dev_handle, 0x01, 0x0b,
                                     (uint16_t)alternate_setting,
                                     (uint16_t)interface_number, NULL, 0, 5000);
    return rc < 0 ? rc : LIBUSB_SUCCESS;
}

int libusb_clear_halt(libusb_device_handle *dev_handle, unsigned char endpoint)
{
    if (!dev_handle) {
        return LIBUSB_ERROR_INVALID_PARAM;
    }
    int rc = libusb_control_transfer(dev_handle, 0x02, 0x01, 0x0000,
                                     (uint16_t)endpoint, NULL, 0, 5000);
    return rc < 0 ? rc : LIBUSB_SUCCESS;
}

int libusb_kernel_driver_active(libusb_device_handle *dev_handle,
                                int interface_number)
{
    (void)dev_handle;
    (void)interface_number;
    return 0;
}

int libusb_detach_kernel_driver(libusb_device_handle *dev_handle,
                                int interface_number)
{
    (void)dev_handle;
    (void)interface_number;
    return LIBUSB_SUCCESS;
}

int libusb_attach_kernel_driver(libusb_device_handle *dev_handle,
                                int interface_number)
{
    (void)dev_handle;
    (void)interface_number;
    return LIBUSB_SUCCESS;
}

int libusb_set_auto_detach_kernel_driver(libusb_device_handle *dev_handle,
                                         int enable)
{
    (void)dev_handle;
    (void)enable;
    return LIBUSB_SUCCESS;
}

int libusb_reset_device(libusb_device_handle *dev_handle)
{
    if (!dev_handle || !dev_handle->dev || !dev_handle->dev->ctx ||
        dev_handle->dev->is_hub) {
        return LIBUSB_ERROR_INVALID_PARAM;
    }
    struct libusb_context *ctx = dev_handle->dev->ctx;
    RpcFrame reply;
    int rc = sync_rpc_call(ctx, OT_USB_RPC_OP_RESET_DEVICE, 0, 0, NULL, 0,
                           OT_USB_RPC_OP_RESET_REPLY, 5000, 0, &reply);
    if (rc != LIBUSB_SUCCESS) {
        return rc;
    }
    uint8_t status = reply.hdr.flags;
    free(reply.payload);
    if (status != OT_USB_RPC_STATUS_COMPLETED) {
        return rpc_status_to_libusb_err(status);
    }

    /* Refresh cached descriptors and active_cfg_val after re-enumeration */
    RpcFrame info;
    rc = sync_rpc_call(ctx, OT_USB_RPC_OP_GET_DEVICE_INFO, 0, 0, NULL, 0,
                       OT_USB_RPC_OP_DEVICE_INFO_REPLY, 5000, 0, &info);
    if (rc != LIBUSB_SUCCESS) {
        return rc;
    }
    if (info.hdr.flags == 0u) {
        free(info.payload);
        return LIBUSB_ERROR_NOT_FOUND;
    }
    rc = parse_device_info_reply(dev_handle->dev, &info);
    free(info.payload);
    return rc;
}

int libusb_control_transfer(
    libusb_device_handle *dev_handle, uint8_t request_type, uint8_t bRequest,
    uint16_t wValue, uint16_t wIndex, unsigned char *data, uint16_t wLength,
    unsigned int timeout)
{
    if (!dev_handle || !dev_handle->dev || !dev_handle->dev->ctx) {
        return LIBUSB_ERROR_INVALID_PARAM;
    }
    int data_in = (request_type & LIBUSB_ENDPOINT_IN) != 0;
    if (wLength > 0u && !data) {
        return LIBUSB_ERROR_INVALID_PARAM;
    }

    struct libusb_context *ctx = dev_handle->dev->ctx;
    uint32_t payload_len = 8u + (data_in ? 0u : (uint32_t)wLength);
    uint8_t *payload = malloc(payload_len);
    if (!payload) {
        return LIBUSB_ERROR_NO_MEM;
    }
    payload[0] = request_type;
    payload[1] = bRequest;
    payload[2] = (uint8_t)(wValue & 0xffu);
    payload[3] = (uint8_t)(wValue >> 8u);
    payload[4] = (uint8_t)(wIndex & 0xffu);
    payload[5] = (uint8_t)(wIndex >> 8u);
    payload[6] = (uint8_t)(wLength & 0xffu);
    payload[7] = (uint8_t)(wLength >> 8u);
    if (!data_in && wLength > 0u) {
        memcpy(payload + 8, data, wLength);
    }

    uint8_t flags = dev_handle->dev->is_hub ? OT_USB_RPC_FLAG_HUB : 0u;
    RpcFrame reply;
    int rc = sync_rpc_call(ctx, OT_USB_RPC_OP_CONTROL_TRANSFER, flags, 0,
                           payload, payload_len, OT_USB_RPC_OP_CONTROL_REPLY,
                           timeout, !dev_handle->dev->is_hub, &reply);
    free(payload);

    if (rc != LIBUSB_SUCCESS) {
        return rc;
    }
    if (reply.hdr.flags != OT_USB_RPC_STATUS_COMPLETED) {
        int err = rpc_status_to_libusb_err(reply.hdr.flags);
        free(reply.payload);
        return err;
    }
    if (!dev_handle->dev->is_hub && request_type == 0x00u &&
        bRequest == 0x09u) {
        pthread_mutex_lock(&dev_handle->dev->lock);
        dev_handle->dev->active_cfg_val = (uint8_t)(wValue & 0xffu);
        pthread_mutex_unlock(&dev_handle->dev->lock);
    }
    int transferred = wLength;
    if (data_in) {
        transferred = (int)reply.hdr.payload_len;
        if (transferred > wLength) {
            transferred = wLength;
        }
        if (transferred > 0 && reply.payload) {
            memcpy(data, reply.payload, (size_t)transferred);
        }
    }
    free(reply.payload);
    return transferred;
}

int libusb_bulk_transfer(libusb_device_handle *dev_handle,
                         unsigned char endpoint, unsigned char *data,
                         int length, int *actual_length, unsigned int timeout)
{
    if (!dev_handle || !dev_handle->dev || !dev_handle->dev->ctx ||
        dev_handle->dev->is_hub || length < 0 ||
        (uint32_t)length > OT_USB_RPC_MAX_PAYLOAD || (length > 0 && !data)) {
        return LIBUSB_ERROR_INVALID_PARAM;
    }
    struct libusb_context *ctx = dev_handle->dev->ctx;
    int is_in = (endpoint & LIBUSB_ENDPOINT_IN) != 0;

    uint8_t len_buf[4] = {
        (uint8_t)((uint32_t)length & 0xffu),
        (uint8_t)(((uint32_t)length >> 8u) & 0xffu),
        (uint8_t)(((uint32_t)length >> 16u) & 0xffu),
        (uint8_t)(((uint32_t)length >> 24u) & 0xffu),
    };
    RpcFrame reply;
    int rc = sync_rpc_call(ctx, OT_USB_RPC_OP_SUBMIT_TRANSFER, 0, endpoint,
                           is_in ? (const void *)len_buf : (const void *)data,
                           is_in ? 4u : (uint32_t)length,
                           OT_USB_RPC_OP_TRANSFER_COMPLETE, timeout, 1, &reply);

    if (rc != LIBUSB_SUCCESS) {
        if (actual_length) {
            *actual_length = 0;
        }
        return rc;
    }
    int xferred = 0;
    if (is_in) {
        xferred = (int)reply.hdr.payload_len;
        if (xferred > length) {
            xferred = length;
        }
        if (xferred > 0 && reply.payload) {
            memcpy(data, reply.payload, (size_t)xferred);
        }
    } else if (reply.hdr.payload_len >= 4u && reply.payload) {
        xferred = (int)read_le32(reply.payload);
    } else if (reply.hdr.flags == OT_USB_RPC_STATUS_COMPLETED) {
        xferred = length;
    }
    int err = rpc_status_to_libusb_err(reply.hdr.flags);
    free(reply.payload);
    if (actual_length) {
        *actual_length = xferred;
    }
    return err;
}

struct libusb_transfer *libusb_alloc_transfer(int iso_packets)
{
    if (iso_packets < 0) {
        return NULL;
    }
    size_t sz =
        sizeof(struct libusb_transfer) +
        (size_t)iso_packets * sizeof(struct libusb_iso_packet_descriptor);
    struct libusb_transfer *xfr = calloc(1, sz);
    if (xfr) {
        xfr->num_iso_packets = iso_packets;
    }
    return xfr;
}

void libusb_free_transfer(struct libusb_transfer *transfer)
{
    if (!transfer) {
        return;
    }
    if (transfer->flags & LIBUSB_TRANSFER_FREE_BUFFER) {
        free(transfer->buffer);
    }
    free(transfer);
}

int libusb_submit_transfer(struct libusb_transfer *transfer)
{
    if (!transfer || !transfer->dev_handle || !transfer->dev_handle->dev ||
        !transfer->dev_handle->dev->ctx || transfer->dev_handle->dev->is_hub ||
        transfer->length < 0 ||
        (uint32_t)transfer->length > OT_USB_RPC_MAX_PAYLOAD) {
        return LIBUSB_ERROR_INVALID_PARAM;
    }
    if (transfer->type == LIBUSB_TRANSFER_TYPE_CONTROL ||
        transfer->type == LIBUSB_TRANSFER_TYPE_BULK_STREAM) {
        return LIBUSB_ERROR_NOT_SUPPORTED;
    }

    uint32_t xfer_len = (uint32_t)transfer->length;
    if (transfer->type == LIBUSB_TRANSFER_TYPE_ISOCHRONOUS) {
        if (transfer->num_iso_packets < 0) {
            return LIBUSB_ERROR_INVALID_PARAM;
        }
        if (transfer->num_iso_packets > 1) {
            return LIBUSB_ERROR_NOT_SUPPORTED;
        }
        if (transfer->num_iso_packets == 1) {
            if (transfer->iso_packet_desc[0].length >
                (unsigned int)transfer->length) {
                return LIBUSB_ERROR_INVALID_PARAM;
            }
            xfer_len = transfer->iso_packet_desc[0].length;
        }
    }
    if (xfer_len > 0u && !transfer->buffer) {
        return LIBUSB_ERROR_INVALID_PARAM;
    }

    struct libusb_context *ctx = transfer->dev_handle->dev->ctx;
    PendingXfr *node = calloc(1, sizeof(PendingXfr));
    if (!node) {
        return LIBUSB_ERROR_NO_MEM;
    }
    uint8_t ep = transfer->endpoint;
    uint8_t rpc_flags =
        (!(ep & LIBUSB_ENDPOINT_IN) &&
         (transfer->flags & LIBUSB_TRANSFER_ADD_ZERO_PACKET)) ?
            OT_USB_RPC_FLAG_ZLP :
            0u;
    uint64_t deadline_ns =
        transfer->timeout > 0u ?
            add_sat_u64(monotonic_ns(),
                        (uint64_t)transfer->timeout * NS_PER_MS) :
            0u;

    pthread_mutex_lock(&ctx->lock);
    for (PendingXfr *cur = ctx->pending; cur; cur = cur->next) {
        if (cur->xfr == transfer) {
            pthread_mutex_unlock(&ctx->lock);
            free(node);
            return LIBUSB_ERROR_BUSY;
        }
    }
    uint32_t id = next_rpc_id(ctx);
    node->id = id;
    node->ep = ep;
    node->deadline_ns = deadline_ns;
    node->xfr = transfer;
    node->next = ctx->pending;
    ctx->pending = node;
    pthread_mutex_unlock(&ctx->lock);

    int rc;
    if (ep & LIBUSB_ENDPOINT_IN) {
        uint8_t len_buf[4] = {
            (uint8_t)(xfer_len & 0xffu),
            (uint8_t)((xfer_len >> 8u) & 0xffu),
            (uint8_t)((xfer_len >> 16u) & 0xffu),
            (uint8_t)((xfer_len >> 24u) & 0xffu),
        };
        rc = send_rpc(ctx, OT_USB_RPC_OP_SUBMIT_TRANSFER, rpc_flags, ep, id,
                      len_buf, 4);
    } else {
        rc = send_rpc(ctx, OT_USB_RPC_OP_SUBMIT_TRANSFER, rpc_flags, ep, id,
                      transfer->buffer, xfer_len);
    }
    if (rc < 0) {
        pthread_mutex_lock(&ctx->lock);
        PendingXfr **pp = &ctx->pending;
        while (*pp) {
            if (*pp == node) {
                *pp = node->next;
                free(node);
                break;
            }
            pp = &(*pp)->next;
        }
        pthread_mutex_unlock(&ctx->lock);
        return LIBUSB_ERROR_IO;
    }

    int need_cancel = 0;
    pthread_mutex_lock(&ctx->lock);
    for (PendingXfr *cur = ctx->pending; cur; cur = cur->next) {
        if (cur == node && cur->id == id) {
            cur->submitted = 1;
            need_cancel = cur->cancel_requested;
            break;
        }
    }
    pthread_mutex_unlock(&ctx->lock);

    if (need_cancel) {
        send_rpc(ctx, OT_USB_RPC_OP_CANCEL_TRANSFER, 0, ep, id, NULL, 0);
    } else if (deadline_ns > 0u) {
        signal_wakeup(ctx);
    }
    return LIBUSB_SUCCESS;
}

int libusb_cancel_transfer(struct libusb_transfer *transfer)
{
    if (!transfer || !transfer->dev_handle || !transfer->dev_handle->dev ||
        !transfer->dev_handle->dev->ctx) {
        return LIBUSB_ERROR_INVALID_PARAM;
    }
    struct libusb_context *ctx = transfer->dev_handle->dev->ctx;
    pthread_mutex_lock(&ctx->lock);
    uint32_t cancel_id = 0;
    uint8_t ep = 0;
    int defer = 0;
    for (PendingXfr *cur = ctx->pending; cur; cur = cur->next) {
        if (cur->xfr == transfer) {
            cancel_id = cur->id;
            ep = cur->ep;
            if (!cur->submitted) {
                cur->cancel_requested = 1;
                defer = 1;
            }
            break;
        }
    }
    pthread_mutex_unlock(&ctx->lock);

    if (cancel_id == 0u) {
        return LIBUSB_ERROR_NOT_FOUND;
    }
    if (defer) {
        return LIBUSB_SUCCESS;
    }
    return send_rpc(ctx, OT_USB_RPC_OP_CANCEL_TRANSFER, 0, ep, cancel_id, NULL,
                    0) < 0 ?
               LIBUSB_ERROR_IO :
               LIBUSB_SUCCESS;
}

static void drain_completed_frames(struct libusb_context *ctx, RpcFrame *queued)
{
    while (queued) {
        RpcFrame *f = queued;
        queued = f->next;
        dispatch_transfer_complete(ctx, f);
        free(f->payload);
        free(f);
    }
}

static void finish_callbacks_and_wake(struct libusb_context *ctx)
{
    pthread_mutex_lock(&ctx->lock);
    ctx->callbacks_in_flight--;
    pthread_cond_broadcast(&ctx->cond);
    pthread_mutex_unlock(&ctx->lock);
    signal_wakeup(ctx);
}

static uint64_t
next_async_deadline_locked(struct libusb_context *ctx, uint64_t now_ns,
                           uint32_t *expired_id, uint8_t *expired_ep)
{
    uint64_t earliest = 0u;
    *expired_id = 0u;
    *expired_ep = 0u;
    for (PendingXfr *cur = ctx->pending; cur; cur = cur->next) {
        if (cur->deadline_ns == 0u || cur->timed_out) {
            continue;
        }
        if (now_ns >= cur->deadline_ns) {
            cur->timed_out = 1;
            if (cur->submitted) {
                *expired_id = cur->id;
                *expired_ep = cur->ep;
                return 0u;
            }
            cur->cancel_requested = 1;
            continue;
        }
        if (earliest == 0u || cur->deadline_ns < earliest) {
            earliest = cur->deadline_ns;
        }
    }
    return earliest;
}

static uint64_t timeval_to_ns(const struct timeval *tv)
{
    uint64_t sec = (uint64_t)tv->tv_sec;
    uint64_t usec = (uint64_t)tv->tv_usec;
    uint64_t sec_ns =
        (sec > UINT64_MAX / NS_PER_SEC) ? UINT64_MAX : (sec * NS_PER_SEC);
    uint64_t usec_ns =
        (usec > UINT64_MAX / 1000ULL) ? UINT64_MAX : (usec * 1000ULL);
    return add_sat_u64(sec_ns, usec_ns);
}

int libusb_handle_events_timeout_completed(
    libusb_context *ctx, struct timeval *tv,
    int *completed) /* NOLINT(readability-non-const-parameter) */
{
    ctx = resolve_ctx(ctx);
    if (!ctx) {
        return LIBUSB_ERROR_INVALID_PARAM;
    }

    int has_timeout = (tv != NULL);
    uint64_t deadline_ns = 0u;
    if (tv) {
        if (tv->tv_sec < 0 || tv->tv_usec < 0) {
            return LIBUSB_ERROR_INVALID_PARAM;
        }
        deadline_ns = add_sat_u64(monotonic_ns(), timeval_to_ns(tv));
    }

    int first_pass = 1;
    for (;;) {
        pthread_mutex_lock(&ctx->lock);

        /*
         * Wait for any other thread's in-flight callbacks to finish before
         * reading *completed or entering poll().
         */
        while (ctx->callbacks_in_flight > 0 &&
               !pthread_equal(ctx->callback_thread, pthread_self())) {
            if (has_timeout) {
                uint64_t now = monotonic_ns();
                if (now >= deadline_ns) {
                    pthread_mutex_unlock(&ctx->lock);
                    return LIBUSB_SUCCESS;
                }
                struct timespec ts;
                monotonic_deadline_ts(deadline_ns, &ts);
                pthread_cond_timedwait(&ctx->cond, &ctx->lock, &ts);
            } else {
                pthread_cond_wait(&ctx->cond, &ctx->lock);
            }
        }

        if (completed && *completed) {
            pthread_mutex_unlock(&ctx->lock);
            return LIBUSB_SUCCESS;
        }
        if (ctx->completed_head) {
            RpcFrame *queued = ctx->completed_head;
            ctx->completed_head = NULL;
            ctx->completed_tail = NULL;
            ctx->callbacks_in_flight++;
            ctx->callback_thread = pthread_self();
            pthread_mutex_unlock(&ctx->lock);
            drain_completed_frames(ctx, queued);
            finish_callbacks_and_wake(ctx);
            return LIBUSB_SUCCESS;
        }
        if (ctx->io_error) {
            pthread_mutex_unlock(&ctx->lock);
            return LIBUSB_ERROR_IO;
        }

        uint64_t now = monotonic_ns();
        uint32_t expired_id = 0u;
        uint8_t expired_ep = 0u;
        uint64_t xfr_deadline =
            next_async_deadline_locked(ctx, now, &expired_id, &expired_ep);
        if (expired_id != 0u) {
            pthread_mutex_unlock(&ctx->lock);
            send_rpc(ctx, OT_USB_RPC_OP_CANCEL_TRANSFER, 0, expired_ep,
                     expired_id, NULL, 0);
            continue;
        }

        uint64_t wait_deadline = 0u;
        int has_wait_deadline = 0;
        if (has_timeout) {
            wait_deadline = deadline_ns;
            has_wait_deadline = 1;
        }
        if (xfr_deadline > 0u &&
            (!has_wait_deadline || xfr_deadline < wait_deadline)) {
            wait_deadline = xfr_deadline;
            has_wait_deadline = 1;
        }

        int poll_ms = -1;
        if (has_wait_deadline) {
            if (now >= wait_deadline) {
                if (!first_pass || ctx->reader_active) {
                    pthread_mutex_unlock(&ctx->lock);
                    return LIBUSB_SUCCESS;
                }
                poll_ms = 0;
            } else {
                poll_ms = clamp_poll_ms_ns(wait_deadline - now);
            }
        }
        first_pass = 0;

        if (!ctx->reader_active) {
            int sock_fd = ctx->sock_fd;
            int wakeup_fd = ctx->wakeup_fd;
            ctx->reader_active = 1;
            pthread_mutex_unlock(&ctx->lock);

            struct pollfd pfds[2] = {
                { sock_fd, POLLIN, 0 },
                { wakeup_fd, POLLIN, 0 },
            };
            int prc = poll(pfds, 2, poll_ms);
            int read_err = 0;
            int oom_err = 0;
            RpcFrame batch_head;
            batch_head.next = NULL;
            RpcFrame *batch_tail = &batch_head;

            if (prc > 0) {
                if (pfds[1].revents & POLLIN) {
                    drain_wakeup(wakeup_fd);
                }
                if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
                    struct pollfd spfd = { sock_fd, POLLIN, 0 };
                    do {
                        RpcFrame *f = malloc(sizeof(RpcFrame));
                        if (!f) {
                            oom_err = 1;
                            break;
                        }
                        if (recv_rpc(sock_fd, f) < 0) {
                            free(f);
                            read_err = 1;
                            break;
                        }
                        f->next = NULL;
                        batch_tail->next = f;
                        batch_tail = f;
                        spfd.revents = 0;
                    } while (poll(&spfd, 1, 0) > 0 && (spfd.revents & POLLIN));
                }
            } else if (prc < 0 && errno != EINTR) {
                read_err = 1;
            }

            pthread_mutex_lock(&ctx->lock);
            ctx->reader_active = 0;
            RpcFrame *cur = batch_head.next;
            while (cur) {
                RpcFrame *next = cur->next;
                route_frame_locked(ctx, cur, 1);
                cur = next;
            }
            if (read_err) {
                ctx->io_error = 1;
            }
            RpcFrame *queued = ctx->completed_head;
            ctx->completed_head = NULL;
            ctx->completed_tail = NULL;
            if (queued) {
                ctx->callbacks_in_flight++;
                ctx->callback_thread = pthread_self();
            }
            pthread_cond_broadcast(&ctx->cond);
            pthread_mutex_unlock(&ctx->lock);

            if (queued) {
                drain_completed_frames(ctx, queued);
                finish_callbacks_and_wake(ctx);
                return oom_err ? LIBUSB_ERROR_NO_MEM : LIBUSB_SUCCESS;
            }
            if (oom_err) {
                return LIBUSB_ERROR_NO_MEM;
            }
            if (read_err) {
                return LIBUSB_ERROR_IO;
            }
            if (prc == 0 && has_timeout && monotonic_ns() >= deadline_ns) {
                return LIBUSB_SUCCESS;
            }
        } else if (has_wait_deadline) {
            struct timespec ts;
            monotonic_deadline_ts(wait_deadline, &ts);
            int wrc = pthread_cond_timedwait(&ctx->cond, &ctx->lock, &ts);
            pthread_mutex_unlock(&ctx->lock);
            if (wrc == ETIMEDOUT && has_timeout &&
                monotonic_ns() >= deadline_ns) {
                return LIBUSB_SUCCESS;
            }
        } else {
            pthread_cond_wait(&ctx->cond, &ctx->lock);
            pthread_mutex_unlock(&ctx->lock);
        }
    }
}

int libusb_handle_events_timeout(libusb_context *ctx, struct timeval *tv)
{
    return libusb_handle_events_timeout_completed(ctx, tv, NULL);
}

int libusb_handle_events(libusb_context *ctx)
{
    struct timeval tv = { 60, 0 };
    return libusb_handle_events_timeout_completed(ctx, &tv, NULL);
}
