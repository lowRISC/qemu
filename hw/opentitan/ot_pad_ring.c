/*
 * QEMU OpenTitan Unified Pad Ring Device
 *
 * Copyright (c) 2025-2026 lowRISC contributors.
 *
 * Author(s):
 *  Emmanuel Blot <eblot@rivosinc.com>
 *  Alex Jones <alex.jones@lowrisc.org>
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
#include "hw/opentitan/ot_common.h"
#include "hw/opentitan/ot_pad_ring.h"
#include "hw/qdev-properties.h"
#include "hw/riscv/ibex_irq.h"
#include "trace.h"

typedef enum OtPadMode {
    OT_PAD_MODE_INPUT,
    OT_PAD_MODE_PUSH_PULL,
    OT_PAD_MODE_OPEN_DRAIN,
} OtPadMode;

typedef struct OtPadEndpoint {
    OtPadMode mode;
    OtPadPull pull;
    bool level;
    bool invert;
    bool input_disable;
} OtPadEndpoint;

typedef struct OtPadSlot {
    OtPadEndpoint chip; /* Driven by OT_PAD_RING_OUT + ATTR */
    OtPadEndpoint host; /* Driven by OT_PAD_RING_EXT_IN + EXT_ATTR */
} OtPadSlot;

typedef enum OtWireStrength {
    OT_WIRE_DRIVE_LOW = -2, /* Strong 0 */
    OT_WIRE_PULL_LOW = -1, /* Weak 0 */
    OT_WIRE_HIZ = 0, /* Undriven & unpulled (floating) */
    OT_WIRE_PULL_HIGH = +1, /* Weak 1 */
    OT_WIRE_DRIVE_HIGH = +2, /* Strong 1 */
} OtWireStrength;

struct OtPadRingState {
    DeviceState parent_obj;

    /* Properties */
    char *ot_id;
    uint8_t version;

    /* Pad definition & slots */
    const OtPadDef *pad_defs;
    unsigned pad_count;
    OtPadSlot *slots;

    /* Outbound lines to internal IP / pinmux / rstmgr */
    IbexIRQ *pad_in;
    /* Outbound lines to external board / proxy */
    IbexIRQ *pad_ext_out;

    /* Floating noise simulation */
    QEMUTimer *float_noise_timer;
};

static const OtPadDef OT_EG_PAD_DEFS[OT_EG_PAD_COUNT] = {
    [OT_EG_PAD_IOA0] = { "IOA0", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOA1] = { "IOA1", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOA2] = { "IOA2", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOA3] = { "IOA3", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOA4] = { "IOA4", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOA5] = { "IOA5", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOA6] = { "IOA6", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOA7] = { "IOA7", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOA8] = { "IOA8", OT_PAD_PULL_NONE },

    [OT_EG_PAD_IOB0] = { "IOB0", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOB1] = { "IOB1", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOB2] = { "IOB2", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOB3] = { "IOB3", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOB4] = { "IOB4", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOB5] = { "IOB5", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOB6] = { "IOB6", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOB7] = { "IOB7", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOB8] = { "IOB8", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOB9] = { "IOB9", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOB10] = { "IOB10", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOB11] = { "IOB11", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOB12] = { "IOB12", OT_PAD_PULL_NONE },

    [OT_EG_PAD_IOC0] = { "IOC0", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOC1] = { "IOC1", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOC2] = { "IOC2", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOC3] = { "IOC3", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOC4] = { "IOC4", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOC5] = { "IOC5", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOC6] = { "IOC6", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOC7] = { "IOC7", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOC8] = { "IOC8", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOC9] = { "IOC9", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOC10] = { "IOC10", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOC11] = { "IOC11", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOC12] = { "IOC12", OT_PAD_PULL_NONE },

    [OT_EG_PAD_IOR0] = { "IOR0", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOR1] = { "IOR1", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOR2] = { "IOR2", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOR3] = { "IOR3", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOR4] = { "IOR4", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOR5] = { "IOR5", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOR6] = { "IOR6", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOR7] = { "IOR7", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOR10] = { "IOR10", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOR11] = { "IOR11", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOR12] = { "IOR12", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOR13] = { "IOR13", OT_PAD_PULL_NONE },

    [OT_EG_PAD_USB_P] = { "USB_P", OT_PAD_PULL_NONE },
    [OT_EG_PAD_USB_N] = { "USB_N", OT_PAD_PULL_NONE },
    [OT_EG_PAD_SPI_HOST_D0] = { "SPI_HOST_D0", OT_PAD_PULL_NONE },
    [OT_EG_PAD_SPI_HOST_D1] = { "SPI_HOST_D1", OT_PAD_PULL_NONE },
    [OT_EG_PAD_SPI_HOST_D2] = { "SPI_HOST_D2", OT_PAD_PULL_NONE },
    [OT_EG_PAD_SPI_HOST_D3] = { "SPI_HOST_D3", OT_PAD_PULL_NONE },
    [OT_EG_PAD_SPI_DEV_D0] = { "SPI_DEV_D0", OT_PAD_PULL_NONE },
    [OT_EG_PAD_SPI_DEV_D1] = { "SPI_DEV_D1", OT_PAD_PULL_NONE },
    [OT_EG_PAD_SPI_DEV_D2] = { "SPI_DEV_D2", OT_PAD_PULL_NONE },
    [OT_EG_PAD_SPI_DEV_D3] = { "SPI_DEV_D3", OT_PAD_PULL_NONE },
    [OT_EG_PAD_IOR8] = { "IOR8", OT_PAD_PULL_UP },
    [OT_EG_PAD_IOR9] = { "IOR9", OT_PAD_PULL_UP },
    [OT_EG_PAD_SPI_DEV_CLK] = { "SPI_DEV_CLK", OT_PAD_PULL_NONE },
    [OT_EG_PAD_SPI_DEV_CS_L] = { "SPI_DEV_CS_L", OT_PAD_PULL_UP },
    [OT_EG_PAD_SPI_HOST_CLK] = { "SPI_HOST_CLK", OT_PAD_PULL_NONE },
    [OT_EG_PAD_SPI_HOST_CS_L] = { "SPI_HOST_CS_L", OT_PAD_PULL_UP },

    [OT_EG_PAD_POR_N] = { "POR_N", OT_PAD_PULL_UP },
};

static const OtPadDef OT_DJ_PAD_DEFS[OT_DJ_PAD_COUNT] = {
    [OT_DJ_PAD_GPIO0] = { "GPIO0", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO1] = { "GPIO1", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO2] = { "GPIO2", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO3] = { "GPIO3", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO4] = { "GPIO4", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO5] = { "GPIO5", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO6] = { "GPIO6", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO7] = { "GPIO7", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO8] = { "GPIO8", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO9] = { "GPIO9", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO10] = { "GPIO10", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO11] = { "GPIO11", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO12] = { "GPIO12", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO13] = { "GPIO13", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO14] = { "GPIO14", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO15] = { "GPIO15", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO16] = { "GPIO16", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO17] = { "GPIO17", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO18] = { "GPIO18", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO19] = { "GPIO19", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO20] = { "GPIO20", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO21] = { "GPIO21", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO22] = { "GPIO22", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO23] = { "GPIO23", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO24] = { "GPIO24", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO25] = { "GPIO25", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO26] = { "GPIO26", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO27] = { "GPIO27", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO28] = { "GPIO28", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO29] = { "GPIO29", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO30] = { "GPIO30", OT_PAD_PULL_NONE },
    [OT_DJ_PAD_GPIO31] = { "GPIO31", OT_PAD_PULL_NONE },

    [OT_DJ_PAD_POR_N] = { "POR_N", OT_PAD_PULL_UP },
};

static int ot_pad_endpoint_strength(const OtPadEndpoint *ep)
{
    bool level = ep->level ^ ep->invert;
    if (ep->mode == OT_PAD_MODE_PUSH_PULL) {
        return level ? OT_WIRE_DRIVE_HIGH : OT_WIRE_DRIVE_LOW;
    }
    if (ep->mode == OT_PAD_MODE_OPEN_DRAIN && !level) {
        return OT_WIRE_DRIVE_LOW;
    }
    if (ep->pull == OT_PAD_PULL_UP) {
        return OT_WIRE_PULL_HIGH;
    }
    if (ep->pull == OT_PAD_PULL_DOWN) {
        return OT_WIRE_PULL_LOW;
    }
    return OT_WIRE_HIZ;
}

static bool ot_pad_eval(const OtPadEndpoint *self, const OtPadEndpoint *other)
{
    if (self->input_disable) {
        return self->invert;
    }
    int s_self = ot_pad_endpoint_strength(self);
    int s_other = ot_pad_endpoint_strength(other);
    int s_wire = s_self + s_other;
    bool raw;
    if (s_self == OT_WIRE_HIZ && s_other == OT_WIRE_HIZ) {
        raw = g_random_boolean();
    } else if (s_wire == 0) {
        raw = (s_self > 0);
    } else {
        raw = (s_wire > 0);
    }
    return raw ^ self->invert;
}

static void ot_pad_update(OtPadRingState *s, unsigned pad)
{
    OtPadSlot *slot = &s->slots[pad];

    /* Drive resolved output to external board / proxy */
    bool out_val = ot_pad_eval(&slot->host, &slot->chip);
    if (ibex_irq_set(&s->pad_ext_out[pad], (int)out_val)) {
        trace_ot_pad_ring_wire_change(s->ot_id, s->pad_defs[pad].name, out_val);
    }

    /* Drive resolved input to SoC */
    bool in_val = ot_pad_eval(&slot->chip, &slot->host);
    ibex_irq_set(&s->pad_in[pad], (int)in_val);
}

static void ot_pad_ring_float_noise_timer_cb(void *opaque)
{
    OtPadRingState *s = opaque;
    for (unsigned i = 0; i < s->pad_count; i++) {
        ot_pad_update(s, i);
    }
    timer_mod_ns(s->float_noise_timer,
                 qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 20000000LL);
}

static void ot_pad_endpoint_set_out(OtPadEndpoint *ep, int level)
{
    ep->level = (level != 0);
    if (ep->mode != OT_PAD_MODE_OPEN_DRAIN) {
        ep->mode = (level < 0) ? OT_PAD_MODE_INPUT : OT_PAD_MODE_PUSH_PULL;
    }
}

static void ot_pad_endpoint_set_attr(OtPadEndpoint *ep, uint32_t attr,
                                     OtPadPull default_pull)
{
    ep->invert = (attr & OT_PAD_ATTR_INVERT) != 0;
    ep->input_disable = (attr & OT_PAD_ATTR_INPUT_DISABLE) != 0;

    if (attr & (OT_PAD_ATTR_OD_EN | OT_PAD_ATTR_VIRTUAL_OD_EN)) {
        ep->mode = OT_PAD_MODE_OPEN_DRAIN;
    } else if (ep->mode == OT_PAD_MODE_OPEN_DRAIN) {
        ep->mode = ep->level ? OT_PAD_MODE_INPUT : OT_PAD_MODE_PUSH_PULL;
    }

    if (attr & OT_PAD_ATTR_PULL_EN) {
        ep->pull = (attr & OT_PAD_ATTR_PULL_SELECT) ? OT_PAD_PULL_UP :
                                                      OT_PAD_PULL_DOWN;
    } else {
        ep->pull = default_pull;
    }
}

static void ot_pad_ring_core_out_irq(void *opaque, int irq, int level)
{
    OtPadRingState *s = opaque;
    if (irq < 0 || irq >= (int)s->pad_count) {
        return;
    }

    trace_ot_pad_ring_core_out(s->ot_id, s->pad_defs[irq].name, level != 0);
    ot_pad_endpoint_set_out(&s->slots[irq].chip, level);
    ot_pad_update(s, (unsigned)irq);
}

static void ot_pad_ring_core_attr_irq(void *opaque, int irq, int level)
{
    OtPadRingState *s = opaque;
    if (irq < 0 || irq >= (int)s->pad_count) {
        return;
    }
    uint32_t attr = (uint32_t)level;

    trace_ot_pad_ring_core_attr(s->ot_id, s->pad_defs[irq].name, attr);
    ot_pad_endpoint_set_attr(&s->slots[irq].chip, attr,
                             s->pad_defs[irq].default_chip_pull);
    ot_pad_update(s, (unsigned)irq);
}

static void ot_pad_ring_ext_in_irq(void *opaque, int irq, int level)
{
    OtPadRingState *s = opaque;
    if (irq < 0 || irq >= (int)s->pad_count) {
        return;
    }

    ot_pad_endpoint_set_out(&s->slots[irq].host, level);
    ot_pad_update(s, (unsigned)irq);
}

static void ot_pad_ring_ext_attr_irq(void *opaque, int irq, int level)
{
    OtPadRingState *s = opaque;
    if (irq < 0 || irq >= (int)s->pad_count) {
        return;
    }

    ot_pad_endpoint_set_attr(&s->slots[irq].host, (uint32_t)level,
                             OT_PAD_PULL_NONE);
    ot_pad_update(s, (unsigned)irq);
}

static void ot_pad_ring_reset_enter(Object *obj, ResetType type)
{
    OtPadRingClass *c = OT_PAD_RING_GET_CLASS(obj);
    OtPadRingState *s = OT_PAD_RING(obj);

    trace_ot_pad_ring_reset(s->ot_id, "enter");

    if (c->parent_phases.enter) {
        c->parent_phases.enter(obj, type);
    }

    /* Force re-emission of pad_in IRQs in reset_hold; chip state follows pinmux
     * IRQs */
    for (unsigned i = 0; i < s->pad_count; i++) {
        s->pad_in[i].level = -1;
        if (type == RESET_TYPE_COLD) {
            s->pad_ext_out[i].level = -1;
        }
    }
}

static void ot_pad_ring_reset_hold(Object *obj, ResetType type)
{
    OtPadRingClass *c = OT_PAD_RING_GET_CLASS(obj);
    OtPadRingState *s = OT_PAD_RING(obj);

    trace_ot_pad_ring_reset(s->ot_id, "hold");

    if (c->parent_phases.hold) {
        c->parent_phases.hold(obj, type);
    }

    for (unsigned i = 0; i < s->pad_count; i++) {
        ot_pad_update(s, i);
    }
}

static void ot_pad_ring_realize(DeviceState *dev, Error **errp)
{
    OtPadRingState *s = OT_PAD_RING(dev);
    OtPadRingClass *c = OT_PAD_RING_GET_CLASS(dev);
    (void)errp;

    g_assert(s->version < OT_PAD_RING_VERSION_COUNT);

    s->pad_defs = c->pad_defs[s->version];
    s->pad_count = c->pad_counts[s->version];

    s->slots = g_new0(OtPadSlot, s->pad_count);
    for (unsigned i = 0; i < s->pad_count; i++) {
        s->slots[i].chip.mode = OT_PAD_MODE_INPUT;
        s->slots[i].chip.pull = s->pad_defs[i].default_chip_pull;
        s->slots[i].chip.level = true;
        s->slots[i].host.mode = OT_PAD_MODE_INPUT;
        s->slots[i].host.pull = OT_PAD_PULL_NONE;
        s->slots[i].host.level = true;
    }

    qdev_init_gpio_in_named(dev, &ot_pad_ring_core_out_irq, OT_PAD_RING_OUT,
                            (int)s->pad_count);
    qdev_init_gpio_in_named(dev, &ot_pad_ring_core_attr_irq, OT_PAD_RING_ATTR,
                            (int)s->pad_count);
    qdev_init_gpio_in_named(dev, &ot_pad_ring_ext_in_irq, OT_PAD_RING_EXT_IN,
                            (int)s->pad_count);
    qdev_init_gpio_in_named(dev, &ot_pad_ring_ext_attr_irq,
                            OT_PAD_RING_EXT_ATTR, (int)s->pad_count);

    s->pad_in = g_new0(IbexIRQ, s->pad_count);
    ibex_qdev_init_irqs_default(OBJECT(dev), s->pad_in, OT_PAD_RING_IN,
                                s->pad_count, -1);

    s->pad_ext_out = g_new0(IbexIRQ, s->pad_count);
    ibex_qdev_init_irqs_default(OBJECT(dev), s->pad_ext_out,
                                OT_PAD_RING_EXT_OUT, s->pad_count, -1);

    s->float_noise_timer =
        timer_new_ns(QEMU_CLOCK_VIRTUAL, ot_pad_ring_float_noise_timer_cb, s);

    timer_mod_ns(s->float_noise_timer,
                 qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 20000000LL);
}

int ot_pad_ring_find_pad(const OtPadRingState *s, const char *name)
{
    if (!s || !name) {
        return -1;
    }
    for (unsigned i = 0; i < s->pad_count; i++) {
        if (s->pad_defs[i].name && strcmp(s->pad_defs[i].name, name) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static void ot_pad_ring_unrealize(DeviceState *dev)
{
    OtPadRingState *s = OT_PAD_RING(dev);

    timer_free(s->float_noise_timer);
    g_free(s->slots);
    g_free(s->pad_in);
    g_free(s->pad_ext_out);
}

static const Property ot_pad_ring_properties[] = {
    DEFINE_PROP_STRING(OT_COMMON_DEV_ID, OtPadRingState, ot_id),
    DEFINE_PROP_UINT8("version", OtPadRingState, version,
                      OT_PAD_RING_VERSION_EG),
};

static void ot_pad_ring_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    (void)data;

    dc->realize = &ot_pad_ring_realize;
    dc->unrealize = &ot_pad_ring_unrealize;
    device_class_set_props(dc, ot_pad_ring_properties);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);

    ResettableClass *rc = RESETTABLE_CLASS(dc);
    OtPadRingClass *pc = OT_PAD_RING_CLASS(klass);
    pc->pad_defs[OT_PAD_RING_VERSION_EG] = OT_EG_PAD_DEFS;
    pc->pad_counts[OT_PAD_RING_VERSION_EG] = OT_EG_PAD_COUNT;
    pc->pad_defs[OT_PAD_RING_VERSION_DJ] = OT_DJ_PAD_DEFS;
    pc->pad_counts[OT_PAD_RING_VERSION_DJ] = OT_DJ_PAD_COUNT;

    resettable_class_set_parent_phases(rc, &ot_pad_ring_reset_enter,
                                       &ot_pad_ring_reset_hold, NULL,
                                       &pc->parent_phases);
}

static const TypeInfo ot_pad_ring_info = {
    .name = TYPE_OT_PAD_RING,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(OtPadRingState),
    .class_init = &ot_pad_ring_class_init,
    .class_size = sizeof(OtPadRingClass)
};

static void ot_pad_ring_register_types(void)
{
    type_register_static(&ot_pad_ring_info);
}

type_init(ot_pad_ring_register_types);
