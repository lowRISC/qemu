/*
 * QEMU OpenTitan Pattern Generator (PATTGEN) device
 *
 * Copyright lowRISC contributors.
 *
 * Licensed under the Apache License, Version 2.0, see LICENSE for details.
 * SPDX-License-Identifier: Apache-2.0
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "hw/opentitan/ot_alert.h"
#include "hw/opentitan/ot_common.h"
#include "hw/opentitan/ot_pattgen.h"
#include "hw/qdev-properties.h"
#include "hw/registerfields.h"
#include "hw/riscv/ibex_common.h"
#include "hw/riscv/ibex_irq.h"

#define PARAM_NUM_CHANNELS 2u
#define PARAM_NUM_IRQS     2u

/* clang-format off */
REG32(INTR_STATE, 0x00u)
REG32(INTR_ENABLE, 0x04u)
REG32(INTR_TEST, 0x08u)
REG32(ALERT_TEST, 0x0cu)
    FIELD(ALERT_TEST, FATAL_FAULT, 0u, 1u)
REG32(CTRL, 0x10u)
REG32(PREDIV_CH0, 0x14u)
REG32(DATA_CH0_0, 0x1cu)
REG32(SIZE, 0x2cu)
/* clang-format on */

#define R32_OFF(_r_) ((_r_) / sizeof(uint32_t))
#define R_LAST_REG   (R_SIZE)
#define REGS_COUNT   (R_LAST_REG + 1u)
#define REGS_SIZE    (REGS_COUNT * sizeof(uint32_t))

typedef struct {
    bool active;
    bool running;
    bool polarity;
    bool inactive_pcl;
    bool inactive_pda;
    uint32_t prediv;
    uint64_t data;
    uint32_t len;
    uint32_t reps;
    uint32_t step;
    uint32_t total_steps;
    int64_t start_ns;
} OtPattgenChan;

struct OtPattgenState {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    IbexIRQ irqs[PARAM_NUM_IRQS];
    IbexIRQ alert;
    IbexIRQ outputs[4];
    QEMUTimer *timer;

    uint32_t regs[REGS_COUNT];
    OtPattgenChan chan[PARAM_NUM_CHANNELS];
    bool pda[PARAM_NUM_CHANNELS];
    bool pcl[PARAM_NUM_CHANNELS];

    char *ot_id;
};

static void ot_pattgen_update_irqs(OtPattgenState *s)
{
    uint32_t state = s->regs[R_INTR_STATE] & s->regs[R_INTR_ENABLE];
    for (unsigned i = 0; i < PARAM_NUM_IRQS; i++) {
        ibex_irq_set(&s->irqs[i], (int)((state >> i) & 1u));
    }
}

static void ot_pattgen_latch_channel(OtPattgenState *s, unsigned c)
{
    OtPattgenChan *ch = &s->chan[c];
    uint32_t ctrl = s->regs[R_CTRL];
    ch->polarity = (bool)((ctrl >> (2u + c)) & 1u);
    ch->inactive_pcl = (bool)((ctrl >> (4u + 2u * c)) & 1u);
    ch->inactive_pda = (bool)((ctrl >> (5u + 2u * c)) & 1u);
    ch->prediv = s->regs[R_PREDIV_CH0 + c];
    uint64_t lo = s->regs[R_DATA_CH0_0 + 2u * c];
    uint64_t hi = s->regs[R_DATA_CH0_0 + 2u * c + 1u];
    ch->data = lo | (hi << 32);
    uint32_t size = s->regs[R_SIZE];
    ch->len = (size >> (c == 0u ? 0u : 16u)) & 0x3fu;
    ch->reps = (size >> (c == 0u ? 6u : 22u)) & 0x3ffu;
}

static bool ot_pattgen_get_pin_level(OtPattgenState *s, unsigned pin_idx)
{
    if (!s || pin_idx >= 4u) {
        return false;
    }
    return (pin_idx & 1u) ? s->pcl[pin_idx >> 1u] : s->pda[pin_idx >> 1u];
}

static void ot_pattgen_update_outputs(OtPattgenState *s)
{
    for (unsigned i = 0; i < 4u; i++) {
        ibex_irq_set(&s->outputs[i], (int)ot_pattgen_get_pin_level(s, i));
    }
}

static int64_t ot_pattgen_chan_step_ns(const OtPattgenChan *ch, uint32_t step)
{
    uint64_t delta_ns =
        ((uint64_t)step * ((uint64_t)ch->prediv + 1ULL) * 1000000000ULL) /
        6000000ULL;
    return ch->start_ns + (int64_t)MAX(delta_ns, (uint64_t)step * 100ULL);
}

static void ot_pattgen_schedule_timer(OtPattgenState *s)
{
    int64_t next_ns = INT64_MAX;
    for (unsigned c = 0; c < PARAM_NUM_CHANNELS; c++) {
        const OtPattgenChan *ch = &s->chan[c];
        if (ch->running && ch->step < ch->total_steps) {
            int64_t t_ns = ot_pattgen_chan_step_ns(ch, ch->step + 1u);
            next_ns = MIN(next_ns, t_ns);
        }
    }
    if (next_ns != INT64_MAX) {
        timer_mod_ns(s->timer, next_ns);
    } else {
        timer_del(s->timer);
    }
}

static void ot_pattgen_timer_cb(void *opaque)
{
    OtPattgenState *s = OT_PATTGEN(opaque);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint32_t done_mask = 0;

    for (unsigned c = 0; c < PARAM_NUM_CHANNELS; c++) {
        OtPattgenChan *ch = &s->chan[c];
        if (!ch->running || ch->step >= ch->total_steps) {
            continue;
        }
        int64_t t_ns = ot_pattgen_chan_step_ns(ch, ch->step + 1u);
        if (t_ns <= now) {
            ch->step++;
            if (ch->step < ch->total_steps) {
                bool pcl_int = (ch->step & 1u) != 0;
                s->pcl[c] = ch->polarity ? !pcl_int : pcl_int;
                unsigned bit_idx = (ch->step / 2u) % (ch->len + 1u);
                s->pda[c] = (bool)((ch->data >> bit_idx) & 1u);
            } else {
                ch->running = false;
                ch->active = false;
                s->pcl[c] = ch->inactive_pcl;
                s->pda[c] = ch->inactive_pda;
                done_mask |= (1u << c);
            }
        }
    }

    ot_pattgen_update_outputs(s);

    if (done_mask) {
        s->regs[R_INTR_STATE] |= done_mask;
        ot_pattgen_update_irqs(s);
    }

    ot_pattgen_schedule_timer(s);
}

static bool ot_pattgen_accepts(void *opaque, hwaddr addr, unsigned size,
                               bool is_write, MemTxAttrs attrs)
{
    (void)opaque;
    (void)attrs;
    hwaddr reg = R32_OFF(addr);
    uint8_t reg_be = (uint8_t)(((1u << size) - 1u) << (addr & 0x3u));
    uint8_t permit = (reg >= R_PREDIV_CH0) ? 0xfu : 0x1u;
    return reg < REGS_COUNT && (!is_write || (permit & ~reg_be) == 0u);
}

static uint64_t ot_pattgen_read(void *opaque, hwaddr addr, unsigned size)
{
    OtPattgenState *s = opaque;
    (void)size;
    hwaddr reg = R32_OFF(addr);
    if (reg == R_INTR_TEST || reg == R_ALERT_TEST) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "%s: W/O register 0x%02" HWADDR_PRIx "\n", __func__,
                      addr);
        return 0;
    }
    return s->regs[reg];
}

static void ot_pattgen_write(void *opaque, hwaddr addr, uint64_t val64,
                             unsigned size)
{
    OtPattgenState *s = opaque;
    (void)size;
    uint32_t val32 = (uint32_t)val64;
    hwaddr reg = R32_OFF(addr);

    switch (reg) {
    case R_INTR_STATE:
        s->regs[R_INTR_STATE] &= ~(val32 & 0x3u);
        ot_pattgen_update_irqs(s);
        break;
    case R_INTR_ENABLE:
        s->regs[R_INTR_ENABLE] = val32 & 0x3u;
        ot_pattgen_update_irqs(s);
        break;
    case R_INTR_TEST:
        s->regs[R_INTR_STATE] |= (val32 & 0x3u);
        ot_pattgen_update_irqs(s);
        break;
    case R_ALERT_TEST:
        if (val32 & R_ALERT_TEST_FATAL_FAULT_MASK) {
            ibex_irq_set(&s->alert, 1);
            ibex_irq_set(&s->alert, 0);
        }
        break;
    case R_CTRL:
        val32 &= 0xffu;
        /* fall through */
    default: {
        uint32_t old_ctrl = s->regs[R_CTRL];
        s->regs[reg] = val32;

        for (unsigned c = 0; c < PARAM_NUM_CHANNELS; c++) {
            bool was_en = (bool)((old_ctrl >> c) & 1u);
            bool now_en = (bool)((s->regs[R_CTRL] >> c) & 1u);
            if (!now_en) {
                s->chan[c].running = false;
                ot_pattgen_latch_channel(s, c);
                if (s->chan[c].active) {
                    s->pda[c] = (bool)(s->chan[c].data & 1u);
                    s->pcl[c] = s->chan[c].polarity;
                } else {
                    s->pda[c] = s->chan[c].inactive_pda;
                    s->pcl[c] = s->chan[c].inactive_pcl;
                }
            } else if (!was_en && now_en) {
                ot_pattgen_latch_channel(s, c);
                s->chan[c].active = true;
                s->chan[c].running = true;
                s->chan[c].step = 0u;
                s->chan[c].total_steps =
                    2u * (s->chan[c].len + 1u) * (s->chan[c].reps + 1u);
                s->chan[c].start_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
                s->pda[c] = (bool)(s->chan[c].data & 1u);
                s->pcl[c] = s->chan[c].polarity;
            }
        }

        ot_pattgen_update_outputs(s);
        ot_pattgen_schedule_timer(s);
        break;
    }
    }
}

static const MemoryRegionOps ot_pattgen_regs_ops = {
    .read = &ot_pattgen_read,
    .write = &ot_pattgen_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl = {
        .min_access_size = 4u,
        .max_access_size = 4u,
    },
    .valid = {
        .min_access_size = 1u,
        .max_access_size = 4u,
        .accepts = &ot_pattgen_accepts,
    },
};

static const Property ot_pattgen_properties[] = {
    DEFINE_PROP_STRING(OT_COMMON_DEV_ID, OtPattgenState, ot_id),
};

static void ot_pattgen_reset(DeviceState *dev)
{
    OtPattgenState *s = OT_PATTGEN(dev);

    timer_del(s->timer);
    memset(s->regs, 0, sizeof(s->regs));
    memset(s->chan, 0, sizeof(s->chan));
    for (unsigned c = 0; c < PARAM_NUM_CHANNELS; c++) {
        s->pda[c] = false;
        s->pcl[c] = false;
    }
    ot_pattgen_update_irqs(s);
    ot_pattgen_update_outputs(s);
    ibex_irq_set(&s->alert, 0);
}

static void ot_pattgen_init(Object *obj)
{
    OtPattgenState *s = OT_PATTGEN(obj);

    memory_region_init_io(&s->mmio, obj, &ot_pattgen_regs_ops, s,
                          TYPE_OT_PATTGEN, REGS_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);

    for (unsigned i = 0; i < PARAM_NUM_IRQS; i++) {
        ibex_sysbus_init_irq(obj, &s->irqs[i]);
    }
    ibex_qdev_init_irq(obj, &s->alert, OT_DEVICE_ALERT);
    ibex_qdev_init_irqs_default(obj, s->outputs, OT_PATTGEN_OUTPUT, 4u, -1);

    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, &ot_pattgen_timer_cb, s);
}

static void ot_pattgen_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    (void)data;

    device_class_set_legacy_reset(dc, &ot_pattgen_reset);
    device_class_set_props(dc, ot_pattgen_properties);
}

static const TypeInfo ot_pattgen_info = {
    .name = TYPE_OT_PATTGEN,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(OtPattgenState),
    .instance_init = &ot_pattgen_init,
    .class_init = &ot_pattgen_class_init,
};

static void ot_pattgen_register_types(void)
{
    type_register_static(&ot_pattgen_info);
}

type_init(ot_pattgen_register_types);
