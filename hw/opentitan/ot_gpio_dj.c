/*
 * QEMU OpenTitan Darjeeling GPIO device
 *
 * Copyright (c) 2023-2025 Rivos, Inc.
 *
 * Author(s):
 *  Samuel Ortiz <sameo@rivosinc.com>
 *  Emmanuel Blot <eblot@rivosinc.com>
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
#include "qemu/typedefs.h"
#include "hw/opentitan/ot_alert.h"
#include "hw/opentitan/ot_common.h"
#include "hw/opentitan/ot_gpio_dj.h"
#include "hw/qdev-properties.h"
#include "hw/registerfields.h"
#include "hw/riscv/ibex_common.h"
#include "hw/riscv/ibex_irq.h"
#include "hw/sysbus.h"
#include "trace.h"

#define PARAM_NUM_ALERTS 1u
#define PARAM_NUM_IO     32u

/* clang-format off */
REG32(INTR_STATE, 0x0u)
REG32(INTR_ENABLE, 0x4u)
REG32(INTR_TEST, 0x8u)
REG32(ALERT_TEST, 0xcu)
    FIELD(ALERT_TEST, FATAL_FAULT_ERR, 0u, 1u)
REG32(DATA_IN, 0x10u)
REG32(HW_STRAPS_DATA_IN_VALID, 0x14u)
    FIELD(HW_STRAPS_DATA_IN_VALID, VALID, 0u, 1u)
REG32(HW_STRAPS_DATA_IN, 0x18u)
REG32(DIRECT_OUT, 0x1cu)
REG32(MASKED_OUT_LOWER, 0x20u)
    SHARED_FIELD(MASKED_VALUE, 0u, 16u)
    SHARED_FIELD(MASKED_MASK, 16u, 16u)
REG32(MASKED_OUT_UPPER, 0x24u)
REG32(DIRECT_OE, 0x28u)
REG32(MASKED_OE_LOWER, 0x2cu)
REG32(MASKED_OE_UPPER, 0x30u)
REG32(INTR_CTRL_EN_RISING, 0x34u)
REG32(INTR_CTRL_EN_FALLING, 0x38u)
REG32(INTR_CTRL_EN_LVLHIGH, 0x3cu)
REG32(INTR_CTRL_EN_LVLLOW, 0x40u)
REG32(CTRL_EN_INPUT_FILTER, 0x44u)
/* clang-format on */

#define R32_OFF(_r_) ((_r_) / sizeof(uint32_t))

#define R_LAST_REG (R_CTRL_EN_INPUT_FILTER)
#define REGS_COUNT (R_LAST_REG + 1u)
#define REGS_SIZE  (REGS_COUNT * sizeof(uint32_t))
#define REG_NAME(_reg_) \
    ((((_reg_) < REGS_COUNT) && REG_NAMES[_reg_]) ? REG_NAMES[_reg_] : "?")

#define ALERT_TEST_MASK (R_ALERT_TEST_FATAL_FAULT_ERR_MASK)

#define REG_NAME_ENTRY(_reg_) [R_##_reg_] = stringify(_reg_)

static const char *REG_NAMES[REGS_COUNT] = {
    REG_NAME_ENTRY(INTR_STATE),
    REG_NAME_ENTRY(INTR_ENABLE),
    REG_NAME_ENTRY(INTR_TEST),
    REG_NAME_ENTRY(ALERT_TEST),
    REG_NAME_ENTRY(DATA_IN),
    REG_NAME_ENTRY(HW_STRAPS_DATA_IN_VALID),
    REG_NAME_ENTRY(HW_STRAPS_DATA_IN),
    REG_NAME_ENTRY(DIRECT_OUT),
    REG_NAME_ENTRY(MASKED_OUT_LOWER),
    REG_NAME_ENTRY(MASKED_OUT_UPPER),
    REG_NAME_ENTRY(DIRECT_OE),
    REG_NAME_ENTRY(MASKED_OE_LOWER),
    REG_NAME_ENTRY(MASKED_OE_UPPER),
    REG_NAME_ENTRY(INTR_CTRL_EN_RISING),
    REG_NAME_ENTRY(INTR_CTRL_EN_FALLING),
    REG_NAME_ENTRY(INTR_CTRL_EN_LVLHIGH),
    REG_NAME_ENTRY(INTR_CTRL_EN_LVLLOW),
    REG_NAME_ENTRY(CTRL_EN_INPUT_FILTER),
};
#undef REG_NAME_ENTRY

struct OtGpioDjState {
    SysBusDevice parent_obj;

    IbexIRQ *irqs;
    IbexIRQ *gpos;
    IbexIRQ alert;

    MemoryRegion mmio;

    uint32_t regs[REGS_COUNT];
    uint32_t data_out; /* output data */
    uint32_t data_oe; /* output enable */

    bool log_en; /* trace enable */

    char *ot_id;
    char *log_id;
};

struct OtGpioDjClass {
    SysBusDeviceClass parent_class;
    ResettablePhases parent_phases;
};

static void ot_gpio_dj_update_irqs(OtGpioDjState *s)
{
    uint32_t level = s->regs[R_INTR_STATE] & s->regs[R_INTR_ENABLE];
    if (s->log_en) {
        trace_ot_gpio_irqs(s->ot_id, s->regs[R_INTR_STATE],
                           s->regs[R_INTR_ENABLE], level);
    }
    for (unsigned ix = 0; ix < PARAM_NUM_IO; ix++) {
        ibex_irq_set(&s->irqs[ix], (int)((level >> ix) & 0x1u));
    }
}

static void ot_gpio_dj_update_intr_level(OtGpioDjState *s)
{
    uint32_t intr_state = 0;

    intr_state |= s->regs[R_INTR_CTRL_EN_LVLLOW] & ~s->regs[R_DATA_IN];
    intr_state |= s->regs[R_INTR_CTRL_EN_LVLHIGH] & s->regs[R_DATA_IN];

    s->regs[R_INTR_STATE] |= intr_state;
}

static void ot_gpio_dj_update_intr_edge(OtGpioDjState *s, uint32_t prev)
{
    uint32_t change = prev ^ s->regs[R_DATA_IN];
    uint32_t rising = change & s->regs[R_DATA_IN];
    uint32_t falling = change & ~s->regs[R_DATA_IN];

    uint32_t intr_state = 0;

    intr_state |= s->regs[R_INTR_CTRL_EN_RISING] & rising;
    intr_state |= s->regs[R_INTR_CTRL_EN_FALLING] & falling;

    s->regs[R_INTR_STATE] |= intr_state;
}

static void ot_gpio_dj_update_data_out(OtGpioDjState *s)
{
    for (unsigned ix = 0; ix < PARAM_NUM_IO; ix++) {
        unsigned bit = 1u << ix;
        int level = (s->data_oe & bit) ? (int)(bool)(s->data_out & bit) : -1;
        if (level != ibex_irq_get_level(&s->gpos[ix]) && s->log_en) {
            trace_ot_gpio_out_update_line_bool(s->ot_id, ix, level);
        }
        ibex_irq_set(&s->gpos[ix], level);
    }
}

static void ot_gpio_dj_strap_en(void *opaque, int no, int level)
{
    OtGpioDjState *s = opaque;

    g_assert(no == 0);

    if (level) {
        s->regs[R_HW_STRAPS_DATA_IN] = s->regs[R_DATA_IN];
        s->regs[R_HW_STRAPS_DATA_IN_VALID] =
            R_HW_STRAPS_DATA_IN_VALID_VALID_MASK;
    }

    if (s->log_en) {
        trace_ot_gpio_strap_en(s->ot_id, no, (bool)level,
                               s->regs[R_HW_STRAPS_DATA_IN]);
    }
}

static void ot_gpio_dj_in_change(void *opaque, int no, int level)
{
    OtGpioDjState *s = opaque;

    g_assert(no >= 0 && no < PARAM_NUM_IO);

    uint32_t prev = s->regs[R_DATA_IN];
    uint32_t bit = 1u << no;
    if (level != 0) {
        s->regs[R_DATA_IN] |= bit;
    } else {
        s->regs[R_DATA_IN] &= ~bit;
    }

    ot_gpio_dj_update_intr_level(s);
    ot_gpio_dj_update_intr_edge(s, prev);
    ot_gpio_dj_update_irqs(s);
}

static uint64_t ot_gpio_dj_read(void *opaque, hwaddr addr, unsigned size)
{
    OtGpioDjState *s = opaque;
    (void)size;
    uint32_t val32;

    hwaddr reg = R32_OFF(addr);

    switch (reg) {
    case R_INTR_STATE:
    case R_INTR_ENABLE:
    case R_DATA_IN:
    case R_DIRECT_OUT:
    case R_DIRECT_OE:
    case R_INTR_CTRL_EN_RISING:
    case R_INTR_CTRL_EN_FALLING:
    case R_INTR_CTRL_EN_LVLHIGH:
    case R_INTR_CTRL_EN_LVLLOW:
    case R_CTRL_EN_INPUT_FILTER:
    case R_HW_STRAPS_DATA_IN:
    case R_HW_STRAPS_DATA_IN_VALID:
        val32 = s->regs[reg];
        break;
    case R_MASKED_OUT_LOWER:
        val32 = s->data_out & MASKED_VALUE_MASK;
        break;
    case R_MASKED_OUT_UPPER:
        val32 = (s->data_out >> MASKED_MASK_SHIFT) & MASKED_VALUE_MASK;
        break;
    case R_MASKED_OE_LOWER:
        val32 = s->data_oe & MASKED_VALUE_MASK;
        break;
    case R_MASKED_OE_UPPER:
        val32 = (s->data_oe >> MASKED_MASK_SHIFT) & MASKED_VALUE_MASK;
        break;
    case R_INTR_TEST:
    case R_ALERT_TEST:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: %s: W/O register 0x%02x (%s)\n",
                      __func__, s->ot_id, (uint32_t)addr, REG_NAME(reg));
        val32 = 0;
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: %s: Bad offset 0x%02x\n", __func__,
                      s->ot_id, (uint32_t)addr);
        val32 = 0u;
        break;
    }

    uint32_t pc = ibex_get_current_pc();
    if (s->log_en) {
        trace_ot_gpio_io_read_out(s->ot_id, (uint32_t)addr, REG_NAME(reg),
                                  val32, pc);
    }

    return (uint64_t)val32;
};

static void ot_gpio_dj_write(void *opaque, hwaddr addr, uint64_t val64,
                             unsigned size)
{
    OtGpioDjState *s = opaque;
    (void)size;
    uint32_t val32 = (uint32_t)val64;
    uint32_t mask;

    hwaddr reg = R32_OFF(addr);

    uint32_t pc = ibex_get_current_pc();
    trace_ot_gpio_io_write(s->ot_id, (uint32_t)addr, REG_NAME(reg), val32, pc);

    switch (reg) {
    case R_INTR_STATE:
        s->regs[reg] &= ~val32; /* RW1C */
        ot_gpio_dj_update_irqs(s);
        break;
    case R_INTR_ENABLE:
        s->regs[reg] = val32;
        ot_gpio_dj_update_irqs(s);
        break;
    case R_INTR_TEST:
        s->regs[R_INTR_STATE] |= val32;
        ot_gpio_dj_update_irqs(s);
        break;
    case R_ALERT_TEST:
        val32 &= ALERT_TEST_MASK;
        ibex_irq_set(&s->alert, (int)(bool)val32);
        break;
    case R_DIRECT_OUT:
        s->regs[reg] = val32;
        s->data_out = val32;
        ot_gpio_dj_update_data_out(s);
        break;
    case R_DIRECT_OE:
        s->regs[reg] = val32;
        s->data_oe = val32;
        ot_gpio_dj_update_data_out(s);
        break;
    case R_MASKED_OUT_LOWER:
        s->regs[reg] = val32;
        mask = val32 >> MASKED_MASK_SHIFT;
        s->data_out &= ~mask;
        s->data_out |= val32 & mask;
        ot_gpio_dj_update_data_out(s);
        break;
    case R_MASKED_OUT_UPPER:
        s->regs[reg] = val32;
        mask = val32 & MASKED_MASK_MASK;
        s->data_out &= ~mask;
        s->data_out |= (val32 << MASKED_MASK_SHIFT) & mask;
        ot_gpio_dj_update_data_out(s);
        break;
    case R_MASKED_OE_LOWER:
        s->regs[reg] = val32;
        mask = val32 >> MASKED_MASK_SHIFT;
        s->data_oe &= ~mask;
        s->data_oe |= val32 & mask;
        ot_gpio_dj_update_data_out(s);
        break;
    case R_MASKED_OE_UPPER:
        s->regs[reg] = val32;
        mask = val32 & MASKED_MASK_MASK;
        s->data_oe &= ~mask;
        s->data_oe |= (val32 << MASKED_MASK_SHIFT) & mask;
        ot_gpio_dj_update_data_out(s);
        break;
    case R_INTR_CTRL_EN_RISING:
    case R_INTR_CTRL_EN_FALLING:
        s->regs[reg] = val32;
        break;
    case R_INTR_CTRL_EN_LVLHIGH:
    case R_INTR_CTRL_EN_LVLLOW:
        s->regs[reg] = val32;
        ot_gpio_dj_update_intr_level(s);
        ot_gpio_dj_update_irqs(s);
        break;
    case R_CTRL_EN_INPUT_FILTER:
        /* nothing can be done at QEMU level for sampling that fast */
        s->regs[reg] = val32;
        break;
    case R_DATA_IN:
    case R_HW_STRAPS_DATA_IN:
    case R_HW_STRAPS_DATA_IN_VALID:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: %s: R/O register 0x%02x (%s)\n",
                      __func__, s->ot_id, (uint32_t)addr, REG_NAME(reg));
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: %s: Bad offset 0x%02x\n", __func__,
                      s->ot_id, (uint32_t)addr);
        break;
    }
};

static const MemoryRegionOps ot_gpio_dj_regs_ops = {
    .read = &ot_gpio_dj_read,
    .write = &ot_gpio_dj_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 4u,
    .impl.max_access_size = 4u,
};

static const Property ot_gpio_dj_properties[] = {
    DEFINE_PROP_STRING(OT_COMMON_DEV_ID, OtGpioDjState, ot_id),
    DEFINE_PROP_STRING("log_id", OtGpioDjState, log_id),
};

static void ot_gpio_dj_reset_enter(Object *obj, ResetType type)
{
    OtGpioDjClass *c = OT_GPIO_DJ_GET_CLASS(obj);
    OtGpioDjState *s = OT_GPIO_DJ(obj);

    s->log_en = s->log_id ? !strcmp(s->ot_id, s->log_id) : true;

    if (s->log_en) {
        trace_ot_gpio_reset(s->ot_id, "> enter");
    }

    if (c->parent_phases.enter) {
        c->parent_phases.enter(obj, type);
    }

    memset(s->regs, 0, sizeof(s->regs));
    s->data_out = 0;
    s->data_oe = 0;

    ot_gpio_dj_update_data_out(s);
    ot_gpio_dj_update_irqs(s);
    ibex_irq_set(&s->alert, 0);

    if (s->log_en) {
        trace_ot_gpio_reset(s->ot_id, "< enter");
    }
}

static void ot_gpio_dj_init(Object *obj)
{
    OtGpioDjState *s = OT_GPIO_DJ(obj);

    memory_region_init_io(&s->mmio, obj, &ot_gpio_dj_regs_ops, s,
                          TYPE_OT_GPIO_DJ, REGS_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);

    s->irqs = g_new(IbexIRQ, PARAM_NUM_IO);
    s->gpos = g_new(IbexIRQ, PARAM_NUM_IO);
    for (unsigned ix = 0; ix < PARAM_NUM_IO; ix++) {
        ibex_sysbus_init_irq(obj, &s->irqs[ix]);
    }
    ibex_qdev_init_irqs_default(obj, s->gpos, OT_GPIO_OUT, PARAM_NUM_IO, -1);
    ibex_qdev_init_irq(obj, &s->alert, OT_DEVICE_ALERT);

    qdev_init_gpio_in_named(DEVICE(obj), &ot_gpio_dj_strap_en, OT_GPIO_STRAP_EN,
                            1);
    qdev_init_gpio_in_named(DEVICE(obj), &ot_gpio_dj_in_change, OT_GPIO_IN,
                            PARAM_NUM_IO);
}

static void ot_gpio_dj_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    (void)data;

    device_class_set_props(dc, ot_gpio_dj_properties);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);

    ResettableClass *rc = RESETTABLE_CLASS(dc);
    OtGpioDjClass *gc = OT_GPIO_DJ_CLASS(klass);
    resettable_class_set_parent_phases(rc, &ot_gpio_dj_reset_enter, NULL, NULL,
                                       &gc->parent_phases);
}

static const TypeInfo ot_gpio_dj_info = {
    .name = TYPE_OT_GPIO_DJ,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(OtGpioDjState),
    .instance_init = &ot_gpio_dj_init,
    .class_size = sizeof(OtGpioDjClass),
    .class_init = &ot_gpio_dj_class_init,
};

static void ot_gpio_dj_register_types(void)
{
    type_register_static(&ot_gpio_dj_info);
}

type_init(ot_gpio_dj_register_types);
