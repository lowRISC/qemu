/*
 * QEMU OpenTitan Protocol Proxy Device
 *
 * Copyright (c) 2025-2026 lowRISC contributors.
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
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "chardev/char-fe.h"
#include "exec/icount.h"
#include "hw/opentitan/ot_common.h"
#include "hw/opentitan/ot_pad_ring.h"
#include "hw/opentitan/ot_proxy.h"
#include "hw/qdev-properties-system.h"
#include "hw/qdev-properties.h"
#include "hw/riscv/ibex_irq.h"
#include "qobject/json-parser.h"
#include "qobject/qbool.h"
#include "qobject/qdict.h"
#include "qobject/qjson.h"
#include "qobject/qlist.h"
#include "qobject/qnum.h"
#include "qobject/qstring.h"
#include "trace.h"

#define OT_PROXY_MON_MAX_EVENTS 16384u

/*
 * Capability bitflags matching opentitanlib::transport::Capability:
 *   GPIO = 1 << 2 (0x04)
 *   GPIO_MONITORING = 1 << 5 (0x20)
 *   PROXY = 1 << 8 (0x100)
 */
#define OT_PROXY_CAPABILITIES 0x124u

typedef enum OtProxyPadMode {
    OT_PROXY_PAD_MODE_INPUT,
    OT_PROXY_PAD_MODE_PUSH_PULL,
    OT_PROXY_PAD_MODE_OPEN_DRAIN,
} OtProxyPadMode;

typedef struct OtProxyPadSlot {
    OtProxyPadMode mode;
    OtPadPull pull;
    bool out_level;
    bool in_level;
    bool mon_active;
    uint8_t mon_sig_idx;
} OtProxyPadSlot;

typedef struct OtProxyMonEvent {
    uint8_t signal_index;
    bool edge; /* true = Rising, false = Falling */
    uint64_t timestamp; /* Virtual timestamp in ns */
} OtProxyMonEvent;

struct OtProxyState {
    DeviceState parent_obj;

    /* Properties */
    char *ot_id;
    uint8_t version;
    CharFrontend chr;

    /* Pad definitions & state */
    const OtPadDef *pad_defs;
    unsigned pad_count;
    OtProxyPadSlot *pads;
    GHashTable *pad_map;

    /* Outbound GPIO lines to ot_pad_ring */
    IbexIRQ *pad_out;
    IbexIRQ *pad_attr;

    /* JSON Streaming Parser */
    JSONMessageParser parser;

    /* GPIO Monitoring */
    GArray *mon_events;
    bool mon_overflow;
};

struct OtProxyClass {
    DeviceClass parent_class;
    ResettablePhases parent_phases;
};

static int ot_proxy_find_pin(OtProxyState *s, const char *name)
{
    if (!name) {
        return -1;
    }
    if (strcmp(name, "RESET") == 0) {
        name = "POR_N";
    }
    gpointer val = g_hash_table_lookup(s->pad_map, name);
    if (val != NULL) {
        return GPOINTER_TO_INT(val) - 1;
    }
    return -1;
}

static void ot_proxy_mon_stop(OtProxyState *s)
{
    for (unsigned i = 0; i < s->pad_count; i++) {
        s->pads[i].mon_active = false;
    }
    g_array_set_size(s->mon_events, 0);
}

static void ot_proxy_mon_update(OtProxyState *s, unsigned pad, bool out_val)
{
    OtProxyPadSlot *slot = &s->pads[pad];
    if (s->mon_events->len >= OT_PROXY_MON_MAX_EVENTS) {
        s->mon_overflow = true;
        ot_proxy_mon_stop(s);
    } else {
        OtProxyMonEvent ev = {
            .signal_index = slot->mon_sig_idx,
            .edge = out_val,
            .timestamp = (uint64_t)qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),
        };
        g_array_append_val(s->mon_events, ev);
    }
}

static void ot_proxy_pad_in_irq(void *opaque, int irq, int level)
{
    OtProxyState *s = opaque;
    if (irq < 0 || irq >= (int)s->pad_count) {
        return;
    }
    OtProxyPadSlot *slot = &s->pads[irq];
    bool new_val = (level != 0);
    slot->in_level = new_val;
    if (slot->mon_active) {
        ot_proxy_mon_update(s, (unsigned)irq, new_val);
    }
}

static void ot_proxy_update_pad_drive(OtProxyState *s, unsigned pad)
{
    OtProxyPadSlot *slot = &s->pads[pad];
    uint32_t attr = 0u;
    if (slot->mode == OT_PROXY_PAD_MODE_OPEN_DRAIN) {
        attr |= OT_PAD_ATTR_OD_EN;
    }
    if (slot->pull != OT_PAD_PULL_NONE) {
        attr |= OT_PAD_ATTR_PULL_EN;
        if (slot->pull == OT_PAD_PULL_UP) {
            attr |= OT_PAD_ATTR_PULL_SELECT;
        }
    }
    int out = (slot->mode == OT_PROXY_PAD_MODE_INPUT) ?
                  -1 :
                  (slot->out_level ? 1 : 0);

    ibex_irq_set(&s->pad_attr[pad], (int)attr);
    /* Force re-assertion of pad_out so ot_pad_ring updates host endpoint */
    s->pad_out[pad].level = -2;
    ibex_irq_set(&s->pad_out[pad], out);
}

static void ot_proxy_send_response(OtProxyState *s, const char *json_str)
{
    if (!qemu_chr_fe_backend_connected(&s->chr)) {
        return;
    }
    size_t len = strlen(json_str);
    qemu_chr_fe_write_all(&s->chr, (const uint8_t *)json_str, (int)len);
    qemu_chr_fe_write_all(&s->chr, (const uint8_t *)"\n", 1);
}

static void G_GNUC_PRINTF(2, 3)
    ot_proxy_send_error(OtProxyState *s, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    gchar *desc = g_strdup_vprintf(fmt, ap);
    va_end(ap);

    gchar *resp =
        g_strdup_printf("{\"Res\":{\"Err\":{\"description\":\"%s\","
                        "\"backtrace\":\"<disabled>\",\"error\":null}}}",
                        desc);
    ot_proxy_send_response(s, resp);
    g_free(resp);
    g_free(desc);
}

static void ot_proxy_handle_proxy(OtProxyState *s, QObject *proxy_obj)
{
    if (!proxy_obj) {
        ot_proxy_send_error(s, "Malformed Proxy request");
        return;
    }
    if (qobject_type(proxy_obj) == QTYPE_QDICT) {
        QDict *pdict = qobject_to(QDict, proxy_obj);
        if (qdict_haskey(pdict, "Provides")) {
            ot_proxy_send_response(s, "{\"Res\":{\"Ok\":{\"Proxy\":{"
                                      "\"Provides\":{\"provides_map\":{}}}}}}");
            return;
        }
    }
    ot_proxy_send_error(s, "Unsupported Proxy command");
}

static void ot_proxy_handle_gpio(OtProxyState *s, QDict *gpio_dict)
{
    if (!gpio_dict) {
        ot_proxy_send_error(s, "Malformed Gpio request");
        return;
    }
    const char *id = qdict_get_try_str(gpio_dict, "id");
    int pin_idx = ot_proxy_find_pin(s, id);
    if (pin_idx < 0) {
        ot_proxy_send_error(s, "Unknown pin '%s'", id ? id : "<null>");
        return;
    }
    QObject *cmd_obj = qdict_get(gpio_dict, "command");
    if (!cmd_obj) {
        ot_proxy_send_error(s, "Missing Gpio command");
        return;
    }
    if (qobject_type(cmd_obj) == QTYPE_QSTRING) {
        const char *cmd_str = qstring_get_str(qobject_to(QString, cmd_obj));
        if (strcmp(cmd_str, "Read") == 0) {
            bool val = s->pads[pin_idx].in_level;
            gchar *resp = g_strdup_printf(
                "{\"Res\":{\"Ok\":{\"Gpio\":{\"Read\":{\"value\":%s}}}}}",
                val ? "true" : "false");
            ot_proxy_send_response(s, resp);
            g_free(resp);
            return;
        }
    }
    if (qobject_type(cmd_obj) == QTYPE_QDICT) {
        QDict *cmd_dict = qobject_to(QDict, cmd_obj);
        if (qdict_haskey(cmd_dict, "Write")) {
            QDict *w = qdict_get_qdict(cmd_dict, "Write");
            bool logic = qdict_get_bool(w, "logic");
            s->pads[pin_idx].out_level = logic;
            if (s->pads[pin_idx].mode == OT_PROXY_PAD_MODE_INPUT) {
                s->pads[pin_idx].mode = OT_PROXY_PAD_MODE_PUSH_PULL;
            }
            ot_proxy_update_pad_drive(s, (unsigned)pin_idx);
            ot_proxy_send_response(s,
                                   "{\"Res\":{\"Ok\":{\"Gpio\":\"Write\"}}}");
            return;
        }
        if (qdict_haskey(cmd_dict, "SetMode")) {
            QDict *m = qdict_get_qdict(cmd_dict, "SetMode");
            const char *mode = qdict_get_try_str(m, "mode");
            if (g_strcmp0(mode, "Input") == 0) {
                s->pads[pin_idx].mode = OT_PROXY_PAD_MODE_INPUT;
            } else if (g_strcmp0(mode, "PushPull") == 0) {
                s->pads[pin_idx].mode = OT_PROXY_PAD_MODE_PUSH_PULL;
            } else if (g_strcmp0(mode, "OpenDrain") == 0) {
                s->pads[pin_idx].mode = OT_PROXY_PAD_MODE_OPEN_DRAIN;
            }
            ot_proxy_update_pad_drive(s, (unsigned)pin_idx);
            ot_proxy_send_response(s,
                                   "{\"Res\":{\"Ok\":{\"Gpio\":\"SetMode\"}}}");
            return;
        }
        if (qdict_haskey(cmd_dict, "SetPullMode")) {
            QDict *p = qdict_get_qdict(cmd_dict, "SetPullMode");
            const char *pull = qdict_get_try_str(p, "pull");
            if (g_strcmp0(pull, "PullUp") == 0) {
                s->pads[pin_idx].pull = OT_PAD_PULL_UP;
            } else if (g_strcmp0(pull, "PullDown") == 0) {
                s->pads[pin_idx].pull = OT_PAD_PULL_DOWN;
            } else if (g_strcmp0(pull, "None") == 0) {
                s->pads[pin_idx].pull = OT_PAD_PULL_NONE;
            }
            ot_proxy_update_pad_drive(s, (unsigned)pin_idx);
            ot_proxy_send_response(
                s, "{\"Res\":{\"Ok\":{\"Gpio\":\"SetPullMode\"}}}");
            return;
        }
        if (qdict_haskey(cmd_dict, "MultiSet")) {
            QDict *ms = qdict_get_qdict(cmd_dict, "MultiSet");
            const char *mode = qdict_get_try_str(ms, "mode");
            const char *pull = qdict_get_try_str(ms, "pull");
            QObject *val_obj = qdict_get(ms, "value");

            if (mode) {
                if (g_strcmp0(mode, "Input") == 0) {
                    s->pads[pin_idx].mode = OT_PROXY_PAD_MODE_INPUT;
                } else if (g_strcmp0(mode, "PushPull") == 0) {
                    s->pads[pin_idx].mode = OT_PROXY_PAD_MODE_PUSH_PULL;
                } else if (g_strcmp0(mode, "OpenDrain") == 0) {
                    s->pads[pin_idx].mode = OT_PROXY_PAD_MODE_OPEN_DRAIN;
                }
            } else if (val_obj &&
                       s->pads[pin_idx].mode == OT_PROXY_PAD_MODE_INPUT) {
                s->pads[pin_idx].mode = OT_PROXY_PAD_MODE_PUSH_PULL;
            }
            if (pull) {
                if (g_strcmp0(pull, "PullUp") == 0) {
                    s->pads[pin_idx].pull = OT_PAD_PULL_UP;
                } else if (g_strcmp0(pull, "PullDown") == 0) {
                    s->pads[pin_idx].pull = OT_PAD_PULL_DOWN;
                } else if (g_strcmp0(pull, "None") == 0) {
                    s->pads[pin_idx].pull = OT_PAD_PULL_NONE;
                }
            }
            if (val_obj && qobject_type(val_obj) == QTYPE_QBOOL) {
                s->pads[pin_idx].out_level =
                    qbool_get_bool(qobject_to(QBool, val_obj));
            }
            ot_proxy_update_pad_drive(s, (unsigned)pin_idx);
            ot_proxy_send_response(
                s, "{\"Res\":{\"Ok\":{\"Gpio\":\"MultiSet\"}}}");
            return;
        }
    }
    ot_proxy_send_error(s, "Unknown Gpio command");
}

static void ot_proxy_handle_gpio_monitoring(OtProxyState *s, QDict *mon_dict)
{
    if (!mon_dict) {
        ot_proxy_send_error(s, "Malformed GpioMonitoring request");
        return;
    }
    QObject *cmd_obj = qdict_get(mon_dict, "command");
    if (!cmd_obj) {
        ot_proxy_send_error(s, "Missing GpioMonitoring command");
        return;
    }
    if (qobject_type(cmd_obj) == QTYPE_QSTRING) {
        const char *cmd_str = qstring_get_str(qobject_to(QString, cmd_obj));
        if (strcmp(cmd_str, "GetClockNature") == 0) {
            ot_proxy_send_response(
                s, "{\"Res\":{\"Ok\":{\"GpioMonitoring\":{\"GetClockNature\":{"
                   "\"resp\":{\"Wallclock\":{\"resolution\":1000000000,"
                   "\"offset\":null}}}}}}}");
            return;
        }
    }
    if (qobject_type(cmd_obj) == QTYPE_QDICT) {
        QDict *cmd_dict = qobject_to(QDict, cmd_obj);
        if (qdict_haskey(cmd_dict, "Start")) {
            QDict *st = qdict_get_qdict(cmd_dict, "Start");
            QList *pins = qdict_get_qlist(st, "pins");
            if (!pins) {
                ot_proxy_send_error(s,
                                    "Missing pins array in Monitoring Start");
                return;
            }

            s->mon_overflow = false;
            ot_proxy_mon_stop(s);

            GString *init_lvls = g_string_new("");
            const QListEntry *entry;
            unsigned idx = 0;
            QLIST_FOREACH_ENTRY(pins, entry) {
                const char *pname = qstring_get_str(
                    qobject_to(QString, qlist_entry_obj(entry)));
                int pidx = ot_proxy_find_pin(s, pname);
                if (pidx < 0) {
                    g_string_free(init_lvls, TRUE);
                    ot_proxy_send_error(s, "Unknown monitoring pin '%s'",
                                        pname);
                    return;
                }
                s->pads[pidx].mon_active = true;
                s->pads[pidx].mon_sig_idx = (uint8_t)idx++;
                bool out_val = s->pads[pidx].in_level;
                if (init_lvls->len > 0) {
                    g_string_append_c(init_lvls, ',');
                }
                g_string_append(init_lvls, out_val ? "true" : "false");
            }
            int64_t now_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            gchar *resp =
                g_strdup_printf("{\"Res\":{\"Ok\":{\"GpioMonitoring\":{"
                                "\"Start\":{\"resp\":{\"timestamp\":%" PRId64
                                ",\"initial_levels\":[%s]}}}}}}",
                                now_ns, init_lvls->str);
            ot_proxy_send_response(s, resp);
            g_free(resp);
            g_string_free(init_lvls, TRUE);
            return;
        }
        if (qdict_haskey(cmd_dict, "Read")) {
            if (s->mon_overflow) {
                ot_proxy_send_error(s, "Buffer overrun");
                return;
            }

            QDict *rd = qdict_get_qdict(cmd_dict, "Read");
            bool cont = qdict_get_try_bool(rd, "continue_monitoring", true);
            int64_t now_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

            GString *ev_str = g_string_new("");
            for (unsigned i = 0; i < s->mon_events->len; i++) {
                OtProxyMonEvent *ev =
                    &g_array_index(s->mon_events, OtProxyMonEvent, i);
                if (ev_str->len > 0) {
                    g_string_append_c(ev_str, ',');
                }
                g_string_append_printf(ev_str,
                                       "{\"signal_index\":%u,\"edge\":\"%s\","
                                       "\"timestamp\":%" PRIu64 "}",
                                       (unsigned)ev->signal_index,
                                       ev->edge ? "Rising" : "Falling",
                                       ev->timestamp);
            }
            gchar *resp = g_strdup_printf(
                "{\"Res\":{\"Ok\":{\"GpioMonitoring\":{\"Read\":{\"resp\":{"
                "\"events\":[%s],\"timestamp\":%" PRId64 "}}}}}}",
                ev_str->str, now_ns);
            ot_proxy_send_response(s, resp);
            g_free(resp);
            g_string_free(ev_str, TRUE);

            if (!cont) {
                ot_proxy_mon_stop(s);
            } else {
                g_array_set_size(s->mon_events, 0);
            }
            return;
        }
    }
    ot_proxy_send_error(s, "Unknown GpioMonitoring command");
}

static void ot_proxy_json_emit(void *opaque, QObject *obj, Error *err)
{
    OtProxyState *s = opaque;

    if (err) {
        error_free(err);
        return;
    }
    if (!obj) {
        return;
    }

    QDict *root = qobject_to(QDict, obj);
    if (!root) {
        qobject_unref(obj);
        return;
    }

    QObject *req_obj = qdict_get(root, "Req");
    if (!req_obj) {
        ot_proxy_send_error(s, "Missing Req in request");
        qobject_unref(obj);
        return;
    }

    if (icount_enabled()) {
        icount_account_warp_timer();
        qemu_clock_run_timers(QEMU_CLOCK_VIRTUAL);
    }

    if (qobject_type(req_obj) == QTYPE_QSTRING) {
        const char *req_str = qstring_get_str(qobject_to(QString, req_obj));
        if (strcmp(req_str, "GetCapabilities") == 0) {
            trace_ot_proxy_cmd(s->ot_id, "GetCapabilities");
            gchar *resp =
                g_strdup_printf("{\"Res\":{\"Ok\":{\"GetCapabilities\":{"
                                "\"capabilities\":{\"bits\":%u}}}}}",
                                OT_PROXY_CAPABILITIES);
            ot_proxy_send_response(s, resp);
            g_free(resp);
        } else if (strcmp(req_str, "ApplyDefaultConfiguration") == 0) {
            trace_ot_proxy_cmd(s->ot_id, "ApplyDefaultConfiguration");
            ot_proxy_send_response(
                s, "{\"Res\":{\"Ok\":\"ApplyDefaultConfiguration\"}}");
        } else {
            ot_proxy_send_error(s, "Unsupported scalar request '%s'", req_str);
        }
    } else if (qobject_type(req_obj) == QTYPE_QDICT) {
        QDict *req_dict = qobject_to(QDict, req_obj);
        if (qdict_haskey(req_dict, "Proxy")) {
            trace_ot_proxy_cmd(s->ot_id, "Proxy");
            ot_proxy_handle_proxy(s, qdict_get(req_dict, "Proxy"));
        } else if (qdict_haskey(req_dict, "Gpio")) {
            trace_ot_proxy_cmd(s->ot_id, "Gpio");
            ot_proxy_handle_gpio(s, qdict_get_qdict(req_dict, "Gpio"));
        } else if (qdict_haskey(req_dict, "GpioMonitoring")) {
            trace_ot_proxy_cmd(s->ot_id, "GpioMonitoring");
            ot_proxy_handle_gpio_monitoring(s,
                                            qdict_get_qdict(req_dict,
                                                            "GpioMonitoring"));
        } else {
            ot_proxy_send_error(s, "Unsupported request category");
        }
    } else {
        ot_proxy_send_error(s, "Invalid Req type");
    }

    if (icount_enabled()) {
        icount_start_warp_timer();
    }
    qobject_unref(obj);
}

static int ot_proxy_chr_can_receive(void *opaque)
{
    (void)opaque;
    return 1024;
}

static void ot_proxy_chr_receive(void *opaque, const uint8_t *buf, int size)
{
    OtProxyState *s = opaque;
    json_message_parser_feed(&s->parser, (const char *)buf, size);
}

static void ot_proxy_chr_event(void *opaque, QEMUChrEvent event)
{
    OtProxyState *s = opaque;
    switch (event) {
    case CHR_EVENT_OPENED:
        break;
    case CHR_EVENT_CLOSED:
        json_message_parser_destroy(&s->parser);
        json_message_parser_init(&s->parser, ot_proxy_json_emit, s, NULL);
        ot_proxy_mon_stop(s);
        s->mon_overflow = false;
        break;
    default:
        break;
    }
}

static void ot_proxy_realize(DeviceState *dev, Error **errp)
{
    OtProxyState *s = OT_PROXY(dev);
    (void)errp;

    g_assert(s->version < OT_PAD_RING_VERSION_COUNT);

    if (!s->ot_id) {
        s->ot_id = g_strdup(TYPE_OT_PROXY);
    }

    OtPadRingClass *prc =
        OT_PAD_RING_CLASS(object_class_by_name(TYPE_OT_PAD_RING));
    g_assert(prc);
    s->pad_defs = prc->pad_defs[s->version];
    s->pad_count = prc->pad_counts[s->version];

    s->pad_map = g_hash_table_new(g_str_hash, g_str_equal);
    for (unsigned i = 0; i < s->pad_count; i++) {
        g_hash_table_insert(s->pad_map, (gpointer)s->pad_defs[i].name,
                            GINT_TO_POINTER((int)i + 1));
    }

    s->pads = g_new0(OtProxyPadSlot, s->pad_count);
    for (unsigned i = 0; i < s->pad_count; i++) {
        s->pads[i].mode = OT_PROXY_PAD_MODE_INPUT;
        s->pads[i].pull = OT_PAD_PULL_NONE;
        s->pads[i].out_level = false;
        s->pads[i].in_level =
            (s->pad_defs[i].default_chip_pull == OT_PAD_PULL_UP);
    }

    qdev_init_gpio_in_named(dev, &ot_proxy_pad_in_irq, OT_PROXY_PAD_IN,
                            (int)s->pad_count);

    s->pad_out = g_new0(IbexIRQ, s->pad_count);
    ibex_qdev_init_irqs_default(OBJECT(dev), s->pad_out, OT_PROXY_PAD_OUT,
                                s->pad_count, -1);

    s->pad_attr = g_new0(IbexIRQ, s->pad_count);
    ibex_qdev_init_irqs_default(OBJECT(dev), s->pad_attr, OT_PROXY_PAD_ATTR,
                                s->pad_count, 0);

    json_message_parser_init(&s->parser, ot_proxy_json_emit, s, NULL);
    s->mon_events = g_array_new(FALSE, FALSE, sizeof(OtProxyMonEvent));

    if (qemu_chr_fe_backend_connected(&s->chr)) {
        qemu_chr_fe_set_handlers(&s->chr, ot_proxy_chr_can_receive,
                                 ot_proxy_chr_receive, ot_proxy_chr_event, NULL,
                                 s, NULL, true);
    }
}

static void ot_proxy_unrealize(DeviceState *dev)
{
    OtProxyState *s = OT_PROXY(dev);

    json_message_parser_destroy(&s->parser);
    g_array_free(s->mon_events, TRUE);
    g_hash_table_destroy(s->pad_map);
    g_free(s->pads);
    g_free(s->pad_out);
    g_free(s->pad_attr);
}

static const Property ot_proxy_properties[] = {
    DEFINE_PROP_STRING(OT_COMMON_DEV_ID, OtProxyState, ot_id),
    DEFINE_PROP_UINT8("version", OtProxyState, version, OT_PAD_RING_VERSION_EG),
    DEFINE_PROP_CHR("chardev", OtProxyState, chr),
};

static void ot_proxy_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    (void)data;

    dc->realize = &ot_proxy_realize;
    dc->unrealize = &ot_proxy_unrealize;
    device_class_set_props(dc, ot_proxy_properties);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo ot_proxy_info = {
    .name = TYPE_OT_PROXY,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(OtProxyState),
    .class_init = &ot_proxy_class_init,
    .class_size = sizeof(OtProxyClass),
};

static void ot_proxy_register_types(void)
{
    type_register_static(&ot_proxy_info);
}

type_init(ot_proxy_register_types);
