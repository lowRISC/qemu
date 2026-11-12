/*
 * QEMU OpenTitan EarlGrey PinMux device
 *
 * Copyright (c) 2024-2025 Rivos, Inc.
 *
 * Author(s):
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
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/typedefs.h"
#include "qom/object.h"
#include "hw/opentitan/ot_alert.h"
#include "hw/opentitan/ot_pinmux_eg.h"
#include "hw/opentitan/ot_rstmgr.h"
#include "hw/opentitan/ot_uart.h"
#include "hw/qdev-properties.h"
#include "hw/registerfields.h"
#include "hw/riscv/ibex_common.h"
#include "hw/riscv/ibex_irq.h"
#include "hw/sysbus.h"
#include "trace.h"

#define PARAM_N_MIO_PERIPH_IN  OT_PINMUX_EG_MIO_PERIPH_IN_COUNT
#define PARAM_N_MIO_PERIPH_OUT OT_PINMUX_EG_MIO_PERIPH_OUT_COUNT
#define PARAM_N_PERIPH_IN      OT_PINMUX_EG_PERIPH_IN_COUNT
#define PARAM_N_PERIPH_OUT     OT_PINMUX_EG_PERIPH_OUT_COUNT
#define PARAM_N_MIO_PADS       OT_PINMUX_EG_MIO_COUNT
#define PARAM_N_DIO_PADS       OT_PINMUX_EG_DIO_COUNT
#define PARAM_N_TOTAL_PADS     (PARAM_N_MIO_PADS + PARAM_N_DIO_PADS)
#define PARAM_N_WKUP_DETECT    8u
#define PARAM_NUM_ALERTS       1u
#define BIT_PACKED_STATUS_REG  1

#define REG_SIZE(_n_) ((_n_) * sizeof(uint32_t))

#ifdef BIT_PACKED_STATUS_REG
#define MIO_SLEEP_STATUS_COUNT    DIV_ROUND_UP(PARAM_N_MIO_PADS, 32u)
#define DIO_SLEEP_STATUS_COUNT    DIV_ROUND_UP(PARAM_N_DIO_PADS, 32u)
#define MIO_PAD_SLEEP_STATUS_REM  (PARAM_N_MIO_PADS & 31u)
#define DIO_PAD_SLEEP_STATUS_REM  (PARAM_N_DIO_PADS & 31u)
#define DIO_PAD_SLEEP_STATUS_MASK UINT32_MAX
#define MIO_PAD_SLEEP_STATUS_MASK UINT32_MAX
#else
#define MIO_SLEEP_STATUS_COUNT    PARAM_N_MIO_PADS
#define DIO_SLEEP_STATUS_COUNT    PARAM_N_DIO_PADS
#define MIO_PAD_SLEEP_STATUS_REM  0
#define DIO_PAD_SLEEP_STATUS_REM  0
#define DIO_PAD_SLEEP_STATUS_MASK 1u
#define MIO_PAD_SLEEP_STATUS_MASK 1u
#endif

/* clang-format off */
REG32(ALERT_TEST, 0x0u)
    FIELD(ALERT_TEST, FATAL_FAULT, 0u, 1u)
REG32(MIO_PERIPH_INSEL_REGWEN, A_ALERT_TEST + REG_SIZE(1u))
    FIELD(MIO_PERIPH_INSEL_REGWEN, EN, 0u, 1u)
REG32(MIO_PERIPH_INSEL,
      A_MIO_PERIPH_INSEL_REGWEN + REG_SIZE(PARAM_N_MIO_PERIPH_IN))
    FIELD(MIO_PERIPH_INSEL, IN, 0u, 6u)
REG32(MIO_OUTSEL_REGWEN,
      A_MIO_PERIPH_INSEL + REG_SIZE(PARAM_N_MIO_PERIPH_IN))
    FIELD(MIO_OUTSEL_REGWEN, EN, 0u, 1u)
REG32(MIO_OUTSEL,
      A_MIO_OUTSEL_REGWEN + REG_SIZE(PARAM_N_MIO_PADS))
    FIELD(MIO_OUTSEL, OUT, 0u, 7u)
REG32(MIO_PAD_ATTR_REGWEN,
      A_MIO_OUTSEL + REG_SIZE(PARAM_N_MIO_PADS))
    FIELD(MIO_PAD_ATTR_REGWEN, EN, 0u, 1u)
REG32(MIO_PAD_ATTR,
      A_MIO_PAD_ATTR_REGWEN + REG_SIZE(PARAM_N_MIO_PADS))
REG32(DIO_PAD_ATTR_REGWEN,
      A_MIO_PAD_ATTR + REG_SIZE(PARAM_N_MIO_PADS))
    FIELD(DIO_PAD_ATTR_REGWEN, EN, 0u, 1u)
REG32(DIO_PAD_ATTR,
      A_DIO_PAD_ATTR_REGWEN + REG_SIZE(PARAM_N_DIO_PADS))
REG32(MIO_PAD_SLEEP_STATUS,
      A_DIO_PAD_ATTR + REG_SIZE(PARAM_N_DIO_PADS))
REG32(MIO_PAD_SLEEP_REGWEN,
      A_MIO_PAD_SLEEP_STATUS + REG_SIZE(MIO_SLEEP_STATUS_COUNT))
    FIELD(MIO_PAD_SLEEP_REGWEN, EN, 0u, 1u)
REG32(MIO_PAD_SLEEP,
      A_MIO_PAD_SLEEP_REGWEN + REG_SIZE(PARAM_N_MIO_PADS))
    FIELD(MIO_PAD_SLEEP, EN, 0u, 1u)
REG32(MIO_PAD_SLEEP_MODE,
      A_MIO_PAD_SLEEP + REG_SIZE(PARAM_N_MIO_PADS))
    FIELD(MIO_PAD_SLEEP_MODE, OUT, 0u, 2u)
REG32(DIO_PAD_SLEEP_STATUS,
      A_MIO_PAD_SLEEP_MODE + REG_SIZE(PARAM_N_MIO_PADS))
REG32(DIO_PAD_SLEEP_REGWEN,
      A_DIO_PAD_SLEEP_STATUS + REG_SIZE(DIO_SLEEP_STATUS_COUNT))
    FIELD(DIO_PAD_SLEEP_REGWEN, EN, 0u, 1u)
REG32(DIO_PAD_SLEEP,
      A_DIO_PAD_SLEEP_REGWEN + REG_SIZE(PARAM_N_DIO_PADS))
    FIELD(DIO_PAD_SLEEP, EN, 0u, 1u)
REG32(DIO_PAD_SLEEP_MODE,
      A_DIO_PAD_SLEEP + REG_SIZE(PARAM_N_DIO_PADS))
    FIELD(DIO_PAD_SLEEP_MODE, OUT, 0u, 2u)
REG32(WKUP_DETECTOR_REGWEN,
     A_DIO_PAD_SLEEP_MODE + REG_SIZE(PARAM_N_DIO_PADS))
    FIELD(WKUP_DETECTOR_REGWEN, EN, 0u, 1u)
REG32(WKUP_DETECTOR,
      A_WKUP_DETECTOR_REGWEN + REG_SIZE(PARAM_N_WKUP_DETECT))
    FIELD(WKUP_DETECTOR, EN, 0u, 1u)
REG32(WKUP_DETECTOR_CFG,
      A_WKUP_DETECTOR + REG_SIZE(PARAM_N_WKUP_DETECT))
    FIELD(WKUP_DETECTOR_CFG, MODE, 0u, 3u)
    FIELD(WKUP_DETECTOR_CFG, FILTER, 3u, 1u)
    FIELD(WKUP_DETECTOR_CFG, MIODIO, 4u, 1u)
REG32(WKUP_DETECTOR_CNT_TH,
      A_WKUP_DETECTOR_CFG + REG_SIZE(PARAM_N_WKUP_DETECT))
    FIELD(WKUP_DETECTOR_CNT_TH, TH, 0u, 8u)
REG32(WKUP_DETECTOR_PADSEL,
      A_WKUP_DETECTOR_CNT_TH + REG_SIZE(PARAM_N_WKUP_DETECT))
    FIELD(WKUP_DETECTOR_PADSEL, SEL, 0u, 6u)
REG32(WKUP_CAUSE,
      A_WKUP_DETECTOR_PADSEL + REG_SIZE(PARAM_N_WKUP_DETECT))
/* clang-format on */

#define MIO_PAD_ATTR_MASK               0x0010008fu
#define DIO_PAD_ATTR_MASK               0x0010008fu
#define DIO_INPUT_STD_PAD_ATTR_MASK     0x0000008du
#define MIO_PAD_SLEEP_MODE_OUT_TIE_LOW  0x0u
#define MIO_PAD_SLEEP_MODE_OUT_TIE_HIGH 0x1u
#define MIO_PAD_SLEEP_MODE_OUT_HIGH_Z   0x2u
#define MIO_PAD_SLEEP_MODE_OUT_KEEP     0x3u
#define DIO_PAD_SLEEP_MODE_OUT_TIE_LOW  0x0u
#define DIO_PAD_SLEEP_MODE_OUT_TIE_HIGH 0x1u
#define DIO_PAD_SLEEP_MODE_OUT_HIGH_Z   0x2u
#define DIO_PAD_SLEEP_MODE_OUT_KEEP     0x3u
#define WKUP_DETECTOR_MODE_POSEDGE      0x0u
#define WKUP_DETECTOR_MODE_NEGEDGE      0x1u
#define WKUP_DETECTOR_MODE_EDGE         0x2u
#define WKUP_DETECTOR_MODE_TIMEDHIGH    0x3u
#define WKUP_DETECTOR_MODE_TIMEDLOW     0x4u
#define WKUP_CAUSE_MASK                 ((1u << PARAM_N_WKUP_DETECT) - 1u)
#define WKUP_DETECTOR_CFG_MASK \
    (R_WKUP_DETECTOR_CFG_MODE_MASK | R_WKUP_DETECTOR_CFG_FILTER_MASK | \
     R_WKUP_DETECTOR_CFG_MIODIO_MASK)

#define R32_OFF(_r_) ((_r_) / sizeof(uint32_t))
#define R_LAST_REG   (R_WKUP_CAUSE)
#define REGS_COUNT   (R_LAST_REG + 1u)
#define REGS_SIZE    0x1000u

typedef union {
    struct {
        uint32_t alert_test;
        uint32_t mio_periph_insel_regwen[PARAM_N_MIO_PERIPH_IN];
        uint32_t mio_periph_insel[PARAM_N_MIO_PERIPH_IN];
        uint32_t mio_outsel_regwen[PARAM_N_MIO_PADS];
        uint32_t mio_outsel[PARAM_N_MIO_PADS];
        uint32_t mio_pad_attr_regwen[PARAM_N_MIO_PADS];
        uint32_t mio_pad_attr[PARAM_N_MIO_PADS];
        uint32_t dio_pad_attr_regwen[PARAM_N_DIO_PADS];
        uint32_t dio_pad_attr[PARAM_N_DIO_PADS];
        uint32_t mio_pad_sleep_status[MIO_SLEEP_STATUS_COUNT];
        uint32_t mio_pad_sleep_regwen[PARAM_N_MIO_PADS];
        uint32_t mio_pad_sleep[PARAM_N_MIO_PADS];
        uint32_t mio_pad_sleep_mode[PARAM_N_MIO_PADS];
        uint32_t dio_pad_sleep_status[DIO_SLEEP_STATUS_COUNT];
        uint32_t dio_pad_sleep_regwen[PARAM_N_DIO_PADS];
        uint32_t dio_pad_sleep[PARAM_N_DIO_PADS];
        uint32_t dio_pad_sleep_mode[PARAM_N_DIO_PADS];
        uint32_t wkup_detector_regwen[PARAM_N_WKUP_DETECT];
        uint32_t wkup_detector[PARAM_N_WKUP_DETECT];
        uint32_t wkup_detector_cfg[PARAM_N_WKUP_DETECT];
        uint32_t wkup_detector_cnt_th[PARAM_N_WKUP_DETECT];
        uint32_t wkup_detector_padsel[PARAM_N_WKUP_DETECT];
        uint32_t wkup_cause;
    };
    uint32_t raw[REGS_COUNT];
} OtPinmuxEgStateRegs;

static_assert(sizeof(OtPinmuxEgStateRegs) == REGS_COUNT * sizeof(uint32_t),
              "OtPinmuxEgStateRegs size mismatch with MMIO register region");
static_assert(offsetof(OtPinmuxEgStateRegs, wkup_cause) ==
                  R_WKUP_CAUSE * sizeof(uint32_t),
              "OtPinmuxEgStateRegs layout mismatch with R_WKUP_CAUSE");

/*
 * Internal pad input selection indices (aligned with MIO_PERIPH_INSEL and
 * WKUP_DETECTOR_PADSEL):
 *   0      -> Constant 0
 *   1      -> Constant 1
 *   2..48  -> MIO pads (0..46)
 *   49..64 -> DIO pads (0..15)
 */
enum {
    INSEL_CONSTANT_ZERO = OT_PINMUX_EG_INSEL_CONSTANT_ZERO,
    INSEL_CONSTANT_ONE = OT_PINMUX_EG_INSEL_CONSTANT_ONE,
    INSEL_MIO_BEGIN = OT_PINMUX_EG_INSEL_MIO_OFFSET,
    INSEL_DIO_BEGIN = INSEL_MIO_BEGIN + PARAM_N_MIO_PADS,
    INSEL_TOTAL_COUNT = INSEL_MIO_BEGIN + PARAM_N_TOTAL_PADS,
};

struct OtPinmuxEgState {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    IbexIRQ alert;
    IbexIRQ wkup;
    IbexIRQ *periph_in;
    IbexIRQ *pad_out;
    IbexIRQ *pad_attr;
    int periph_out_level[PARAM_N_PERIPH_OUT];
    uint8_t pad_in_level[INSEL_TOTAL_COUNT];
    uint8_t wkup_in_level[PARAM_N_WKUP_DETECT];
    uint8_t latched_sleep_mode[PARAM_N_TOTAL_PADS];

    OtPinmuxEgStateRegs *regs;
};

struct OtPinmuxEgClass {
    SysBusDeviceClass parent_class;
    ResettablePhases parent_phases;
};

static bool
ot_pinmux_eg_is_pad_sleeping(const OtPinmuxEgState *s, unsigned pad_idx)
{
    if (pad_idx < PARAM_N_MIO_PADS) {
        return (bool)test_bit32(pad_idx, s->regs->mio_pad_sleep_status);
    }
    return (bool)test_bit32(pad_idx - PARAM_N_MIO_PADS,
                            s->regs->dio_pad_sleep_status);
}

static uint32_t
ot_pinmux_eg_get_pad_attr(const OtPinmuxEgState *s, unsigned pad_idx)
{
    if (pad_idx < PARAM_N_MIO_PADS) {
        return s->regs->mio_pad_attr[pad_idx];
    }
    return s->regs->dio_pad_attr[pad_idx - PARAM_N_MIO_PADS];
}

static uint32_t
ot_pinmux_eg_get_pad_outsel(const OtPinmuxEgState *s, unsigned pad_idx)
{
    if (pad_idx < PARAM_N_MIO_PADS) {
        /* mio_outsel is 7-bit (0..127); values >= 78 select High-Z in RTL */
        uint32_t sel = s->regs->mio_outsel[pad_idx];
        return (sel < PARAM_N_MIO_PERIPH_OUT) ? sel :
                                                OT_PINMUX_EG_PERIPH_OUT_HIGH_Z;
    }
    return PARAM_N_MIO_PERIPH_OUT + (pad_idx - PARAM_N_MIO_PADS);
}

static uint32_t
ot_pinmux_eg_get_periph_insel(const OtPinmuxEgState *s, unsigned periph_in)
{
    if (periph_in < PARAM_N_MIO_PERIPH_IN) {
        /* mio_periph_insel is 6-bit (0..63); values >= 49 select 0 in RTL */
        uint32_t sel = s->regs->mio_periph_insel[periph_in];
        return (sel < INSEL_DIO_BEGIN) ? sel : INSEL_CONSTANT_ZERO;
    }
    return INSEL_DIO_BEGIN + (periph_in - PARAM_N_MIO_PERIPH_IN);
}

static uint32_t
ot_pinmux_eg_get_wkup_insel(const OtPinmuxEgState *s, unsigned det_idx)
{
    bool is_dio = FIELD_EX32(s->regs->wkup_detector_cfg[det_idx],
                             WKUP_DETECTOR_CFG, MIODIO);
    uint32_t padsel = s->regs->wkup_detector_padsel[det_idx];
    if (is_dio) {
        return (padsel < PARAM_N_DIO_PADS) ? (INSEL_DIO_BEGIN + padsel) :
                                             INSEL_CONSTANT_ZERO;
    }
    return (padsel < INSEL_DIO_BEGIN) ? padsel : INSEL_CONSTANT_ZERO;
}

static void ot_pinmux_eg_eval_pad_out(OtPinmuxEgState *s, unsigned pad_idx)
{
    g_assert(pad_idx < PARAM_N_TOTAL_PADS);
    uint32_t attr = ot_pinmux_eg_get_pad_attr(s, pad_idx);
    bool sleep_active = ot_pinmux_eg_is_pad_sleeping(s, pad_idx);
    int level = -1;

    if (sleep_active) {
        switch (s->latched_sleep_mode[pad_idx]) {
        case 0u:
            level = 0;
            break;
        case 1u:
            level = 1;
            break;
        case 2u:
            level = -1;
            break;
        case 3u:
        default:
            level = ibex_irq_get_level(&s->pad_out[pad_idx]);
            break;
        }
    } else {
        uint32_t outsel = ot_pinmux_eg_get_pad_outsel(s, pad_idx);
        level = s->periph_out_level[outsel];
    }

    ibex_irq_set(&s->pad_out[pad_idx], level);
    ibex_irq_set(&s->pad_attr[pad_idx], (int)attr);
}

static void ot_pinmux_eg_update_all_pad_outs(OtPinmuxEgState *s)
{
    for (unsigned i = 0; i < PARAM_N_TOTAL_PADS; i++) {
        ot_pinmux_eg_eval_pad_out(s, i);
    }
}

static void ot_pinmux_eg_eval_periph_in(OtPinmuxEgState *s, unsigned periph_in)
{
    g_assert(periph_in < PARAM_N_PERIPH_IN);
    uint32_t insel = ot_pinmux_eg_get_periph_insel(s, periph_in);
    ibex_irq_set(&s->periph_in[periph_in], (int)s->pad_in_level[insel]);
}

static void ot_pinmux_eg_update_all_periph_ins(OtPinmuxEgState *s)
{
    for (unsigned i = 0; i < PARAM_N_PERIPH_IN; i++) {
        ot_pinmux_eg_eval_periph_in(s, i);
    }
}

static void ot_pinmux_eg_eval_wkup_detectors(OtPinmuxEgState *s)
{
    OtPinmuxEgStateRegs *regs = s->regs;
    for (unsigned i = 0; i < PARAM_N_WKUP_DETECT; i++) {
        uint32_t sel = ot_pinmux_eg_get_wkup_insel(s, i);
        int level = (int)s->pad_in_level[sel];
        int prev = (int)s->wkup_in_level[i];
        s->wkup_in_level[i] = (uint8_t)level;
        if (!(regs->wkup_detector[i] & R_WKUP_DETECTOR_EN_MASK)) {
            continue;
        }
        uint32_t mode = regs->wkup_detector_cfg[i] & 0x7u;
        bool match = false;
        switch (mode) {
        case WKUP_DETECTOR_MODE_POSEDGE:
        default:
            match = (prev == 0 && level == 1);
            break;
        case WKUP_DETECTOR_MODE_NEGEDGE:
            match = (prev == 1 && level == 0);
            break;
        case WKUP_DETECTOR_MODE_EDGE:
            match = (prev != level);
            break;
        case WKUP_DETECTOR_MODE_TIMEDHIGH:
            /* pinmux_wkup.sv:52, 65-68: cnt_eq_th ungated by cnt_en */
            match = (level == 1) || (regs->wkup_detector_cnt_th[i] == 0u);
            break;
        case WKUP_DETECTOR_MODE_TIMEDLOW:
            /* pinmux_wkup.sv:52, 69-72: cnt_eq_th ungated by cnt_en */
            match = (level == 0) || (regs->wkup_detector_cnt_th[i] == 0u);
            break;
        }
        if (match) {
            regs->wkup_cause |= (1u << i);
            ibex_irq_set(&s->wkup, 1);
        }
    }
}

static void ot_pinmux_eg_pad_in_irq(void *opaque, int irq, int level)
{
    OtPinmuxEgState *s = opaque;
    g_assert((unsigned)irq < PARAM_N_TOTAL_PADS);
    unsigned insel = INSEL_MIO_BEGIN + (unsigned)irq;

    s->pad_in_level[insel] = (uint8_t)(bool)level;

    for (unsigned p = 0; p < PARAM_N_PERIPH_IN; p++) {
        if (ot_pinmux_eg_get_periph_insel(s, p) == insel) {
            ot_pinmux_eg_eval_periph_in(s, p);
        }
    }
    ot_pinmux_eg_eval_wkup_detectors(s);
}

static void ot_pinmux_eg_periph_out_irq(void *opaque, int irq, int level)
{
    OtPinmuxEgState *s = opaque;
    unsigned periph_out = (unsigned)irq;
    g_assert(periph_out >= OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO0 &&
             periph_out < PARAM_N_PERIPH_OUT);

    if (s->periph_out_level[periph_out] == level) {
        return;
    }
    s->periph_out_level[periph_out] = level;

    for (unsigned pad_idx = 0; pad_idx < PARAM_N_TOTAL_PADS; pad_idx++) {
        if (ot_pinmux_eg_get_pad_outsel(s, pad_idx) == periph_out) {
            ot_pinmux_eg_eval_pad_out(s, pad_idx);
        }
    }
}

static void ot_pinmux_eg_sleep_en_irq(void *opaque, int irq, int level)
{
    OtPinmuxEgState *s = opaque;
    OtPinmuxEgStateRegs *regs = s->regs;
    (void)irq;

    if (level) {
        for (unsigned k = 0; k < PARAM_N_MIO_PADS; k++) {
            if (regs->mio_pad_sleep[k] & R_MIO_PAD_SLEEP_EN_MASK) {
                set_bit32(k, regs->mio_pad_sleep_status);
                s->latched_sleep_mode[k] = (uint8_t)regs->mio_pad_sleep_mode[k];
            }
        }
        for (unsigned k = 0; k < PARAM_N_DIO_PADS; k++) {
            if (regs->dio_pad_sleep[k] & R_DIO_PAD_SLEEP_EN_MASK) {
                set_bit32(k, regs->dio_pad_sleep_status);
                s->latched_sleep_mode[PARAM_N_MIO_PADS + k] =
                    (uint8_t)regs->dio_pad_sleep_mode[k];
            }
        }
        ot_pinmux_eg_update_all_pad_outs(s);
    }
}

enum {
    PINMUX_WR_NONE = 0u,
    PINMUX_WR_UART = 1u << 0u,
    PINMUX_WR_PERIPH_IN = 1u << 1u,
    PINMUX_WR_PADS = 1u << 2u,
    PINMUX_WR_WKUP = 1u << 3u,
    PINMUX_WR_DIO_ATTR = 1u << 4u,
    PINMUX_WR_WKUP_CAUSE = 1u << 5u,
};

typedef struct {
    uint16_t base;
    uint16_t count;
    uint16_t regwen_base;
    uint16_t max_val;
    uint32_t mask;
    uint8_t rem_bits;
    bool w0c;
    uint8_t flags;
} OtPinmuxEgRegBlockDesc;

static const OtPinmuxEgRegBlockDesc OT_PINMUX_EG_REG_BLOCKS[] = {
    {
        .base = R_MIO_PERIPH_INSEL_REGWEN,
        .count = PARAM_N_MIO_PERIPH_IN,
        .mask = R_MIO_PERIPH_INSEL_REGWEN_EN_MASK,
        .w0c = true,
    },
    {
        .base = R_MIO_PERIPH_INSEL,
        .count = PARAM_N_MIO_PERIPH_IN,
        .regwen_base = R_MIO_PERIPH_INSEL_REGWEN,
        .max_val = INSEL_DIO_BEGIN,
        .mask = R_MIO_PERIPH_INSEL_IN_MASK,
        .flags = PINMUX_WR_UART | PINMUX_WR_PERIPH_IN | PINMUX_WR_WKUP,
    },
    {
        .base = R_MIO_OUTSEL_REGWEN,
        .count = PARAM_N_MIO_PADS,
        .mask = R_MIO_OUTSEL_REGWEN_EN_MASK,
        .w0c = true,
    },
    {
        .base = R_MIO_OUTSEL,
        .count = PARAM_N_MIO_PADS,
        .regwen_base = R_MIO_OUTSEL_REGWEN,
        .max_val = PARAM_N_MIO_PERIPH_OUT,
        .mask = R_MIO_OUTSEL_OUT_MASK,
        .flags = PINMUX_WR_UART | PINMUX_WR_PADS,
    },
    {
        .base = R_MIO_PAD_ATTR_REGWEN,
        .count = PARAM_N_MIO_PADS,
        .mask = R_MIO_PAD_ATTR_REGWEN_EN_MASK,
        .w0c = true,
    },
    {
        .base = R_MIO_PAD_ATTR,
        .count = PARAM_N_MIO_PADS,
        .regwen_base = R_MIO_PAD_ATTR_REGWEN,
        .mask = MIO_PAD_ATTR_MASK,
        .flags = PINMUX_WR_PADS,
    },
    {
        .base = R_DIO_PAD_ATTR_REGWEN,
        .count = PARAM_N_DIO_PADS,
        .mask = R_DIO_PAD_ATTR_REGWEN_EN_MASK,
        .w0c = true,
    },
    {
        .base = R_DIO_PAD_ATTR,
        .count = PARAM_N_DIO_PADS,
        .regwen_base = R_DIO_PAD_ATTR_REGWEN,
        .mask = DIO_PAD_ATTR_MASK,
        .flags = PINMUX_WR_DIO_ATTR | PINMUX_WR_PADS,
    },
    {
        .base = R_MIO_PAD_SLEEP_STATUS,
        .count = MIO_SLEEP_STATUS_COUNT,
        .mask = MIO_PAD_SLEEP_STATUS_MASK,
        .rem_bits = MIO_PAD_SLEEP_STATUS_REM,
        .w0c = true,
        .flags = PINMUX_WR_PADS,
    },
    {
        .base = R_MIO_PAD_SLEEP_REGWEN,
        .count = PARAM_N_MIO_PADS,
        .mask = R_MIO_PAD_SLEEP_REGWEN_EN_MASK,
        .w0c = true,
    },
    {
        .base = R_MIO_PAD_SLEEP,
        .count = PARAM_N_MIO_PADS,
        .regwen_base = R_MIO_PAD_SLEEP_REGWEN,
        .mask = R_MIO_PAD_SLEEP_EN_MASK,
    },
    {
        .base = R_MIO_PAD_SLEEP_MODE,
        .count = PARAM_N_MIO_PADS,
        .regwen_base = R_MIO_PAD_SLEEP_REGWEN,
        .mask = R_MIO_PAD_SLEEP_MODE_OUT_MASK,
    },
    {
        .base = R_DIO_PAD_SLEEP_STATUS,
        .count = DIO_SLEEP_STATUS_COUNT,
        .mask = DIO_PAD_SLEEP_STATUS_MASK,
        .rem_bits = DIO_PAD_SLEEP_STATUS_REM,
        .w0c = true,
        .flags = PINMUX_WR_PADS,
    },
    {
        .base = R_DIO_PAD_SLEEP_REGWEN,
        .count = PARAM_N_DIO_PADS,
        .mask = R_DIO_PAD_SLEEP_REGWEN_EN_MASK,
        .w0c = true,
    },
    {
        .base = R_DIO_PAD_SLEEP,
        .count = PARAM_N_DIO_PADS,
        .regwen_base = R_DIO_PAD_SLEEP_REGWEN,
        .mask = R_DIO_PAD_SLEEP_EN_MASK,
    },
    {
        .base = R_DIO_PAD_SLEEP_MODE,
        .count = PARAM_N_DIO_PADS,
        .regwen_base = R_DIO_PAD_SLEEP_REGWEN,
        .mask = R_DIO_PAD_SLEEP_MODE_OUT_MASK,
    },
    {
        .base = R_WKUP_DETECTOR_REGWEN,
        .count = PARAM_N_WKUP_DETECT,
        .mask = R_WKUP_DETECTOR_REGWEN_EN_MASK,
        .w0c = true,
    },
    {
        .base = R_WKUP_DETECTOR,
        .count = PARAM_N_WKUP_DETECT,
        .regwen_base = R_WKUP_DETECTOR_REGWEN,
        .mask = R_WKUP_DETECTOR_EN_MASK,
        .flags = PINMUX_WR_WKUP,
    },
    {
        .base = R_WKUP_DETECTOR_CFG,
        .count = PARAM_N_WKUP_DETECT,
        .regwen_base = R_WKUP_DETECTOR_REGWEN,
        .mask = WKUP_DETECTOR_CFG_MASK,
        .flags = PINMUX_WR_WKUP,
    },
    {
        .base = R_WKUP_DETECTOR_CNT_TH,
        .count = PARAM_N_WKUP_DETECT,
        .regwen_base = R_WKUP_DETECTOR_REGWEN,
        .mask = R_WKUP_DETECTOR_CNT_TH_TH_MASK,
        .flags = PINMUX_WR_WKUP,
    },
    {
        .base = R_WKUP_DETECTOR_PADSEL,
        .count = PARAM_N_WKUP_DETECT,
        .regwen_base = R_WKUP_DETECTOR_REGWEN,
        .max_val = INSEL_DIO_BEGIN,
        .mask = R_WKUP_DETECTOR_PADSEL_SEL_MASK,
        .flags = PINMUX_WR_WKUP,
    },
    {
        .base = R_WKUP_CAUSE,
        .count = 1u,
        .mask = WKUP_CAUSE_MASK,
        .w0c = true,
        .flags = PINMUX_WR_WKUP_CAUSE,
    },
};

static const OtPinmuxEgRegBlockDesc *ot_pinmux_eg_find_reg_block(hwaddr reg)
{
    for (unsigned i = 0; i < ARRAY_SIZE(OT_PINMUX_EG_REG_BLOCKS); i++) {
        const OtPinmuxEgRegBlockDesc *b = &OT_PINMUX_EG_REG_BLOCKS[i];
        if (reg >= b->base && reg < (hwaddr)(b->base + b->count)) {
            return b;
        }
    }
    return NULL;
}

static uint64_t ot_pinmux_eg_regs_read(void *opaque, hwaddr addr, unsigned size)
{
    OtPinmuxEgState *s = opaque;
    (void)size;
    uint32_t val32 = 0;
    hwaddr reg = R32_OFF(addr);

    if (reg == R_ALERT_TEST) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: W/O register 0x%03x\n", __func__,
                      (uint32_t)addr);
    } else if (reg < REGS_COUNT) {
        val32 = s->regs->raw[reg];
    } else {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: Bad offset 0x%03x\n", __func__,
                      (uint32_t)addr);
    }

    uint32_t pc = ibex_get_current_pc();
    trace_ot_pinmux_io_read_out((uint32_t)addr, val32, pc);

    return (uint64_t)val32;
}

static void ot_pinmux_eg_regs_write(void *opaque, hwaddr addr, uint64_t val64,
                                    unsigned size)
{
    OtPinmuxEgState *s = opaque;
    (void)size;
    uint32_t val32 = (uint32_t)val64;
    hwaddr reg = R32_OFF(addr);
    OtPinmuxEgStateRegs *regs = s->regs;

    uint32_t pc = ibex_get_current_pc();
    trace_ot_pinmux_io_write((uint32_t)addr, val32, pc);

    if (reg == R_ALERT_TEST) {
        val32 &= R_ALERT_TEST_FATAL_FAULT_MASK;
        if (val32) {
            ibex_irq_set(&s->alert, 1);
            ibex_irq_set(&s->alert, 0);
        }
        return;
    }

    const OtPinmuxEgRegBlockDesc *b = ot_pinmux_eg_find_reg_block(reg);
    if (!b) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: Bad offset 0x%x\n", __func__,
                      (uint32_t)addr);
        return;
    }

    unsigned idx = (unsigned)(reg - b->base);
    if (b->regwen_base && !(regs->raw[b->regwen_base + idx] & 0x1u)) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: 0x%03x access is disabled\n",
                      __func__, (uint32_t)addr);
        return;
    }

    val32 &= b->mask;
    if ((b->flags & PINMUX_WR_DIO_ATTR) &&
        (idx == OT_PINMUX_EG_DIO_SPI_DEVICE_SCK ||
         idx == OT_PINMUX_EG_DIO_SPI_DEVICE_CSB)) {
        val32 &= DIO_INPUT_STD_PAD_ATTR_MASK;
    }
    if (b->rem_bits != 0 && idx == (unsigned)(b->count - 1u)) {
        val32 &= (1u << b->rem_bits) - 1u;
    }
    if (b->max_val != 0 && val32 >= b->max_val) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: 0x%03x too large: %u\n", __func__,
                      (unsigned)reg, val32);
    }

    if (b->w0c) {
        regs->raw[reg] &= val32;
    } else {
        regs->raw[reg] = val32;
    }

    if (b->flags & PINMUX_WR_UART) {
        ot_uart_update_pinmux(regs->mio_outsel, regs->mio_periph_insel);
    }
    if (b->flags & PINMUX_WR_PERIPH_IN) {
        ot_pinmux_eg_eval_periph_in(s, idx);
    }
    if (b->flags & PINMUX_WR_PADS) {
        ot_pinmux_eg_update_all_pad_outs(s);
    }
    if (b->flags & PINMUX_WR_WKUP) {
        ot_pinmux_eg_eval_wkup_detectors(s);
    }
    if (b->flags & PINMUX_WR_WKUP_CAUSE) {
        ibex_irq_set(&s->wkup, (int)(bool)regs->wkup_cause);
    }
}

static uint8_t ot_pinmux_eg_permit(hwaddr reg)
{
    if ((reg >= R_MIO_PAD_ATTR && reg < R_MIO_PAD_ATTR + PARAM_N_MIO_PADS) ||
        (reg >= R_DIO_PAD_ATTR && reg < R_DIO_PAD_ATTR + PARAM_N_DIO_PADS)) {
        return 0x7u;
    }
    if (reg == R_MIO_PAD_SLEEP_STATUS) {
        return 0xfu;
    }
    if (reg == R_MIO_PAD_SLEEP_STATUS + 1u || reg == R_DIO_PAD_SLEEP_STATUS) {
        return 0x3u;
    }
    return 0x1u;
}

static bool ot_pinmux_eg_regs_accepts(void *opaque, hwaddr addr, unsigned size,
                                      bool is_write, MemTxAttrs attrs)
{
    (void)opaque;
    (void)attrs;
    hwaddr reg = R32_OFF(addr);
    uint8_t reg_be = ((1u << size) - 1u) << (addr & 0x3u);
    return reg < REGS_COUNT &&
           (!is_write || (ot_pinmux_eg_permit(reg) & ~reg_be) == 0u);
}

static const MemoryRegionOps ot_pinmux_eg_regs_ops = {
    .read = &ot_pinmux_eg_regs_read,
    .write = &ot_pinmux_eg_regs_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 4u,
    .impl.max_access_size = 4u,
    .valid.accepts = &ot_pinmux_eg_regs_accepts,
};

static void ot_pinmux_eg_reset_enter(Object *obj, ResetType type)
{
    OtPinmuxEgClass *c = OT_PINMUX_EG_GET_CLASS(obj);
    OtPinmuxEgState *s = OT_PINMUX_EG(obj);

    if (c->parent_phases.enter) {
        c->parent_phases.enter(obj, type);
    }

    for (unsigned ix = 0; ix < PARAM_N_PERIPH_IN; ix++) {
        s->periph_in[ix].level = -1;
    }

    OtPinmuxEgStateRegs *regs = s->regs;
    bool is_por = (type == RESET_TYPE_COLD) || ot_rstmgr_is_por_reset();
    if (!is_por && ot_rstmgr_is_low_power_exit()) {
        ot_uart_update_pinmux(regs->mio_outsel, regs->mio_periph_insel);
        ot_pinmux_eg_update_all_periph_ins(s);
        ot_pinmux_eg_eval_wkup_detectors(s);
        ot_pinmux_eg_update_all_pad_outs(s);
        ibex_irq_set(&s->wkup, (int)(bool)regs->wkup_cause);
        ibex_irq_set(&s->alert, 0);
        return;
    }

    uint32_t wkup_cause = regs->wkup_cause;
    uint32_t mio_sleep_st[MIO_SLEEP_STATUS_COUNT];
    uint32_t dio_sleep_st[DIO_SLEEP_STATUS_COUNT];
    memcpy(mio_sleep_st, regs->mio_pad_sleep_status, sizeof(mio_sleep_st));
    memcpy(dio_sleep_st, regs->dio_pad_sleep_status, sizeof(dio_sleep_st));

    memset(regs, 0, sizeof(*regs));
    if (!is_por) {
        regs->wkup_cause = wkup_cause;
        memcpy(regs->mio_pad_sleep_status, mio_sleep_st, sizeof(mio_sleep_st));
        memcpy(regs->dio_pad_sleep_status, dio_sleep_st, sizeof(dio_sleep_st));
    } else {
        memset(s->latched_sleep_mode, 0, sizeof(s->latched_sleep_mode));
    }

    for (unsigned ix = 0; ix < PARAM_N_MIO_PERIPH_IN; ix++) {
        regs->mio_periph_insel_regwen[ix] = 0x1u;
    }
    for (unsigned ix = 0; ix < PARAM_N_MIO_PADS; ix++) {
        regs->mio_outsel_regwen[ix] = 0x1u;
        regs->mio_outsel[ix] = 0x2u;
        regs->mio_pad_attr_regwen[ix] = 0x1u;
        regs->mio_pad_sleep_regwen[ix] = 0x1u;
        regs->mio_pad_sleep_mode[ix] = 0x2u;
    }
    for (unsigned ix = 0; ix < PARAM_N_DIO_PADS; ix++) {
        regs->dio_pad_attr_regwen[ix] = 0x1u;
        regs->dio_pad_sleep_regwen[ix] = 0x1u;
        regs->dio_pad_sleep_mode[ix] = 0x2u;
    }
    for (unsigned ix = 0; ix < PARAM_N_WKUP_DETECT; ix++) {
        regs->wkup_detector_regwen[ix] = 0x1u;
    }

    ot_uart_update_pinmux(regs->mio_outsel, regs->mio_periph_insel);
    ot_pinmux_eg_update_all_periph_ins(s);
    ot_pinmux_eg_eval_wkup_detectors(s);
    ot_pinmux_eg_update_all_pad_outs(s);
    ibex_irq_set(&s->wkup, (int)(bool)regs->wkup_cause);
    ibex_irq_set(&s->alert, 0);
}

static void ot_pinmux_eg_reset_exit(Object *obj, ResetType type)
{
    OtPinmuxEgState *s = OT_PINMUX_EG(obj);
    (void)type;

    for (unsigned ix = 0; ix < PARAM_N_PERIPH_IN; ix++) {
        s->periph_in[ix].level = -1;
    }
    ot_pinmux_eg_update_all_periph_ins(s);
    ot_pinmux_eg_update_all_pad_outs(s);
}

static void ot_pinmux_eg_init(Object *obj)
{
    OtPinmuxEgState *s = OT_PINMUX_EG(obj);

    memory_region_init_io(&s->mmio, obj, &ot_pinmux_eg_regs_ops, s,
                          TYPE_OT_PINMUX_EG, REGS_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);

    s->regs = g_new0(OtPinmuxEgStateRegs, 1u);
    ibex_qdev_init_irq(obj, &s->alert, OT_DEVICE_ALERT);
    ibex_qdev_init_irq(obj, &s->wkup, OT_PINMUX_WKUP);

    s->periph_in = g_new(IbexIRQ, PARAM_N_PERIPH_IN);
    s->pad_out = g_new(IbexIRQ, PARAM_N_TOTAL_PADS);
    s->pad_attr = g_new(IbexIRQ, PARAM_N_TOTAL_PADS);

    ibex_qdev_init_irqs_default(obj, s->periph_in, OT_PINMUX_PERIPH_IN,
                                PARAM_N_PERIPH_IN, 0);
    ibex_qdev_init_irqs_default(obj, s->pad_out, OT_PINMUX_PAD_OUT,
                                PARAM_N_TOTAL_PADS, -1);
    ibex_qdev_init_irqs_default(obj, s->pad_attr, OT_PINMUX_PAD_ATTR,
                                PARAM_N_TOTAL_PADS, 0);

    s->periph_out_level[OT_PINMUX_EG_PERIPH_OUT_CONSTANT_ZERO] = 0;
    s->periph_out_level[OT_PINMUX_EG_PERIPH_OUT_CONSTANT_ONE] = 1;
    for (unsigned i = OT_PINMUX_EG_PERIPH_OUT_HIGH_Z; i < PARAM_N_PERIPH_OUT;
         i++) {
        s->periph_out_level[i] = -1;
    }
    s->pad_in_level[INSEL_CONSTANT_ZERO] = 0u;
    s->pad_in_level[INSEL_CONSTANT_ONE] = 1u;

    qdev_init_gpio_in_named(DEVICE(obj), &ot_pinmux_eg_pad_in_irq,
                            OT_PINMUX_PAD_IN, PARAM_N_TOTAL_PADS);
    qdev_init_gpio_in_named(DEVICE(obj), &ot_pinmux_eg_periph_out_irq,
                            OT_PINMUX_PERIPH_OUT, PARAM_N_PERIPH_OUT);
    qdev_init_gpio_in_named(DEVICE(obj), &ot_pinmux_eg_sleep_en_irq,
                            OT_PINMUX_SLEEP_EN, 1u);
}

static void ot_pinmux_eg_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    (void)data;

    set_bit(DEVICE_CATEGORY_MISC, dc->categories);

    ResettableClass *rc = RESETTABLE_CLASS(klass);
    OtPinmuxEgClass *pc = OT_PINMUX_EG_CLASS(klass);
    resettable_class_set_parent_phases(rc, &ot_pinmux_eg_reset_enter, NULL,
                                       &ot_pinmux_eg_reset_exit,
                                       &pc->parent_phases);
}

static const TypeInfo ot_pinmux_eg_info = {
    .name = TYPE_OT_PINMUX_EG,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(OtPinmuxEgState),
    .instance_init = &ot_pinmux_eg_init,
    .class_size = sizeof(OtPinmuxEgClass),
    .class_init = &ot_pinmux_eg_class_init,
};

static void ot_pinmux_eg_register_types(void)
{
    type_register_static(&ot_pinmux_eg_info);
}

type_init(ot_pinmux_eg_register_types);
