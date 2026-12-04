/*
 * QEMU RISC-V Board Compatible with OpenTitan EarlGrey FPGA platform
 *
 * Copyright (c) 2022-2025 Rivos, Inc.
 * Copyright (c) 2024-2025 lowRISC contributors.
 *
 * Author(s):
 *  Emmanuel Blot <eblot@rivosinc.com>
 *  Loïc Lefort <loic@rivosinc.com>
 *
 * This implementation is based on OpenTitan RTL version:
 *  <lowRISC/opentitan@caa3bd0a14ddebbf60760490f7c917901482c8fd>
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms and conditions of the GNU General Public License,
 * version 2 or later, as published by the Free Software Foundation.
 *
 * This program is distributed in the hope it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/typedefs.h"
#include "qapi/error.h"
#include "qom/object.h"
#include "exec/icount.h"
#include "hw/block/flash.h"
#include "hw/boards.h"
#include "hw/core/split-irq.h"
#include "hw/i2c/i2c.h"
#include "hw/intc/sifive_plic.h"
#include "hw/jtag/tap_ctrl.h"
#include "hw/jtag/tap_ctrl_rbb.h"
#include "hw/misc/pulp_rv_dm.h"
#include "hw/opentitan/ot_adc_ctrl.h"
#include "hw/opentitan/ot_address_space.h"
#include "hw/opentitan/ot_aes.h"
#include "hw/opentitan/ot_alert.h"
#include "hw/opentitan/ot_aon_timer.h"
#include "hw/opentitan/ot_ast_eg.h"
#include "hw/opentitan/ot_clkmgr.h"
#include "hw/opentitan/ot_common.h"
#include "hw/opentitan/ot_csrng.h"
#include "hw/opentitan/ot_dm_tl.h"
#include "hw/opentitan/ot_edn.h"
#include "hw/opentitan/ot_entropy_src.h"
#include "hw/opentitan/ot_flash.h"
#include "hw/opentitan/ot_gpio_eg.h"
#include "hw/opentitan/ot_hmac.h"
#include "hw/opentitan/ot_i2c.h"
#include "hw/opentitan/ot_ibex_wrapper.h"
#include "hw/opentitan/ot_keymgr.h"
#include "hw/opentitan/ot_kmac.h"
#include "hw/opentitan/ot_lc_ctrl.h"
#include "hw/opentitan/ot_otbn.h"
#include "hw/opentitan/ot_otp_eg.h"
#include "hw/opentitan/ot_otp_if.h"
#include "hw/opentitan/ot_otp_ot_be.h"
#include "hw/opentitan/ot_pad_ring.h"
#include "hw/opentitan/ot_pattgen.h"
#include "hw/opentitan/ot_pinmux_eg.h"
#include "hw/opentitan/ot_plic_ext.h"
#include "hw/opentitan/ot_proxy.h"
#include "hw/opentitan/ot_pwm.h"
#include "hw/opentitan/ot_pwrmgr.h"
#include "hw/opentitan/ot_rom_ctrl.h"
#include "hw/opentitan/ot_rstmgr.h"
#include "hw/opentitan/ot_sensor_eg.h"
#include "hw/opentitan/ot_spi_device.h"
#include "hw/opentitan/ot_spi_host.h"
#include "hw/opentitan/ot_sram_ctrl.h"
#include "hw/opentitan/ot_sysrst_ctrl.h"
#include "hw/opentitan/ot_timer.h"
#include "hw/opentitan/ot_uart.h"
#include "hw/opentitan/ot_unimp.h"
#include "hw/opentitan/ot_usbdev.h"
#include "hw/opentitan/ot_vmapper.h"
#include "hw/qdev-properties.h"
#include "hw/riscv/dm.h"
#include "hw/riscv/dtm.h"
#include "hw/riscv/ibex_common.h"
#include "hw/riscv/ot_earlgrey.h"
#include "hw/ssi/ssi.h"
#include "qobject/qlist.h"
#include "system/address-spaces.h"
#include "system/blockdev.h"
#include "system/hw_accel.h"
#include "system/reset.h"
#include "system/system.h"

/* ------------------------------------------------------------------------ */
/* Forward Declarations */
/* ------------------------------------------------------------------------ */

static void ot_eg_soc_ast_configure(DeviceState *dev, const IbexDeviceDef *def,
                                    DeviceState *parent);
static void ot_eg_soc_dm_configure(DeviceState *dev, const IbexDeviceDef *def,
                                   DeviceState *parent);
static void ot_eg_soc_flash_ctrl_configure(
    DeviceState *dev, const IbexDeviceDef *def, DeviceState *parent);
static void ot_eg_soc_hart_configure(DeviceState *dev, const IbexDeviceDef *def,
                                     DeviceState *parent);
static void ot_eg_soc_otp_ctrl_configure(
    DeviceState *dev, const IbexDeviceDef *def, DeviceState *parent);
static void ot_eg_soc_tap_ctrl_configure(
    DeviceState *dev, const IbexDeviceDef *def, DeviceState *parent);
static void ot_eg_soc_lc_ctrl_tap_ctrl_configure(
    DeviceState *dev, const IbexDeviceDef *def, DeviceState *parent);
static void ot_eg_soc_spi_device_configure(
    DeviceState *dev, const IbexDeviceDef *def, DeviceState *parent);
static void ot_eg_soc_uart_configure(DeviceState *dev, const IbexDeviceDef *def,
                                     DeviceState *parent);
static void ot_eg_soc_usbdev_configure(
    DeviceState *dev, const IbexDeviceDef *def, DeviceState *parent);

/* ------------------------------------------------------------------------ */
/* Constants */
/* ------------------------------------------------------------------------ */

enum OtEgMemoryRegion {
    OT_EG_DEFAULT_MEMORY_REGION,
    OT_EG_LC_CTRL_TAP_MEMORY_REGION,
};

#define LC_CTRL_TAP_MEMORY(_addr_) \
    IBEX_MEMMAP_MAKE_REG((_addr_), OT_EG_LC_CTRL_TAP_MEMORY_REGION)

enum OtEGSocDevice {
    OT_EG_SOC_DEV_ADC_CTRL,
    OT_EG_SOC_DEV_AES,
    OT_EG_SOC_DEV_ALERT_HANDLER,
    OT_EG_SOC_DEV_AON_TIMER,
    OT_EG_SOC_DEV_AST,
    OT_EG_SOC_DEV_CLKMGR,
    OT_EG_SOC_DEV_CSRNG,
    OT_EG_SOC_DEV_DM,
    OT_EG_SOC_DEV_DTM,
    OT_EG_SOC_DEV_LC_CTRL_DTM,
    OT_EG_SOC_DEV_EDN0,
    OT_EG_SOC_DEV_EDN1,
    OT_EG_SOC_DEV_ENTROPY_SRC,
    OT_EG_SOC_DEV_FLASH_CTRL,
    OT_EG_SOC_DEV_GPIO,
    OT_EG_SOC_DEV_HART,
    OT_EG_SOC_DEV_HMAC,
    OT_EG_SOC_DEV_I2C0,
    OT_EG_SOC_DEV_I2C1,
    OT_EG_SOC_DEV_I2C2,
    OT_EG_SOC_DEV_IBEX_WRAPPER,
    OT_EG_SOC_DEV_KEYMGR,
    OT_EG_SOC_DEV_KMAC,
    OT_EG_SOC_DEV_LC_CTRL,
    OT_EG_SOC_DEV_OTBN,
    OT_EG_SOC_DEV_OTP_CTRL,
    OT_EG_SOC_DEV_OTP_BACKEND,
    OT_EG_SOC_DEV_PAD_RING,
    OT_EG_SOC_DEV_PATTGEN,
    OT_EG_SOC_DEV_PINMUX,
    OT_EG_SOC_DEV_PLIC,
    OT_EG_SOC_DEV_PLIC_EXT,
    OT_EG_SOC_DEV_PWM,
    OT_EG_SOC_DEV_PWRMGR,
    OT_EG_SOC_DEV_SRAM_RET_CTRL,
    OT_EG_SOC_DEV_ROM_CTRL,
    OT_EG_SOC_DEV_RSTMGR,
    OT_EG_SOC_DEV_RV_DM,
    OT_EG_SOC_DEV_DM_LC_CTRL,
    OT_EG_SOC_DEV_SENSOR_CTRL,
    OT_EG_SOC_DEV_SPI_DEVICE,
    OT_EG_SOC_DEV_SPI_HOST0,
    OT_EG_SOC_DEV_SPI_HOST1,
    OT_EG_SOC_DEV_SRAM_MAIN_CTRL,
    OT_EG_SOC_DEV_SYSRST_CTRL,
    OT_EG_SOC_DEV_TAP_CTRL,
    OT_EG_SOC_DEV_LC_CTRL_TAP_CTRL,
    OT_EG_SOC_DEV_TIMER,
    OT_EG_SOC_DEV_UART0,
    OT_EG_SOC_DEV_UART1,
    OT_EG_SOC_DEV_UART2,
    OT_EG_SOC_DEV_UART3,
    OT_EG_SOC_DEV_USBDEV,
    OT_EG_SOC_DEV_VMAPPER,
    /* IRQ splitters, i.e. 1-to-N signal dispatchers */
    OT_EG_SOC_SPLITTER_LC_HW_DEBUG,
    OT_EG_SOC_SPLITTER_LC_DFT,
    OT_EG_SOC_SPLITTER_LC_ESCALATE,
    OT_EG_SOC_SPLITTER_LC_SEED_HW_RD,
    OT_EG_SOC_SPLITTER_LC_CREATOR_SEED_SW_RW,
    OT_EG_SOC_SPLITTER_PINMUX_SPI_DEV_SD0_OUT,
};

enum OtEgResetRequest {
    OT_EG_RESET_SYSRST_CTRL,
    OT_EG_RESET_AON_TIMER,
    OT_EG_RESET_SENSOR_CTRL,
    OT_EG_RESET_COUNT
};

/* Data flash buses */
enum OtEgMtdBus {
    OT_EG_MTD_SPI0,
    OT_EG_MTD_SPI1,
    OT_EG_MTD_SPI_COUNT,
    OT_EG_MTD_EFLASH = OT_EG_MTD_SPI_COUNT,
};

/* "Parallel" flash buses */
enum OtEgPflashBus {
    OT_EG_PFLASH_OTP,
};

enum OtEGBoardDevice {
    OT_EG_BOARD_DEV_SOC,
    OT_EG_BOARD_DEV_FLASH0,
    OT_EG_BOARD_DEV_FLASH1,
    OT_EG_BOARD_DEV_PROXY,
    OT_EG_BOARD_DEV_COUNT,
};

/*
 * <opentitan>/hw/ip/lc_ctrl/rtl/lc_ctrl.sv instantiates a DMI module (with
 * abits=7) and a DMI to TL-UL adapter. Together, they create a private bus,
 * exposing the LC Ctrl registers over JTAG <-> DTM <-> DMI <-> TL-UL. On the
 * DMI side we have the address space [0 .. 2^7); those addresses are mapped to
 * words on the TL-UL side, addressing [0 .. 2^7*4) bytes, and accessing the LC
 * Ctrl registers at the appropriate (documented) offset.
 */
#define OT_EG_LC_CTRL_TAP_DMI_ABITS 7u
#define OT_EG_LC_CTRL_TAP_DMI_ADDR  0x0u
#define OT_EG_LC_CTRL_TAP_DMI_SIZE  (1u << OT_EG_LC_CTRL_TAP_DMI_ABITS)
#define OT_EG_LC_CTRL_TAP_TL_ADDR   0x0u
#define OT_EG_LC_CTRL_TAP_TL_SIZE   ((1u << OT_EG_LC_CTRL_TAP_DMI_ABITS) * 4u)

#define OT_EG_LC_CTRL_TAP      "ot-lc_ctrl-tap"
#define OT_EG_LC_CTRL_TAP_XBAR OT_EG_LC_CTRL_TAP ".xbar"
#define OT_EG_LC_CTRL_TAP_AS   OT_EG_LC_CTRL_TAP ".as"

#define OT_EG_IBEX_WRAPPER_NUM_REGIONS 2u

static const uint8_t ot_eg_pmp_cfgs[] = {
    /* clang-format off */
    IBEX_PMP_CFG(0, IBEX_PMP_MODE_OFF, 0, 0, 0),
    IBEX_PMP_CFG(0, IBEX_PMP_MODE_OFF, 0, 0, 0),
    IBEX_PMP_CFG(1, IBEX_PMP_MODE_NAPOT, 1, 0, 1), /* rgn 2  [ROM: LRX] */
    IBEX_PMP_CFG(0, IBEX_PMP_MODE_OFF, 0, 0, 0),
    IBEX_PMP_CFG(0, IBEX_PMP_MODE_OFF, 0, 0, 0),
    IBEX_PMP_CFG(0, IBEX_PMP_MODE_OFF, 0, 0, 0),
    IBEX_PMP_CFG(0, IBEX_PMP_MODE_OFF, 0, 0, 0),
    IBEX_PMP_CFG(0, IBEX_PMP_MODE_OFF, 0, 0, 0),
    IBEX_PMP_CFG(0, IBEX_PMP_MODE_OFF, 0, 0, 0),
    IBEX_PMP_CFG(0, IBEX_PMP_MODE_OFF, 0, 0, 0),
    IBEX_PMP_CFG(0, IBEX_PMP_MODE_OFF, 0, 0, 0),
    IBEX_PMP_CFG(1, IBEX_PMP_MODE_TOR, 0, 1, 1), /* rgn 11 [MMIO: LRW] */
    IBEX_PMP_CFG(0, IBEX_PMP_MODE_OFF, 0, 0, 0),
    IBEX_PMP_CFG(1, IBEX_PMP_MODE_NAPOT, 1, 1, 1), /* rgn 13 [DV_ROM: LRWX] */
    IBEX_PMP_CFG(0, IBEX_PMP_MODE_OFF, 0, 0, 0),
    IBEX_PMP_CFG(0, IBEX_PMP_MODE_OFF, 0, 0, 0)
    /* clang-format on */
};

static const uint32_t ot_eg_pmp_addrs[] = {
    /* clang-format off */
    IBEX_PMP_ADDR(0x00000000),
    IBEX_PMP_ADDR(0x00000000),
    IBEX_PMP_ADDR(0x000083fc), /* rgn 2 [ROM: base=0x0000_8000 sz (2KiB)] */
    IBEX_PMP_ADDR(0x00000000),
    IBEX_PMP_ADDR(0x00000000),
    IBEX_PMP_ADDR(0x00000000),
    IBEX_PMP_ADDR(0x00000000),
    IBEX_PMP_ADDR(0x00000000),
    IBEX_PMP_ADDR(0x00000000),
    IBEX_PMP_ADDR(0x00000000),
    IBEX_PMP_ADDR(0x40000000), /* rgn 10 [MMIO: lo=0x4000_0000] */
    IBEX_PMP_ADDR(0x42010000), /* rgn 11 [MMIO: hi=0x4201_0000] */
    IBEX_PMP_ADDR(0x00000000),
    IBEX_PMP_ADDR(0x000107fc), /* rgn 13 [DV_ROM: base=0x0001_0000 sz (4KiB)] */
    IBEX_PMP_ADDR(0x00000000),
    IBEX_PMP_ADDR(0x00000000)
    /* clang-format on */
};

#define OT_EG_MSECCFG IBEX_MSECCFG(1, 1, 0)

#define OT_EG_SOC_RST_REQ TYPE_RISCV_OT_EG_SOC "-reset"

#define OT_EG_SOC_GPIO(_irq_, _target_, _num_) \
    IBEX_GPIO(_irq_, OT_EG_SOC_DEV_##_target_, _num_)

#define OT_EG_SOC_GPIO_SYSBUS_IRQ(_irq_, _target_, _num_) \
    IBEX_GPIO_SYSBUS_IRQ(_irq_, OT_EG_SOC_DEV_##_target_, _num_)

#define OT_EG_SOC_GPIO_ALERT(_snum_, _tnum_) \
    OT_EG_SOC_SIGNAL(OT_DEVICE_ALERT, _snum_, ALERT_HANDLER, OT_DEVICE_ALERT, \
                     _tnum_)

#define OT_EG_SOC_GPIO_ESCALATE(_snum_, _tgt_, _tnum_) \
    OT_EG_SOC_SIGNAL(OT_ALERT_ESCALATE, _snum_, _tgt_, OT_ALERT_ESCALATE, \
                     _tnum_)

#define OT_EG_SOC_DEVLINK(_pname_, _target_) \
    IBEX_DEVLINK(_pname_, OT_EG_SOC_DEV_##_target_)

/* Device named signal to device named signal */
#define OT_EG_SOC_SIGNAL(_sname_, _snum_, _tgt_, _tname_, _tnum_) \
    { \
        .out = { \
            .name = (_sname_), \
            .num = (_snum_), \
        }, \
        .in = { \
            .name = (_tname_), \
            .index = (OT_EG_SOC_DEV_ ## _tgt_), \
            .num = (_tnum_), \
        } \
    }

/* Device named signal to splitter input */
#define OT_EG_SOC_D2S(_sname_, _snum_, _tgt_) \
    { \
        .out = { \
            .name = (_sname_), \
            .num = (_snum_), \
        }, \
        .in = { \
            .index = (OT_EG_SOC_SPLITTER_ ## _tgt_), \
        } \
    }

/* Splitter output to device named signal */
#define OT_EG_SOC_S2D(_snum_, _tgt_, _tname_, _tnum_) \
    { \
        .out = { \
            .num = (_snum_), \
        }, \
        .in = { \
            .name = (_tname_), \
            .index = (OT_EG_SOC_DEV_ ## _tgt_), \
            .num = (_tnum_), \
        } \
    }

/* Request link */
#define OT_EG_SOC_REQ(_req_, _tgt_) \
    OT_EG_SOC_SIGNAL(_req_##_REQ, 0, _tgt_, _req_##_REQ, 0)

/* Response link */
#define OT_EG_SOC_RSP(_rsp_, _tgt_) \
    OT_EG_SOC_SIGNAL(_rsp_##_RSP, 0, _tgt_, _rsp_##_RSP, 0)

#define OT_EG_SOC_DM_CONNECTION(_dst_dev_, _num_) \
    { \
        .out = { \
            .name = PULP_RV_DM_ACK_OUT_LINES, \
            .num = (_num_), \
        }, \
        .in = { \
            .name = RISCV_DM_ACK_LINES, \
            .index = (_dst_dev_), \
            .num = (_num_), \
        } \
    }

/*
 * Earlgrey 1.0.0 TAPs
 * See https://github.com/lowRISC/part-number-registry/blob/main/jtag_partno.md
 */
#define EG_RV_DM_TAP_IDCODE    IBEX_JTAG_IDCODE(0, 1, 1)
#define EG_LC_CTRL_TAP_IDCODE  IBEX_JTAG_IDCODE(0, 2, 1)
#define EG_COMBINED_TAP_IDCODE IBEX_JTAG_IDCODE(0, 3, 1)

#define PULP_DM_BASE   0x00010000u
#define SRAM_MAIN_SIZE 0x20000u

/*
 * MMIO/interrupt mapping as per:
 * lowRISC/opentitan: hw/top_earlgrey/sw/autogen/top_earlgrey_memory.h
 * and
 * lowRISC/opentitan: hw/top_earlgrey/sw/autogen/top_earlgrey.h
 */
static const IbexDeviceDef ot_eg_soc_devices[] = {
    /* clang-format off */
    [OT_EG_SOC_DEV_HART] = {
        .type = TYPE_RISCV_CPU_LOWRISC_OPENTITAN,
        .cfg = &ot_eg_soc_hart_configure,
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_UINT_PROP("resetvec", 0x8080u),
            IBEX_DEV_UINT_PROP("mtvec", 0x8001u),
            IBEX_DEV_UINT_PROP("dmhaltvec", PULP_DM_BASE +
                PULP_RV_DM_ROM_BASE + PULP_RV_DM_HALT_OFFSET),
            IBEX_DEV_UINT_PROP("dmexcpvec", PULP_DM_BASE +
                PULP_RV_DM_ROM_BASE + PULP_RV_DM_EXCEPTION_OFFSET),
            IBEX_DEV_BOOL_PROP("start-powered-off", true)
        ),
    },
    [OT_EG_SOC_DEV_TAP_CTRL] = {
        .type = TYPE_TAP_CTRL_RBB,
        .cfg = &ot_eg_soc_tap_ctrl_configure,
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_UINT_PROP("ir_length", IBEX_TAP_IR_LENGTH),
            IBEX_DEV_UINT_PROP("idcode", EG_RV_DM_TAP_IDCODE),
            IBEX_DEV_BOOL_PROP("enabled", false)
        ),
    },
    [OT_EG_SOC_DEV_LC_CTRL_TAP_CTRL] = {
        .type = TYPE_TAP_CTRL_RBB,
        .cfg = &ot_eg_soc_lc_ctrl_tap_ctrl_configure,
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_UINT_PROP("ir_length", IBEX_TAP_IR_LENGTH),
            IBEX_DEV_UINT_PROP("idcode", EG_LC_CTRL_TAP_IDCODE)
        ),
    },
    [OT_EG_SOC_DEV_DTM] = {
        .type = TYPE_RISCV_DTM,
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("tap-ctrl", TAP_CTRL)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_UINT_PROP("abits", 7u)
        ),
    },
    [OT_EG_SOC_DEV_LC_CTRL_DTM] = {
        .type = TYPE_RISCV_DTM,
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("tap-ctrl", LC_CTRL_TAP_CTRL)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_UINT_PROP("abits", OT_EG_LC_CTRL_TAP_DMI_ABITS)
        ),
    },
    [OT_EG_SOC_DEV_DM] = {
        .type = TYPE_RISCV_DM,
        .cfg = &ot_eg_soc_dm_configure,
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_SIGNAL(RISCV_DM_NDMRESET_LINE, 0, PWRMGR,
                             OT_PWRMGR_NDM_RST, 0)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("dtm", DTM)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_UINT_PROP("nscratch", PULP_RV_DM_NSCRATCH_COUNT),
            IBEX_DEV_UINT_PROP("progbuf_count",
                PULP_RV_DM_PROGRAM_BUFFER_COUNT),
            IBEX_DEV_UINT_PROP("data_count", PULP_RV_DM_DATA_COUNT),
            IBEX_DEV_UINT_PROP("abstractcmd_count",
                PULP_RV_DM_ABSTRACTCMD_COUNT),
            IBEX_DEV_UINT_PROP("dm_phyaddr", PULP_DM_BASE),
            IBEX_DEV_UINT_PROP("rom_phyaddr",
                PULP_DM_BASE + PULP_RV_DM_ROM_BASE),
            IBEX_DEV_UINT_PROP("whereto_phyaddr",
                PULP_DM_BASE + PULP_RV_DM_WHERETO_OFFSET),
            IBEX_DEV_UINT_PROP("data_phyaddr",
                PULP_DM_BASE + PULP_RV_DM_DATAADDR_OFFSET),
            IBEX_DEV_UINT_PROP("progbuf_phyaddr",
                PULP_DM_BASE + PULP_RV_DM_PROGRAM_BUFFER_OFFSET),
            IBEX_DEV_UINT_PROP("resume_offset", PULP_RV_DM_RESUME_OFFSET),
            IBEX_DEV_BOOL_PROP("sysbus_access", true),
            IBEX_DEV_BOOL_PROP("abstractauto", true)
        ),
    },
    [OT_EG_SOC_DEV_UART0] = {
        .type = TYPE_OT_UART,
        .cfg = &ot_eg_soc_uart_configure,
        .instance = IBEX_MAKE_INSTANCE_NUM(0),
        .memmap = MEMMAPENTRIES(
            { .base = 0x40000000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 1),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(1, PLIC, 2),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(2, PLIC, 3),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(3, PLIC, 4),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(4, PLIC, 5),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(5, PLIC, 6),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(6, PLIC, 7),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(7, PLIC, 8),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(8, PLIC, 9),
            OT_EG_SOC_GPIO_ALERT(0, 0)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("clock-src", CLKMGR)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_STRING_PROP(OT_COMMON_DEV_ID, "u0"),
            IBEX_DEV_STRING_PROP("clock-name", "peri.io_div4")
        ),
    },
    [OT_EG_SOC_DEV_UART1] = {
        .type = TYPE_OT_UART,
        .cfg = &ot_eg_soc_uart_configure,
        .instance = IBEX_MAKE_INSTANCE_NUM(1),
        .memmap = MEMMAPENTRIES(
            { .base = 0x40010000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 10),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(1, PLIC, 11),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(2, PLIC, 12),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(3, PLIC, 13),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(4, PLIC, 14),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(5, PLIC, 15),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(6, PLIC, 16),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(7, PLIC, 17),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(8, PLIC, 18),
            OT_EG_SOC_GPIO_ALERT(0, 1)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("clock-src", CLKMGR)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_STRING_PROP(OT_COMMON_DEV_ID, "u1"),
            IBEX_DEV_STRING_PROP("clock-name", "peri.io_div4")
        ),
    },
    [OT_EG_SOC_DEV_UART2] = {
        .type = TYPE_OT_UART,
        .cfg = &ot_eg_soc_uart_configure,
        .instance = IBEX_MAKE_INSTANCE_NUM(2),
        .memmap = MEMMAPENTRIES(
            { .base = 0x40020000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 19),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(1, PLIC, 20),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(2, PLIC, 21),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(3, PLIC, 22),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(4, PLIC, 23),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(5, PLIC, 24),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(6, PLIC, 25),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(7, PLIC, 26),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(8, PLIC, 27),
            OT_EG_SOC_GPIO_ALERT(0, 2)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("clock-src", CLKMGR)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_STRING_PROP(OT_COMMON_DEV_ID, "u2"),
            IBEX_DEV_STRING_PROP("clock-name", "peri.io_div4")
        ),
    },
    [OT_EG_SOC_DEV_UART3] = {
        .type = TYPE_OT_UART,
        .cfg = &ot_eg_soc_uart_configure,
        .instance = IBEX_MAKE_INSTANCE_NUM(3),
        .memmap = MEMMAPENTRIES(
            { .base = 0x40030000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 28),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(1, PLIC, 29),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(2, PLIC, 30),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(3, PLIC, 31),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(4, PLIC, 32),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(5, PLIC, 33),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(6, PLIC, 34),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(7, PLIC, 35),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(8, PLIC, 36),
            OT_EG_SOC_GPIO_ALERT(0, 3)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("clock-src", CLKMGR)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_STRING_PROP(OT_COMMON_DEV_ID, "u3"),
            IBEX_DEV_STRING_PROP("clock-name", "peri.io_div4")
        ),
    },
    [OT_EG_SOC_DEV_GPIO] = {
        .type = TYPE_OT_GPIO_EG,
        .memmap = MEMMAPENTRIES(
            { .base = 0x40040000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 37),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(1, PLIC, 38),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(2, PLIC, 39),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(3, PLIC, 40),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(4, PLIC, 41),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(5, PLIC, 42),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(6, PLIC, 43),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(7, PLIC, 44),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(8, PLIC, 45),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(9, PLIC, 46),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(10, PLIC, 47),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(11, PLIC, 48),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(12, PLIC, 49),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(13, PLIC, 50),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(14, PLIC, 51),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(15, PLIC, 52),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(16, PLIC, 53),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(17, PLIC, 54),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(18, PLIC, 55),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(19, PLIC, 56),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(20, PLIC, 57),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(21, PLIC, 58),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(22, PLIC, 59),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(23, PLIC, 60),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(24, PLIC, 61),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(25, PLIC, 62),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(26, PLIC, 63),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(27, PLIC, 64),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(28, PLIC, 65),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(29, PLIC, 66),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(30, PLIC, 67),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(31, PLIC, 68),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 0, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO0),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 1, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO1),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 2, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO2),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 3, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO3),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 4, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO4),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 5, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO5),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 6, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO6),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 7, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO7),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 8, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO8),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 9, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO9),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 10, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO10),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 11, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO11),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 12, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO12),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 13, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO13),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 14, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO14),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 15, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO15),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 16, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO16),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 17, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO17),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 18, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO18),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 19, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO19),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 20, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO20),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 21, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO21),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 22, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO22),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 23, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO23),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 24, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO24),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 25, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO25),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 26, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO26),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 27, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO27),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 28, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO28),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 29, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO29),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 30, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO30),
            OT_EG_SOC_SIGNAL(OT_GPIO_OUT, 31, PINMUX, OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_GPIO_GPIO31),
            OT_EG_SOC_GPIO_ALERT(0, 4)
        )
    },
    [OT_EG_SOC_DEV_SPI_DEVICE] = {
        .type = TYPE_OT_SPI_DEVICE,
        .cfg = &ot_eg_soc_spi_device_configure,
        .instance = IBEX_MAKE_INSTANCE_NUM(0),
        .memmap = MEMMAPENTRIES(
            { .base = 0x40050000u }
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("spi-host", SPI_HOST0)
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 69),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(1, PLIC, 70),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(2, PLIC, 71),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(3, PLIC, 72),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(4, PLIC, 73),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(5, PLIC, 74),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(6, PLIC, 75),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(7, PLIC, 76),
            OT_EG_SOC_GPIO_ALERT(0, 5),
            OT_EG_SOC_SIGNAL(OT_SPI_DEVICE_PASSTHROUGH_EN, 0, SPI_HOST0,
                OT_SPI_HOST_PASSTHROUGH_EN, 0),
            OT_EG_SOC_SIGNAL(OT_SPI_DEVICE_PASSTHROUGH_CS, 0, SPI_HOST0,
                OT_SPI_HOST_PASSTHROUGH_CS, 0),
            OT_EG_SOC_SIGNAL(OT_SPI_DEVICE_CSB_OUT, 0, PAD_RING,
                OT_PAD_RING_EXT_IN, OT_EG_PAD_SPI_DEV_CS_L)
        ),
    },
    [OT_EG_SOC_DEV_I2C0] = {
        .type = TYPE_OT_I2C,
        .instance = IBEX_MAKE_INSTANCE_NUM(0),
        .memmap = MEMMAPENTRIES(
            { .base = 0x40080000u }
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_STRING_PROP(OT_COMMON_DEV_ID, "i2c0"),
            IBEX_DEV_STRING_PROP("clock-name", "peri.io_div4")
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 77),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(1, PLIC, 78),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(2, PLIC, 79),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(3, PLIC, 80),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(4, PLIC, 81),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(5, PLIC, 82),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(6, PLIC, 83),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(7, PLIC, 84),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(8, PLIC, 85),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(9, PLIC, 86),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(10, PLIC, 87),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(11, PLIC, 88),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(12, PLIC, 89),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(13, PLIC, 90),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(14, PLIC, 91),
            OT_EG_SOC_GPIO_ALERT(0, 6)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("clock-src", CLKMGR)
        )
    },
    [OT_EG_SOC_DEV_I2C1] = {
        .type = TYPE_OT_I2C,
        .instance = IBEX_MAKE_INSTANCE_NUM(1),
        .memmap = MEMMAPENTRIES(
            { .base = 0x40090000u }
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_STRING_PROP(OT_COMMON_DEV_ID, "i2c1"),
            IBEX_DEV_STRING_PROP("clock-name", "peri.io_div4")
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 92),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(1, PLIC, 93),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(2, PLIC, 94),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(3, PLIC, 95),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(4, PLIC, 96),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(5, PLIC, 97),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(6, PLIC, 98),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(7, PLIC, 99),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(8, PLIC, 100),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(9, PLIC, 101),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(10, PLIC, 102),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(11, PLIC, 103),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(12, PLIC, 104),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(13, PLIC, 105),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(14, PLIC, 106),
            OT_EG_SOC_GPIO_ALERT(0, 7)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("clock-src", CLKMGR)
        )
    },
    [OT_EG_SOC_DEV_I2C2] = {
        .type = TYPE_OT_I2C,
        .instance = IBEX_MAKE_INSTANCE_NUM(2),
        .memmap = MEMMAPENTRIES(
            { .base = 0x400a0000u }
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_STRING_PROP(OT_COMMON_DEV_ID, "i2c2"),
            IBEX_DEV_STRING_PROP("clock-name", "peri.io_div4")
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 107),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(1, PLIC, 108),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(2, PLIC, 109),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(3, PLIC, 110),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(4, PLIC, 111),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(5, PLIC, 112),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(6, PLIC, 113),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(7, PLIC, 114),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(8, PLIC, 115),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(9, PLIC, 116),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(10, PLIC, 117),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(11, PLIC, 118),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(12, PLIC, 119),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(13, PLIC, 120),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(14, PLIC, 121),
            OT_EG_SOC_GPIO_ALERT(0, 8)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("clock-src", CLKMGR)
        )
    },
    [OT_EG_SOC_DEV_PAD_RING] = {
        .type = TYPE_OT_PAD_RING,
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_STRING_PROP(OT_COMMON_DEV_ID, "pad_ring"),
            IBEX_DEV_UINT_PROP("version", OT_PAD_RING_VERSION_EG)
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 0, PINMUX, OT_PINMUX_PAD_IN, 0),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 1, PINMUX, OT_PINMUX_PAD_IN, 1),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 2, PINMUX, OT_PINMUX_PAD_IN, 2),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 3, PINMUX, OT_PINMUX_PAD_IN, 3),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 4, PINMUX, OT_PINMUX_PAD_IN, 4),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 5, PINMUX, OT_PINMUX_PAD_IN, 5),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 6, PINMUX, OT_PINMUX_PAD_IN, 6),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 7, PINMUX, OT_PINMUX_PAD_IN, 7),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 8, PINMUX, OT_PINMUX_PAD_IN, 8),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 9, PINMUX, OT_PINMUX_PAD_IN, 9),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 10, PINMUX, OT_PINMUX_PAD_IN, 10),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 11, PINMUX, OT_PINMUX_PAD_IN, 11),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 12, PINMUX, OT_PINMUX_PAD_IN, 12),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 13, PINMUX, OT_PINMUX_PAD_IN, 13),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 14, PINMUX, OT_PINMUX_PAD_IN, 14),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 15, PINMUX, OT_PINMUX_PAD_IN, 15),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 16, PINMUX, OT_PINMUX_PAD_IN, 16),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 17, PINMUX, OT_PINMUX_PAD_IN, 17),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 18, PINMUX, OT_PINMUX_PAD_IN, 18),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 19, PINMUX, OT_PINMUX_PAD_IN, 19),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 20, PINMUX, OT_PINMUX_PAD_IN, 20),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 21, PINMUX, OT_PINMUX_PAD_IN, 21),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 22, PINMUX, OT_PINMUX_PAD_IN, 22),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 23, PINMUX, OT_PINMUX_PAD_IN, 23),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 24, PINMUX, OT_PINMUX_PAD_IN, 24),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 25, PINMUX, OT_PINMUX_PAD_IN, 25),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 26, PINMUX, OT_PINMUX_PAD_IN, 26),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 27, PINMUX, OT_PINMUX_PAD_IN, 27),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 28, PINMUX, OT_PINMUX_PAD_IN, 28),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 29, PINMUX, OT_PINMUX_PAD_IN, 29),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 30, PINMUX, OT_PINMUX_PAD_IN, 30),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 31, PINMUX, OT_PINMUX_PAD_IN, 31),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 32, PINMUX, OT_PINMUX_PAD_IN, 32),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 33, PINMUX, OT_PINMUX_PAD_IN, 33),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 34, PINMUX, OT_PINMUX_PAD_IN, 34),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 35, PINMUX, OT_PINMUX_PAD_IN, 35),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 36, PINMUX, OT_PINMUX_PAD_IN, 36),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 37, PINMUX, OT_PINMUX_PAD_IN, 37),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 38, PINMUX, OT_PINMUX_PAD_IN, 38),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 39, PINMUX, OT_PINMUX_PAD_IN, 39),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 40, PINMUX, OT_PINMUX_PAD_IN, 40),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 41, PINMUX, OT_PINMUX_PAD_IN, 41),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 42, PINMUX, OT_PINMUX_PAD_IN, 42),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 43, PINMUX, OT_PINMUX_PAD_IN, 43),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 44, PINMUX, OT_PINMUX_PAD_IN, 44),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 45, PINMUX, OT_PINMUX_PAD_IN, 45),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 46, PINMUX, OT_PINMUX_PAD_IN, 46),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 47, PINMUX, OT_PINMUX_PAD_IN, 47),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 48, PINMUX, OT_PINMUX_PAD_IN, 48),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 49, PINMUX, OT_PINMUX_PAD_IN, 49),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 50, PINMUX, OT_PINMUX_PAD_IN, 50),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 51, PINMUX, OT_PINMUX_PAD_IN, 51),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 52, PINMUX, OT_PINMUX_PAD_IN, 52),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 53, PINMUX, OT_PINMUX_PAD_IN, 53),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 54, PINMUX, OT_PINMUX_PAD_IN, 54),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 55, PINMUX, OT_PINMUX_PAD_IN, 55),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 56, PINMUX, OT_PINMUX_PAD_IN, 56),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 57, PINMUX, OT_PINMUX_PAD_IN, 57),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 58, PINMUX, OT_PINMUX_PAD_IN, 58),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 59, PINMUX, OT_PINMUX_PAD_IN, 59),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 60, PINMUX, OT_PINMUX_PAD_IN, 60),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 61, PINMUX, OT_PINMUX_PAD_IN, 61),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, 62, PINMUX, OT_PINMUX_PAD_IN, 62),
            OT_EG_SOC_SIGNAL(OT_PAD_RING_IN, OT_EG_PAD_POR_N, RSTMGR,
                             OT_RSTMGR_POR_NI, 0)
        )
    },
    [OT_EG_SOC_DEV_PATTGEN] = {
        .type = TYPE_OT_PATTGEN,
        .memmap = MEMMAPENTRIES(
            { .base = 0x400e0000u }
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_STRING_PROP(OT_COMMON_DEV_ID, "pattgen")
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 122),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(1, PLIC, 123),
            OT_EG_SOC_SIGNAL(OT_PATTGEN_OUTPUT, 0, PINMUX,
                             OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_PATTGEN_PDA0_TX),
            OT_EG_SOC_SIGNAL(OT_PATTGEN_OUTPUT, 1, PINMUX,
                             OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_PATTGEN_PCL0_TX),
            OT_EG_SOC_SIGNAL(OT_PATTGEN_OUTPUT, 2, PINMUX,
                             OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_PATTGEN_PDA1_TX),
            OT_EG_SOC_SIGNAL(OT_PATTGEN_OUTPUT, 3, PINMUX,
                             OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_PATTGEN_PCL1_TX),
            OT_EG_SOC_GPIO_ALERT(0, 9)
        )
    },
    [OT_EG_SOC_DEV_TIMER] = {
        .type = TYPE_OT_TIMER,
        .memmap = MEMMAPENTRIES(
            { .base = 0x40100000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO(0, HART, IRQ_M_TIMER),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 124),
            OT_EG_SOC_GPIO_ALERT(0, 10)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("clock-src", CLKMGR)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_STRING_PROP("clock-name", "timers.io_div4")
        ),
    },
    [OT_EG_SOC_DEV_OTP_CTRL] = {
        .type = TYPE_OT_OTP_EG,
        .cfg = &ot_eg_soc_otp_ctrl_configure,
        .memmap = MEMMAPENTRIES(
            { .base = 0x40130000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 125),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(1, PLIC, 126),
            OT_EG_SOC_GPIO_ALERT(0, 11),
            OT_EG_SOC_GPIO_ALERT(1, 12),
            OT_EG_SOC_GPIO_ALERT(2, 13),
            OT_EG_SOC_GPIO_ALERT(3, 14),
            OT_EG_SOC_GPIO_ALERT(4, 15),
            OT_EG_SOC_RSP(OT_PWRMGR_OTP, PWRMGR)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("edn", EDN0),
            OT_EG_SOC_DEVLINK("backend", OTP_BACKEND)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_UINT_PROP("edn-ep", 1u)
        ),
    },
    [OT_EG_SOC_DEV_OTP_BACKEND] = {
        .type = TYPE_OT_OTP_OT_BE,
        .memmap = MEMMAPENTRIES(
            { .base = 0x40138000u }
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("parent", OTP_CTRL)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_UINT_PROP("write_ns", 25000u), /* 25 us */
            IBEX_DEV_UINT_PROP("read_ns", 5000u) /* 5 us */
        )
    },
    [OT_EG_SOC_DEV_LC_CTRL] = {
        .type = TYPE_OT_LC_CTRL,
        .memmap = MEMMAPENTRIES(
            { .base = 0x40140000u },
            { .base = LC_CTRL_TAP_MEMORY(OT_EG_LC_CTRL_TAP_TL_ADDR) }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_RSP(OT_PWRMGR_LC, PWRMGR),
            OT_EG_SOC_GPIO_ALERT(0, 16),
            OT_EG_SOC_GPIO_ALERT(1, 17),
            OT_EG_SOC_GPIO_ALERT(2, 18),
            /*
             * @todo: check for missing life cycle broadcast signal connections
             * and add them when the required supporting HW is available.
             */
            /* Splitters for signals that go to many blocks. */
            OT_EG_SOC_D2S(OT_LC_BROADCAST, OT_LC_HW_DEBUG_EN, LC_HW_DEBUG),
            OT_EG_SOC_D2S(OT_LC_BROADCAST, OT_LC_ESCALATE_EN, LC_ESCALATE),
            OT_EG_SOC_D2S(OT_LC_BROADCAST, OT_LC_SEED_HW_RD_EN, LC_SEED_HW_RD),
            OT_EG_SOC_D2S(OT_LC_BROADCAST, OT_LC_CREATOR_SEED_SW_RW_EN,
                          LC_CREATOR_SEED_SW_RW),
            /* Signals to ibex_wrapper */
            OT_EG_SOC_SIGNAL(OT_LC_BROADCAST, OT_LC_CPU_EN, IBEX_WRAPPER,
                             OT_IBEX_WRAPPER_CPU_EN, OT_IBEX_LC_CTRL_CPU_EN),
            /* Signals to keymgr */
            OT_EG_SOC_SIGNAL(OT_LC_BROADCAST, OT_LC_KEYMGR_EN, KEYMGR,
                             OT_KEYMGR_ENABLE, 0),
            /* Signals to flash_ctrl */
            OT_EG_SOC_SIGNAL(OT_LC_BROADCAST, OT_LC_OWNER_SEED_SW_RW_EN,
                             FLASH_CTRL, OT_LC_BROADCAST,
                             OT_FLASH_LC_OWNER_SEED_SW_RW_EN),
            OT_EG_SOC_SIGNAL(OT_LC_BROADCAST, OT_LC_ISO_PART_SW_RD_EN,
                             FLASH_CTRL, OT_LC_BROADCAST,
                             OT_FLASH_LC_ISO_PART_SW_RD_EN),
            OT_EG_SOC_SIGNAL(OT_LC_BROADCAST, OT_LC_ISO_PART_SW_WR_EN,
                             FLASH_CTRL, OT_LC_BROADCAST,
                             OT_FLASH_LC_ISO_PART_SW_WR_EN),
            OT_EG_SOC_SIGNAL(OT_LC_BROADCAST, OT_LC_NVM_DEBUG_EN, FLASH_CTRL,
                             OT_LC_BROADCAST, OT_FLASH_LC_NVM_DEBUG_EN),
            OT_EG_SOC_SIGNAL(OT_LC_BROADCAST, OT_LC_RMA, FLASH_CTRL,
                             OT_LC_BROADCAST, OT_FLASH_LC_RMA),
            /* Signals to OTP */
            OT_EG_SOC_SIGNAL(OT_LC_BROADCAST, OT_LC_CHECK_BYP_EN, OTP_CTRL,
                             OT_LC_BROADCAST, OT_OTP_LC_CHECK_BYP_EN),
            /* Signals to pwrmgr and rv_dm */
            OT_EG_SOC_D2S(OT_LC_BROADCAST, OT_LC_DFT_EN, LC_DFT)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("otp-ctrl", OTP_CTRL),
            OT_EG_SOC_DEVLINK("kmac", KMAC)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_UINT_PROP("silicon_creator_id", 0x4001u),
            IBEX_DEV_UINT_PROP("product_id", 0x0002u),
            IBEX_DEV_UINT_PROP("revision_id", 0x1u),
            IBEX_DEV_BOOL_PROP("volatile_raw_unlock", false),
            IBEX_DEV_UINT_PROP("kmac-app", 1u)
        )
    },
    [OT_EG_SOC_DEV_ALERT_HANDLER] = {
        .type = TYPE_OT_ALERT,
        .memmap = MEMMAPENTRIES(
            { .base = 0x40150000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 127),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(1, PLIC, 128),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(2, PLIC, 129),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(3, PLIC, 130),
            OT_EG_SOC_GPIO_ESCALATE(0, IBEX_WRAPPER, 0),
            OT_EG_SOC_GPIO_ESCALATE(1, LC_CTRL, 0),
            OT_EG_SOC_GPIO_ESCALATE(2, LC_CTRL, 1),
            OT_EG_SOC_GPIO_ESCALATE(3, PWRMGR, 0)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("clock-src", CLKMGR),
            OT_EG_SOC_DEVLINK("edn", EDN0)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_UINT_PROP("n_alerts", 65u),
            IBEX_DEV_UINT_PROP("n_classes", 4u),
            IBEX_DEV_UINT_PROP("n_lpg", 22u),
            IBEX_DEV_UINT_PROP("edn-ep", 4u),
            IBEX_DEV_STRING_PROP("clock-name", "secure.io_div4"),
            IBEX_DEV_STRING_PROP("clock-name-edn", "secure.main")
        ),
    },
    [OT_EG_SOC_DEV_SPI_HOST0] = {
        .type = TYPE_OT_SPI_HOST,
        .instance = IBEX_MAKE_INSTANCE_NUM(0),
        .memmap = MEMMAPENTRIES(
            { .base = 0x40300000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 131),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(1, PLIC, 132),
            OT_EG_SOC_GPIO_ALERT(0, 19)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("clock-src", CLKMGR)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_STRING_PROP(OT_COMMON_DEV_ID, "spi0"),
            IBEX_DEV_UINT_PROP("bus-num", 0),
            IBEX_DEV_STRING_PROP("clock-name", "peri.io"),
            IBEX_DEV_UINT_PROP("version", 2u)
        ),
    },
    [OT_EG_SOC_DEV_SPI_HOST1] = {
        .type = TYPE_OT_SPI_HOST,
        .instance = IBEX_MAKE_INSTANCE_NUM(1),
        .memmap = MEMMAPENTRIES(
            { .base = 0x40310000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 133),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(1, PLIC, 134),
            OT_EG_SOC_GPIO_ALERT(0, 20)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("clock-src", CLKMGR)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_STRING_PROP(OT_COMMON_DEV_ID, "spi1"),
            IBEX_DEV_UINT_PROP("bus-num", 1),
            IBEX_DEV_STRING_PROP("clock-name", "peri.io_div2"),
            IBEX_DEV_UINT_PROP("version", 2u)
        ),
    },
    [OT_EG_SOC_DEV_USBDEV] = {
        .type = TYPE_OT_USBDEV,
        .instance = IBEX_MAKE_INSTANCE_NUM(0),
        .cfg = &ot_eg_soc_usbdev_configure,
        .memmap = MEMMAPENTRIES(
            { .base = 0x40320000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 135),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(1, PLIC, 136),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(2, PLIC, 137),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(3, PLIC, 138),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(4, PLIC, 139),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(5, PLIC, 140),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(6, PLIC, 141),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(7, PLIC, 142),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(8, PLIC, 143),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(9, PLIC, 144),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(10, PLIC, 145),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(11, PLIC, 146),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(12, PLIC, 147),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(13, PLIC, 148),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(14, PLIC, 149),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(15, PLIC, 150),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(16, PLIC, 151),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(17, PLIC, 152),
            OT_EG_SOC_SIGNAL(OT_USBDEV_WKUP, 0, PWRMGR,
                             OT_PWRMGR_WKUP, OT_PWRMGR_WAKEUP_USBDEV),
            OT_EG_SOC_GPIO_ALERT(0, 21)
            /* The VBUS sense pin is handled by a chardev */
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("clock-src", CLKMGR)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_STRING_PROP(OT_COMMON_DEV_ID, "usbdev"),
            IBEX_DEV_STRING_PROP("clock-name", "peri.usb"),
            IBEX_DEV_STRING_PROP("clock-name-aon", "aon")
        ),
    },
    [OT_EG_SOC_DEV_PWRMGR] = {
        .type = TYPE_OT_PWRMGR,
        .memmap = MEMMAPENTRIES(
            { .base = 0x40400000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 153),
            OT_EG_SOC_GPIO_ALERT(0, 22),
            OT_EG_SOC_REQ(OT_PWRMGR_OTP, OTP_CTRL),
            OT_EG_SOC_REQ(OT_PWRMGR_LC, LC_CTRL),
            OT_EG_SOC_SIGNAL(OT_PWRMGR_CPU_EN, 0, IBEX_WRAPPER,
                             OT_IBEX_WRAPPER_CPU_EN,
                             OT_IBEX_PWRMGR_CPU_EN),
            /* todo: add pwmgr GPIO strap when Earlgrey GPIO is updated */
            OT_EG_SOC_SIGNAL(OT_PWRMGR_SLEEP_EN, 0, PINMUX,
                             OT_PINMUX_SLEEP_EN, 0),
            OT_EG_SOC_SIGNAL(OT_PWRMGR_RST_REQ, 0, RSTMGR,
                             OT_RSTMGR_RST_REQ, 0)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("clock-ctrl", AST)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_STRING_PROP("clocks", "main,io,usb"),
            IBEX_DEV_UINT_PROP("num-rom", 1u),
            IBEX_DEV_UINT_PROP("version", OT_PWRMGR_VERSION_EG_1_0_0)
        ),
    },
    [OT_EG_SOC_DEV_RSTMGR] = {
        .type = TYPE_OT_RSTMGR,
        .memmap = MEMMAPENTRIES(
            { .base = 0x40410000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_SIGNAL(OT_RSTMGR_SW_RST, 0, PWRMGR, \
                                   OT_PWRMGR_SW_RST, 0),
            OT_EG_SOC_GPIO_ALERT(0, 23),
            OT_EG_SOC_GPIO_ALERT(1, 24)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_UINT_PROP("version", OT_RSTMGR_VERSION_EG_1_0_0)
        ),
    },
    [OT_EG_SOC_DEV_CLKMGR] = {
        .type = TYPE_OT_CLKMGR,
        .memmap = MEMMAPENTRIES(
            { .base = 0x40420000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_ALERT(0, 25),
            OT_EG_SOC_GPIO_ALERT(1, 26)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("clock-src", AST)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_UINT_PROP("version", OT_CLKMGR_VERSION_EG_1_0_0)
        ),
    },
    [OT_EG_SOC_DEV_SYSRST_CTRL] = {
        .type = TYPE_OT_SYSRST_CTRL,
        .memmap = MEMMAPENTRIES(
            { .base = 0x40430000u }
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_STRING_PROP(OT_COMMON_DEV_ID, "sysrst_ctrl")
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 154),
            OT_EG_SOC_SIGNAL(OT_SYSRST_CTRL_WKUP_REQ, 0, PWRMGR,
                             OT_PWRMGR_WKUP, OT_PWRMGR_WAKEUP_SYSRST),
            OT_EG_SOC_SIGNAL(OT_SYSRST_CTRL_RST_REQ, 0, PWRMGR,
                             OT_PWRMGR_RST, OT_EG_RESET_SYSRST_CTRL),
            OT_EG_SOC_SIGNAL(OT_SYSRST_CTRL_OUTPUT, 0, PINMUX,
                             OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_SYSRST_CTRL_AON_BAT_DISABLE),
            OT_EG_SOC_SIGNAL(OT_SYSRST_CTRL_OUTPUT, 1, PINMUX,
                             OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_DIO_SYSRST_CTRL_AON_EC_RST_L),
            OT_EG_SOC_SIGNAL(OT_SYSRST_CTRL_OUTPUT, 2, PINMUX,
                             OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_SYSRST_CTRL_AON_PWRB_OUT),
            OT_EG_SOC_SIGNAL(OT_SYSRST_CTRL_OUTPUT, 3, PINMUX,
                             OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_SYSRST_CTRL_AON_KEY0_OUT),
            OT_EG_SOC_SIGNAL(OT_SYSRST_CTRL_OUTPUT, 4, PINMUX,
                             OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_SYSRST_CTRL_AON_KEY1_OUT),
            OT_EG_SOC_SIGNAL(OT_SYSRST_CTRL_OUTPUT, 5, PINMUX,
                             OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_SYSRST_CTRL_AON_KEY2_OUT),
            OT_EG_SOC_SIGNAL(OT_SYSRST_CTRL_OUTPUT, 6, PINMUX,
                             OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_SYSRST_CTRL_AON_Z3_WAKEUP),
            OT_EG_SOC_SIGNAL(OT_SYSRST_CTRL_OUTPUT, 7, PINMUX,
                             OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_DIO_SYSRST_CTRL_AON_FLASH_WP_L),
            OT_EG_SOC_GPIO_ALERT(0, 27)
        )
    },
    [OT_EG_SOC_DEV_ADC_CTRL] = {
        .type = TYPE_OT_ADC_CTRL,
        .memmap = MEMMAPENTRIES(
            { .base = 0x40440000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 155),
            OT_EG_SOC_SIGNAL(OT_ADC_CTRL_WKUP, 0, PWRMGR,
                             OT_PWRMGR_WKUP, OT_PWRMGR_WAKEUP_ADC_CTRL),
            OT_EG_SOC_GPIO_ALERT(0, 28)
        )
    },
    [OT_EG_SOC_DEV_PWM] = {
        .type = TYPE_OT_PWM,
        .memmap = MEMMAPENTRIES(
            { .base = 0x40450000u }
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_STRING_PROP(OT_COMMON_DEV_ID, "pwm")
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_SIGNAL(OT_PWM_OUTPUT, 0, PINMUX,
                             OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_PWM_AON_PWM0),
            OT_EG_SOC_SIGNAL(OT_PWM_OUTPUT, 1, PINMUX,
                             OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_PWM_AON_PWM1),
            OT_EG_SOC_SIGNAL(OT_PWM_OUTPUT, 2, PINMUX,
                             OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_PWM_AON_PWM2),
            OT_EG_SOC_SIGNAL(OT_PWM_OUTPUT, 3, PINMUX,
                             OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_PWM_AON_PWM3),
            OT_EG_SOC_SIGNAL(OT_PWM_OUTPUT, 4, PINMUX,
                             OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_PWM_AON_PWM4),
            OT_EG_SOC_SIGNAL(OT_PWM_OUTPUT, 5, PINMUX,
                             OT_PINMUX_PERIPH_OUT,
                             OT_PINMUX_EG_PERIPH_OUT_PWM_AON_PWM5),
            OT_EG_SOC_GPIO_ALERT(0, 29)
        )
    },
    [OT_EG_SOC_DEV_PINMUX] = {
        .type = TYPE_OT_PINMUX_EG,
        .memmap = MEMMAPENTRIES(
            { .base = 0x40460000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_ALERT(0, 30),
            OT_EG_SOC_SIGNAL(OT_PINMUX_WKUP, 0, PWRMGR,
                             OT_PWRMGR_WKUP, OT_PWRMGR_WAKEUP_PINMUX),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_SYSRST_CTRL_AON_AC_PRESENT,
                             SYSRST_CTRL, OT_SYSRST_CTRL_INPUT,
                             OT_SYSRST_CTRL_IN_AC_PRESENT),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_SYSRST_CTRL_AON_KEY0_IN,
                             SYSRST_CTRL, OT_SYSRST_CTRL_INPUT,
                             OT_SYSRST_CTRL_IN_KEY0),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_SYSRST_CTRL_AON_KEY1_IN,
                             SYSRST_CTRL, OT_SYSRST_CTRL_INPUT,
                             OT_SYSRST_CTRL_IN_KEY1),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_SYSRST_CTRL_AON_KEY2_IN,
                             SYSRST_CTRL, OT_SYSRST_CTRL_INPUT,
                             OT_SYSRST_CTRL_IN_KEY2),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_SYSRST_CTRL_AON_PWRB_IN,
                             SYSRST_CTRL, OT_SYSRST_CTRL_INPUT,
                             OT_SYSRST_CTRL_IN_PWRB),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_SYSRST_CTRL_AON_LID_OPEN,
                             SYSRST_CTRL, OT_SYSRST_CTRL_INPUT,
                             OT_SYSRST_CTRL_IN_LID_OPEN),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_DIO_SYSRST_CTRL_AON_EC_RST_L,
                             SYSRST_CTRL, OT_SYSRST_CTRL_INPUT,
                             OT_SYSRST_CTRL_IN_EC_RST_L),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_DIO_SYSRST_CTRL_AON_FLASH_WP_L,
                             SYSRST_CTRL, OT_SYSRST_CTRL_INPUT,
                             OT_SYSRST_CTRL_IN_FLASH_WP_L),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_USBDEV_SENSE,
                             USBDEV, OT_USBDEV_SENSE, 0),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_SPI_DEVICE_TPM_CSB,
                             SPI_DEVICE, OT_SPI_DEVICE_TPM_CSB_IN, 0),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 0, PAD_RING, OT_PAD_RING_OUT, 0),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 1, PAD_RING, OT_PAD_RING_OUT, 1),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 2, PAD_RING, OT_PAD_RING_OUT, 2),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 3, PAD_RING, OT_PAD_RING_OUT, 3),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 4, PAD_RING, OT_PAD_RING_OUT, 4),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 5, PAD_RING, OT_PAD_RING_OUT, 5),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 6, PAD_RING, OT_PAD_RING_OUT, 6),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 7, PAD_RING, OT_PAD_RING_OUT, 7),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 8, PAD_RING, OT_PAD_RING_OUT, 8),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 9, PAD_RING, OT_PAD_RING_OUT, 9),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 10, PAD_RING, OT_PAD_RING_OUT, 10),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 11, PAD_RING, OT_PAD_RING_OUT, 11),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 12, PAD_RING, OT_PAD_RING_OUT, 12),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 13, PAD_RING, OT_PAD_RING_OUT, 13),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 14, PAD_RING, OT_PAD_RING_OUT, 14),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 15, PAD_RING, OT_PAD_RING_OUT, 15),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 16, PAD_RING, OT_PAD_RING_OUT, 16),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 17, PAD_RING, OT_PAD_RING_OUT, 17),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 18, PAD_RING, OT_PAD_RING_OUT, 18),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 19, PAD_RING, OT_PAD_RING_OUT, 19),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 20, PAD_RING, OT_PAD_RING_OUT, 20),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 21, PAD_RING, OT_PAD_RING_OUT, 21),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 22, PAD_RING, OT_PAD_RING_OUT, 22),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 23, PAD_RING, OT_PAD_RING_OUT, 23),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 24, PAD_RING, OT_PAD_RING_OUT, 24),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 25, PAD_RING, OT_PAD_RING_OUT, 25),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 26, PAD_RING, OT_PAD_RING_OUT, 26),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 27, PAD_RING, OT_PAD_RING_OUT, 27),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 28, PAD_RING, OT_PAD_RING_OUT, 28),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 29, PAD_RING, OT_PAD_RING_OUT, 29),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 30, PAD_RING, OT_PAD_RING_OUT, 30),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 31, PAD_RING, OT_PAD_RING_OUT, 31),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 32, PAD_RING, OT_PAD_RING_OUT, 32),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 33, PAD_RING, OT_PAD_RING_OUT, 33),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 34, PAD_RING, OT_PAD_RING_OUT, 34),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 35, PAD_RING, OT_PAD_RING_OUT, 35),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 36, PAD_RING, OT_PAD_RING_OUT, 36),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 37, PAD_RING, OT_PAD_RING_OUT, 37),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 38, PAD_RING, OT_PAD_RING_OUT, 38),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 39, PAD_RING, OT_PAD_RING_OUT, 39),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 40, PAD_RING, OT_PAD_RING_OUT, 40),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 41, PAD_RING, OT_PAD_RING_OUT, 41),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 42, PAD_RING, OT_PAD_RING_OUT, 42),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 43, PAD_RING, OT_PAD_RING_OUT, 43),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 44, PAD_RING, OT_PAD_RING_OUT, 44),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 45, PAD_RING, OT_PAD_RING_OUT, 45),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 46, PAD_RING, OT_PAD_RING_OUT, 46),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 47, PAD_RING, OT_PAD_RING_OUT, 47),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 48, PAD_RING, OT_PAD_RING_OUT, 48),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 49, PAD_RING, OT_PAD_RING_OUT, 49),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 50, PAD_RING, OT_PAD_RING_OUT, 50),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 51, PAD_RING, OT_PAD_RING_OUT, 51),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 52, PAD_RING, OT_PAD_RING_OUT, 52),
            OT_EG_SOC_D2S(OT_PINMUX_PAD_OUT, OT_EG_PAD_SPI_DEV_D0,
                          PINMUX_SPI_DEV_SD0_OUT),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 54, PAD_RING, OT_PAD_RING_OUT, 54),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 55, PAD_RING, OT_PAD_RING_OUT, 55),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 56, PAD_RING, OT_PAD_RING_OUT, 56),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 57, PAD_RING, OT_PAD_RING_OUT, 57),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 58, PAD_RING, OT_PAD_RING_OUT, 58),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 59, PAD_RING, OT_PAD_RING_OUT, 59),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 60, PAD_RING, OT_PAD_RING_OUT, 60),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 61, PAD_RING, OT_PAD_RING_OUT, 61),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_OUT, 62, PAD_RING, OT_PAD_RING_OUT, 62),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 0, PAD_RING, OT_PAD_RING_ATTR, 0),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 1, PAD_RING, OT_PAD_RING_ATTR, 1),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 2, PAD_RING, OT_PAD_RING_ATTR, 2),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 3, PAD_RING, OT_PAD_RING_ATTR, 3),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 4, PAD_RING, OT_PAD_RING_ATTR, 4),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 5, PAD_RING, OT_PAD_RING_ATTR, 5),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 6, PAD_RING, OT_PAD_RING_ATTR, 6),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 7, PAD_RING, OT_PAD_RING_ATTR, 7),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 8, PAD_RING, OT_PAD_RING_ATTR, 8),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 9, PAD_RING, OT_PAD_RING_ATTR, 9),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 10, PAD_RING, OT_PAD_RING_ATTR, 10),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 11, PAD_RING, OT_PAD_RING_ATTR, 11),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 12, PAD_RING, OT_PAD_RING_ATTR, 12),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 13, PAD_RING, OT_PAD_RING_ATTR, 13),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 14, PAD_RING, OT_PAD_RING_ATTR, 14),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 15, PAD_RING, OT_PAD_RING_ATTR, 15),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 16, PAD_RING, OT_PAD_RING_ATTR, 16),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 17, PAD_RING, OT_PAD_RING_ATTR, 17),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 18, PAD_RING, OT_PAD_RING_ATTR, 18),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 19, PAD_RING, OT_PAD_RING_ATTR, 19),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 20, PAD_RING, OT_PAD_RING_ATTR, 20),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 21, PAD_RING, OT_PAD_RING_ATTR, 21),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 22, PAD_RING, OT_PAD_RING_ATTR, 22),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 23, PAD_RING, OT_PAD_RING_ATTR, 23),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 24, PAD_RING, OT_PAD_RING_ATTR, 24),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 25, PAD_RING, OT_PAD_RING_ATTR, 25),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 26, PAD_RING, OT_PAD_RING_ATTR, 26),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 27, PAD_RING, OT_PAD_RING_ATTR, 27),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 28, PAD_RING, OT_PAD_RING_ATTR, 28),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 29, PAD_RING, OT_PAD_RING_ATTR, 29),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 30, PAD_RING, OT_PAD_RING_ATTR, 30),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 31, PAD_RING, OT_PAD_RING_ATTR, 31),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 32, PAD_RING, OT_PAD_RING_ATTR, 32),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 33, PAD_RING, OT_PAD_RING_ATTR, 33),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 34, PAD_RING, OT_PAD_RING_ATTR, 34),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 35, PAD_RING, OT_PAD_RING_ATTR, 35),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 36, PAD_RING, OT_PAD_RING_ATTR, 36),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 37, PAD_RING, OT_PAD_RING_ATTR, 37),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 38, PAD_RING, OT_PAD_RING_ATTR, 38),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 39, PAD_RING, OT_PAD_RING_ATTR, 39),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 40, PAD_RING, OT_PAD_RING_ATTR, 40),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 41, PAD_RING, OT_PAD_RING_ATTR, 41),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 42, PAD_RING, OT_PAD_RING_ATTR, 42),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 43, PAD_RING, OT_PAD_RING_ATTR, 43),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 44, PAD_RING, OT_PAD_RING_ATTR, 44),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 45, PAD_RING, OT_PAD_RING_ATTR, 45),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 46, PAD_RING, OT_PAD_RING_ATTR, 46),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 47, PAD_RING, OT_PAD_RING_ATTR, 47),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 48, PAD_RING, OT_PAD_RING_ATTR, 48),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 49, PAD_RING, OT_PAD_RING_ATTR, 49),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 50, PAD_RING, OT_PAD_RING_ATTR, 50),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 51, PAD_RING, OT_PAD_RING_ATTR, 51),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 52, PAD_RING, OT_PAD_RING_ATTR, 52),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 53, PAD_RING, OT_PAD_RING_ATTR, 53),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 54, PAD_RING, OT_PAD_RING_ATTR, 54),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 55, PAD_RING, OT_PAD_RING_ATTR, 55),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 56, PAD_RING, OT_PAD_RING_ATTR, 56),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 57, PAD_RING, OT_PAD_RING_ATTR, 57),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 58, PAD_RING, OT_PAD_RING_ATTR, 58),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 59, PAD_RING, OT_PAD_RING_ATTR, 59),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 60, PAD_RING, OT_PAD_RING_ATTR, 60),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 61, PAD_RING, OT_PAD_RING_ATTR, 61),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PAD_ATTR, 62, PAD_RING, OT_PAD_RING_ATTR, 62),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO0,
                             GPIO, OT_GPIO_IN, 0),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO1,
                             GPIO, OT_GPIO_IN, 1),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO2,
                             GPIO, OT_GPIO_IN, 2),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO3,
                             GPIO, OT_GPIO_IN, 3),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO4,
                             GPIO, OT_GPIO_IN, 4),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO5,
                             GPIO, OT_GPIO_IN, 5),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO6,
                             GPIO, OT_GPIO_IN, 6),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO7,
                             GPIO, OT_GPIO_IN, 7),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO8,
                             GPIO, OT_GPIO_IN, 8),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO9,
                             GPIO, OT_GPIO_IN, 9),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO10,
                             GPIO, OT_GPIO_IN, 10),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO11,
                             GPIO, OT_GPIO_IN, 11),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO12,
                             GPIO, OT_GPIO_IN, 12),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO13,
                             GPIO, OT_GPIO_IN, 13),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO14,
                             GPIO, OT_GPIO_IN, 14),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO15,
                             GPIO, OT_GPIO_IN, 15),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO16,
                             GPIO, OT_GPIO_IN, 16),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO17,
                             GPIO, OT_GPIO_IN, 17),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO18,
                             GPIO, OT_GPIO_IN, 18),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO19,
                             GPIO, OT_GPIO_IN, 19),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO20,
                             GPIO, OT_GPIO_IN, 20),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO21,
                             GPIO, OT_GPIO_IN, 21),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO22,
                             GPIO, OT_GPIO_IN, 22),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO23,
                             GPIO, OT_GPIO_IN, 23),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO24,
                             GPIO, OT_GPIO_IN, 24),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO25,
                             GPIO, OT_GPIO_IN, 25),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO26,
                             GPIO, OT_GPIO_IN, 26),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO27,
                             GPIO, OT_GPIO_IN, 27),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO28,
                             GPIO, OT_GPIO_IN, 28),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO29,
                             GPIO, OT_GPIO_IN, 29),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO30,
                             GPIO, OT_GPIO_IN, 30),
            OT_EG_SOC_SIGNAL(OT_PINMUX_PERIPH_IN,
                             OT_PINMUX_EG_PERIPH_IN_GPIO_GPIO31,
                             GPIO, OT_GPIO_IN, 31)
        )
    },
    [OT_EG_SOC_DEV_AON_TIMER] = {
        .type = TYPE_OT_AON_TIMER,
        .memmap = MEMMAPENTRIES(
            { .base = 0x40470000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 156),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(1, PLIC, 157),
            OT_EG_SOC_SIGNAL(OT_AON_TIMER_WKUP, 0, PWRMGR, \
                             OT_PWRMGR_WKUP, OT_PWRMGR_WAKEUP_AON_TIMER),
            OT_EG_SOC_SIGNAL(OT_AON_TIMER_BARK, 0, IBEX_WRAPPER, \
                             OT_IBEX_WRAPPER_WDOG_BARK, 0),
            OT_EG_SOC_SIGNAL(OT_AON_TIMER_BITE, 0, PWRMGR, \
                             OT_PWRMGR_RST, OT_EG_RESET_AON_TIMER),
            OT_EG_SOC_GPIO_ALERT(0, 31)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("clock-src", CLKMGR)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_STRING_PROP("clock-name", "timers.io_div4"),
            IBEX_DEV_STRING_PROP("clock-name-aon", "timers.aon")
        ),
    },
    [OT_EG_SOC_DEV_AST] = {
        .type = TYPE_OT_AST_EG,
        .cfg = &ot_eg_soc_ast_configure,
        .memmap = MEMMAPENTRIES(
            { .base = 0x40480000u }
        ),
    },
    [OT_EG_SOC_DEV_SENSOR_CTRL] = {
        .type = TYPE_OT_SENSOR_EG,
        .memmap = MEMMAPENTRIES(
            { .base = 0x40490000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 158),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(1, PLIC, 159),
            OT_EG_SOC_SIGNAL(OT_SENSOR_WKUP, 0, PWRMGR,
                             OT_PWRMGR_WKUP, OT_PWRMGR_WAKEUP_SENSOR),
            OT_EG_SOC_GPIO_ALERT(0, 32),
            OT_EG_SOC_GPIO_ALERT(1, 33)
        ),
    },
    [OT_EG_SOC_DEV_SRAM_RET_CTRL] = {
        .type = TYPE_OT_SRAM_CTRL,
        .memmap = MEMMAPENTRIES(
            { .base = 0x40500000u },
            { .base = 0x40600000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_ALERT(0, 34)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("otp-ctrl", OTP_CTRL),
            OT_EG_SOC_DEVLINK("vmapper", VMAPPER)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_UINT_PROP("size", 0x1000u),
            IBEX_DEV_STRING_PROP(OT_COMMON_DEV_ID, "ret"),
            IBEX_DEV_BOOL_PROP("ifetch", false)
        ),
    },
    [OT_EG_SOC_DEV_FLASH_CTRL] = {
        .type = TYPE_OT_FLASH,
        .cfg = &ot_eg_soc_flash_ctrl_configure,
        .memmap = MEMMAPENTRIES(
            { .base = 0x41000000u },
            { .base = 0x41008000u },
            { .base = 0x20000000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 160),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(1, PLIC, 161),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(2, PLIC, 162),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(3, PLIC, 163),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(4, PLIC, 164),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(5, PLIC, 165),
            OT_EG_SOC_GPIO_ALERT(0, 35),
            OT_EG_SOC_GPIO_ALERT(1, 36),
            OT_EG_SOC_GPIO_ALERT(2, 37),
            OT_EG_SOC_GPIO_ALERT(3, 38),
            OT_EG_SOC_GPIO_ALERT(4, 39)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("vmapper", VMAPPER)
        ),
    },
    [OT_EG_SOC_DEV_AES] = {
        .type = TYPE_OT_AES,
        .memmap = MEMMAPENTRIES(
            { .base = 0x41100000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_ALERT(0, 42),
            OT_EG_SOC_GPIO_ALERT(1, 43)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("clock-src", CLKMGR),
            OT_EG_SOC_DEVLINK("edn", EDN0)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_STRING_PROP("clock-name", "trans.aes"),
            IBEX_DEV_UINT_PROP("edn-ep", 5u)
        ),
    },
    [OT_EG_SOC_DEV_HMAC] = {
        .type = TYPE_OT_HMAC,
        .memmap = MEMMAPENTRIES(
            { .base = 0x41110000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 166),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(1, PLIC, 167),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(2, PLIC, 168),
            OT_EG_SOC_GPIO_ALERT(0, 44)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("clock-src", CLKMGR)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_STRING_PROP("clock-name", "trans.hmac")
        ),
    },
    [OT_EG_SOC_DEV_KMAC] = {
        .type = TYPE_OT_KMAC,
        .memmap = MEMMAPENTRIES(
            { .base = 0x41120000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 169),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(1, PLIC, 170),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(2, PLIC, 171),
            OT_EG_SOC_GPIO_ALERT(0, 45),
            OT_EG_SOC_GPIO_ALERT(1, 46)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("clock-src", CLKMGR),
            OT_EG_SOC_DEVLINK("edn", EDN0)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_STRING_PROP("clock-name", "trans.kmac"),
            IBEX_DEV_UINT_PROP("edn-ep", 3u),
            IBEX_DEV_UINT_PROP("num-app", 3u)
        ),
    },
    [OT_EG_SOC_DEV_OTBN] = {
        .type = TYPE_OT_OTBN,
        .memmap = MEMMAPENTRIES(
            { .base = 0x41130000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 172),
            OT_EG_SOC_GPIO_ALERT(0, 47),
            OT_EG_SOC_GPIO_ALERT(1, 48)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("clock-src", CLKMGR),
            OT_EG_SOC_DEVLINK("edn-u", EDN0),
            OT_EG_SOC_DEVLINK("edn-r", EDN1)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_STRING_PROP("clock-name", "trans.otbn"),
            IBEX_DEV_UINT_PROP("edn-u-ep", 6u),
            IBEX_DEV_UINT_PROP("edn-r-ep", 0u)
        ),
    },
    [OT_EG_SOC_DEV_KEYMGR] = {
        .type = TYPE_OT_KEYMGR,
        .memmap = MEMMAPENTRIES(
            { .base = 0x41140000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 173),
            OT_EG_SOC_GPIO_ALERT(0, 49),
            OT_EG_SOC_GPIO_ALERT(1, 50)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("aes", AES),
            OT_EG_SOC_DEVLINK("edn", EDN0),
            OT_EG_SOC_DEVLINK("flash_ctrl", FLASH_CTRL),
            OT_EG_SOC_DEVLINK("kmac", KMAC),
            OT_EG_SOC_DEVLINK("lc-ctrl", LC_CTRL),
            OT_EG_SOC_DEVLINK("otbn", OTBN),
            OT_EG_SOC_DEVLINK("otp-ctrl", OTP_CTRL),
            OT_EG_SOC_DEVLINK("rom_ctrl", ROM_CTRL)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_UINT_PROP("edn-ep", 0u),
            IBEX_DEV_UINT_PROP("kmac-app", 0u)
        ),
    },
    [OT_EG_SOC_DEV_CSRNG] = {
        .type = TYPE_OT_CSRNG,
        .memmap = MEMMAPENTRIES(
            { .base = 0x41150000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 174),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(1, PLIC, 175),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(2, PLIC, 176),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(3, PLIC, 177),
            OT_EG_SOC_GPIO_ALERT(0, 51),
            OT_EG_SOC_GPIO_ALERT(1, 52)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("entropy-src", ENTROPY_SRC),
            OT_EG_SOC_DEVLINK("otp-ctrl", OTP_CTRL)
        ),
    },
    [OT_EG_SOC_DEV_ENTROPY_SRC] = {
        .type = TYPE_OT_ENTROPY_SRC,
        .memmap = MEMMAPENTRIES(
            { .base = 0x41160000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 178),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(1, PLIC, 179),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(2, PLIC, 180),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(3, PLIC, 181),
            OT_EG_SOC_GPIO_ALERT(0, 53),
            OT_EG_SOC_GPIO_ALERT(1, 54)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("noise-src", AST)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_UINT_PROP("version", 2)
        ),
    },
    [OT_EG_SOC_DEV_EDN0] = {
        .type = TYPE_OT_EDN,
        .memmap = MEMMAPENTRIES(
            { .base = 0x41170000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 182),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(1, PLIC, 183),
            OT_EG_SOC_GPIO_ALERT(0, 55),
            OT_EG_SOC_GPIO_ALERT(1, 56)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("csrng", CSRNG)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_UINT_PROP("csrng-app", 0u)
        ),
    },
    [OT_EG_SOC_DEV_EDN1] = {
        .type = TYPE_OT_EDN,
        .memmap = MEMMAPENTRIES(
            { .base = 0x41180000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_SYSBUS_IRQ(0, PLIC, 184),
            OT_EG_SOC_GPIO_SYSBUS_IRQ(1, PLIC, 185),
            OT_EG_SOC_GPIO_ALERT(0, 57),
            OT_EG_SOC_GPIO_ALERT(1, 58)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("csrng", CSRNG)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_UINT_PROP("csrng-app", 1u)
        ),
    },
    [OT_EG_SOC_DEV_SRAM_MAIN_CTRL] = {
        .type = TYPE_OT_SRAM_CTRL,
        .memmap = MEMMAPENTRIES(
            { .base = 0x411c0000u },
            { .base = 0x10000000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_ALERT(0, 59)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("otp-ctrl", OTP_CTRL),
            OT_EG_SOC_DEVLINK("vmapper", VMAPPER)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_UINT_PROP("size", SRAM_MAIN_SIZE),
            IBEX_DEV_STRING_PROP(OT_COMMON_DEV_ID, "ram"),
            IBEX_DEV_BOOL_PROP("ifetch", true)
        ),
    },
    [OT_EG_SOC_DEV_ROM_CTRL] = {
        .type = TYPE_OT_ROM_CTRL,
        .memmap = MEMMAPENTRIES(
            { .base = 0x411e0000u },
            { .base = 0x00008000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_SIGNAL(OT_ROM_CTRL_GOOD, 0, PWRMGR, \
                                   OT_PWRMGR_ROM_GOOD, 0),
            OT_EG_SOC_SIGNAL(OT_ROM_CTRL_DONE, 0, PWRMGR, \
                                   OT_PWRMGR_ROM_DONE, 0),
            OT_EG_SOC_GPIO_ALERT(0, 60)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("kmac", KMAC)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_STRING_PROP(OT_COMMON_DEV_ID, "rom"),
            IBEX_DEV_UINT_PROP("size", 0x8000u),
            IBEX_DEV_UINT_PROP("kmac-app", 2u)
        ),
    },
    [OT_EG_SOC_DEV_IBEX_WRAPPER] = {
        .type = TYPE_OT_IBEX_WRAPPER,
        .memmap = MEMMAPENTRIES(
            { .base = 0x411f0000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO_ALERT(0, 61),
            OT_EG_SOC_GPIO_ALERT(1, 62),
            OT_EG_SOC_GPIO_ALERT(2, 63),
            OT_EG_SOC_GPIO_ALERT(3, 64)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("edn", EDN0),
            OT_EG_SOC_DEVLINK("vmapper", VMAPPER)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_UINT_PROP("edn-ep", 7u),
            IBEX_DEV_UINT_PROP("num-regions", OT_EG_IBEX_WRAPPER_NUM_REGIONS)
        ),
    },
    [OT_EG_SOC_DEV_RV_DM] = {
        .type = TYPE_PULP_RV_DM,
        .memmap = MEMMAPENTRIES(
            { .base = PULP_DM_BASE },
            { .base = 0x41200000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_DM_CONNECTION(OT_EG_SOC_DEV_DM, 0),
            OT_EG_SOC_DM_CONNECTION(OT_EG_SOC_DEV_DM, 1),
            OT_EG_SOC_DM_CONNECTION(OT_EG_SOC_DEV_DM, 2),
            OT_EG_SOC_DM_CONNECTION(OT_EG_SOC_DEV_DM, 3),
            OT_EG_SOC_GPIO_ALERT(0, 40)
        ),
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("otp-ctrl", OTP_CTRL)
        ),
    },
    [OT_EG_SOC_DEV_DM_LC_CTRL] = {
        .type = TYPE_OT_DM_TL,
        .link = IBEXDEVICELINKDEFS(
            OT_EG_SOC_DEVLINK("dtm", LC_CTRL_DTM),
            OT_EG_SOC_DEVLINK("tl_dev", LC_CTRL)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_UINT_PROP("dmi_addr", OT_EG_LC_CTRL_TAP_DMI_ADDR),
            IBEX_DEV_UINT_PROP("dmi_size", OT_EG_LC_CTRL_TAP_DMI_SIZE),
            IBEX_DEV_UINT_PROP("tl_addr", OT_EG_LC_CTRL_TAP_TL_ADDR),
            IBEX_DEV_STRING_PROP("tl_as_name", OT_EG_LC_CTRL_TAP_AS)
        )
    },
    [OT_EG_SOC_DEV_PLIC] = {
        .type = TYPE_SIFIVE_PLIC,
        .memmap = MEMMAPENTRIES(
            { .base = 0x48000000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO(1, HART, IRQ_M_EXT)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_STRING_PROP("hart-config", "M"),
            IBEX_DEV_UINT_PROP("hartid-base", 0u),
            /* note: should always be max_irq + 1 */
            IBEX_DEV_UINT_PROP("num-sources", 186u),
            IBEX_DEV_UINT_PROP("num-priorities", 3u),
            IBEX_DEV_UINT_PROP("priority-base", 0x0u),
            IBEX_DEV_UINT_PROP("pending-base", 0x1000u),
            IBEX_DEV_UINT_PROP("enable-base", 0x2000u),
            IBEX_DEV_UINT_PROP("enable-stride", 32u),
            IBEX_DEV_UINT_PROP("context-base", 0x200000u),
            IBEX_DEV_UINT_PROP("context-stride", 8u),
            IBEX_DEV_UINT_PROP("aperture-size", 0x4000000u)
        ),
    },
    [OT_EG_SOC_DEV_PLIC_EXT] = {
        .type = TYPE_OT_PLIC_EXT,
        .memmap = MEMMAPENTRIES(
            { .base = 0x4c000000u }
        ),
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_GPIO(0, HART, IRQ_M_SOFT),
            OT_EG_SOC_GPIO_ALERT(0, 41)
        ),
    },
    [OT_EG_SOC_DEV_VMAPPER] = {
        .type = TYPE_OT_VMAPPER,
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_STRING_PROP(OT_COMMON_DEV_ID, "soc"),
            IBEX_DEV_UINT_PROP("trans_count", OT_EG_IBEX_WRAPPER_NUM_REGIONS)
        ),
    },
    /* IRQ splitters */
    [OT_EG_SOC_SPLITTER_LC_HW_DEBUG] = {
        .type = TYPE_SPLIT_IRQ,
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_S2D(0, SRAM_MAIN_CTRL, OT_SRAM_CTRL_HW_DEBUG_EN, 0),
            OT_EG_SOC_S2D(1, PWRMGR, OT_PWRMGR_LC_HW_DEBUG_EN, 0),
            OT_EG_SOC_S2D(2, TAP_CTRL, TAP_CTRL_RBB_ENABLE, 0),
            OT_EG_SOC_S2D(3, RV_DM, PULP_RV_DM_LC_HW_DEBUG_EN, 0),
            OT_EG_SOC_S2D(4, CLKMGR, OT_CLKMGR_LC_HW_DEBUG_EN, 0)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_UINT_PROP("num-lines", 5u)
        )
    },
    [OT_EG_SOC_SPLITTER_LC_DFT] = {
        .type = TYPE_SPLIT_IRQ,
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_S2D(0, PWRMGR, OT_PWRMGR_LC_DFT_EN, 0),
            OT_EG_SOC_S2D(1, RV_DM, PULP_RV_DM_LC_DFT_EN, 0),
            OT_EG_SOC_S2D(2, OTP_CTRL, OT_LC_BROADCAST, OT_OTP_LC_DFT_EN)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_UINT_PROP("num-lines", 3u)
        )
    },
    [OT_EG_SOC_SPLITTER_LC_ESCALATE] = {
        .type = TYPE_SPLIT_IRQ,
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_S2D(0, OTP_CTRL, OT_LC_BROADCAST,
                          OT_OTP_LC_ESCALATE_EN),
            OT_EG_SOC_S2D(1, FLASH_CTRL, OT_LC_BROADCAST,
                          OT_FLASH_LC_ESCALATE_EN),
            OT_EG_SOC_S2D(2, AON_TIMER, OT_AON_TIMER_LC_ESCALATE, 0),
            OT_EG_SOC_S2D(3, SRAM_RET_CTRL, OT_SRAM_CTRL_LC_ESCALATE_EN, 0),
            OT_EG_SOC_S2D(4, SRAM_MAIN_CTRL, OT_SRAM_CTRL_LC_ESCALATE_EN, 0),
            OT_EG_SOC_S2D(5, AES, OT_AES_LC_ESCALATE_EN, 0),
            OT_EG_SOC_S2D(6, KMAC, OT_KMAC_LC_ESCALATE_EN, 0),
            OT_EG_SOC_S2D(7, OTBN, OT_OTBN_LC_ESCALATE_EN, 0)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_UINT_PROP("num-lines", 8u)
        )
    },
    [OT_EG_SOC_SPLITTER_LC_SEED_HW_RD] = {
        .type = TYPE_SPLIT_IRQ,
        .gpio = IBEXGPIOCONNDEFS(
          OT_EG_SOC_S2D(0, OTP_CTRL, OT_LC_BROADCAST,
                        OT_OTP_LC_SEED_HW_RD_EN),
          OT_EG_SOC_S2D(1, FLASH_CTRL, OT_LC_BROADCAST,
                        OT_FLASH_LC_SEED_HW_RD_EN)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_UINT_PROP("num-lines", 2u)
        )
    },
    [OT_EG_SOC_SPLITTER_LC_CREATOR_SEED_SW_RW] = {
        .type = TYPE_SPLIT_IRQ,
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_S2D(0, OTP_CTRL, OT_LC_BROADCAST,
                          OT_OTP_LC_CREATOR_SEED_SW_RW_EN),
            OT_EG_SOC_S2D(1, FLASH_CTRL, OT_LC_BROADCAST,
                          OT_FLASH_LC_CREATOR_SEED_SW_RW_EN)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_UINT_PROP("num-lines", 2u)
        )
    },
    [OT_EG_SOC_SPLITTER_PINMUX_SPI_DEV_SD0_OUT] = {
        .type = TYPE_SPLIT_IRQ,
        .gpio = IBEXGPIOCONNDEFS(
            OT_EG_SOC_S2D(0, PAD_RING, OT_PAD_RING_OUT, OT_EG_PAD_SPI_DEV_D0),
            OT_EG_SOC_S2D(1, SPI_DEVICE, OT_SPI_DEVICE_SDO_ATTR, 0)
        ),
        .prop = IBEXDEVICEPROPDEFS(
            IBEX_DEV_UINT_PROP("num-lines", 2u)
        )
    },
    /* clang-format on */
};

/* ------------------------------------------------------------------------ */
/* Type definitions */
/* ------------------------------------------------------------------------ */

/* Temporary storage for reset iteration */
typedef struct {
    OtEGSoCState *soc;
    ResettableChildCallback cb; /* the callback to call for each child */
    void *opaque; /* opaque data for the callback */
    ResetType type; /* type of reset */
} OtEgSocChildReset;

struct OtEGSoCClass {
    DeviceClass parent_class;
    DeviceRealize parent_realize;
    ResettablePhases parent_phases;
};

struct OtEGSoCState {
    SysBusDevice parent_obj;

    BusState *ot_bus; /* private OpenTitan bus */

    DeviceState **devices;
};

struct OtEGBoardState {
    DeviceState parent_obj;

    DeviceState **devices;

    /* optional SPI data flash (type of device) */
    char *spiflash[OT_EG_MTD_SPI_COUNT];
};

struct OtEGMachineState {
    MachineState parent_obj;

    ResettableState reset;

    bool no_epmp_cfg;
    bool ignore_elf_entry;
    bool verilator;
};

struct OtEGMachineClass {
    MachineClass parent_class;
    ResettablePhases parent_phases;
};

/* ------------------------------------------------------------------------ */
/* Device Configuration */
/* ------------------------------------------------------------------------ */

static void ot_eg_soc_ast_configure(DeviceState *dev, const IbexDeviceDef *def,
                                    DeviceState *parent)
{
    (void)def;
    (void)parent;

    bool verilator_mode =
        object_property_get_bool(qdev_get_machine(), "verilator", NULL);
    const char *clock_cfg;
    if (!verilator_mode) {
        /* EarlGrey/CW310 */
        clock_cfg = "main:24000000,io:24000000,usb:48000000,aon:250000";
    } else {
        clock_cfg = "main:500000,io:500000,usb:500000,aon:125000";
    }

    qdev_prop_set_string(dev, "topclocks", clock_cfg);
    /* Align icount virtual clock frequency with the active AST main clock */
    icount_set_freq_hz(!verilator_mode ? 24000000u : 500000u);
}

static void ot_eg_soc_dm_configure(DeviceState *dev, const IbexDeviceDef *def,
                                   DeviceState *parent)
{
    (void)def;
    (void)parent;

    QList *hart = qlist_new();
    qlist_append_int(hart, 0);
    qdev_prop_set_array(dev, "hart", hart);

    RISCVDMMemAttrs pulp_attrs = {
        .attrs = {
            .requester_id = PULP_RV_DM_REQUESTER_ID,
        },
    };
    qdev_prop_set_uint64(dev, "mta_dm", pulp_attrs.value);
}

static void ot_eg_soc_flash_ctrl_configure(
    DeviceState *dev, const IbexDeviceDef *def, DeviceState *parent)
{
    DriveInfo *dinfo = drive_get(IF_MTD, OT_EG_MTD_EFLASH, 0);
    (void)def;
    (void)parent;

    if (dinfo) {
        qdev_prop_set_drive_err(dev, "drive", blk_by_legacy_dinfo(dinfo),
                                &error_fatal);
    }
}

static void ot_eg_soc_hart_configure(DeviceState *dev, const IbexDeviceDef *def,
                                     DeviceState *parent)
{
    OtEGMachineState *ms = RISCV_OT_EG_MACHINE(qdev_get_machine());
    QList *pmp_cfg, *pmp_addr;
    (void)def;
    (void)parent;

    if (ms->no_epmp_cfg) {
        /* skip default PMP config */
        return;
    }

    pmp_cfg = qlist_new();
    for (unsigned ix = 0; ix < ARRAY_SIZE(ot_eg_pmp_cfgs); ix++) {
        qlist_append_int(pmp_cfg, ot_eg_pmp_cfgs[ix]);
    }
    qdev_prop_set_array(dev, "pmp_cfg", pmp_cfg);

    pmp_addr = qlist_new();
    for (unsigned ix = 0; ix < ARRAY_SIZE(ot_eg_pmp_addrs); ix++) {
        qlist_append_int(pmp_addr, ot_eg_pmp_addrs[ix]);
    }
    qdev_prop_set_array(dev, "pmp_addr", pmp_addr);

    qdev_prop_set_uint64(dev, "mseccfg", (uint64_t)OT_EG_MSECCFG);
}

static void ot_eg_soc_otp_ctrl_configure(
    DeviceState *dev, const IbexDeviceDef *def, DeviceState *parent)
{
    DriveInfo *dinfo = drive_get(IF_PFLASH, OT_EG_PFLASH_OTP, 0);
    (void)def;
    (void)parent;

    if (dinfo) {
        qdev_prop_set_drive_err(dev, "drive", blk_by_legacy_dinfo(dinfo),
                                &error_fatal);
    }
}

static void ot_eg_soc_tap_ctrl_configure(
    DeviceState *dev, const IbexDeviceDef *def, DeviceState *parent)
{
    (void)parent;
    (void)def;

    Chardev *chr;

    chr = ibex_get_chardev_by_id("taprbb");
    if (chr) {
        qdev_prop_set_chr(dev, "chardev", chr);
    }
}

static void ot_eg_soc_lc_ctrl_tap_ctrl_configure(
    DeviceState *dev, const IbexDeviceDef *def, DeviceState *parent)
{
    (void)parent;
    (void)def;

    Chardev *chr;

    chr = ibex_get_chardev_by_id("taprbb-lc-ctrl");
    if (chr) {
        qdev_prop_set_chr(dev, "chardev", chr);
    }
}

static void ot_eg_soc_spi_device_configure(
    DeviceState *dev, const IbexDeviceDef *def, DeviceState *parent)
{
    (void)parent;
    (void)def;

    Chardev *chr;

    chr = ibex_get_chardev_by_id("spidev");
    if (chr) {
        qdev_prop_set_chr(dev, "chardev", chr);
    }
}

static void ot_eg_soc_uart_configure(DeviceState *dev, const IbexDeviceDef *def,
                                     DeviceState *parent)
{
    (void)def;
    (void)parent;
    qdev_prop_set_chr(dev, "chardev", serial_hd(IBEX_GET_INSTANCE_NUM(def)));
}

static void ot_eg_soc_usbdev_configure(
    DeviceState *dev, const IbexDeviceDef *def, DeviceState *parent)
{
    (void)parent;
    (void)def;

    Chardev *chr;

    chr = ibex_get_chardev_by_id("usbdev-host");
    if (chr) {
        qdev_prop_set_chr(dev, "chardev-usb", chr);
    }
}

/* ------------------------------------------------------------------------ */
/* SoC */
/* ------------------------------------------------------------------------ */

static int ot_eg_soc_reset_child(Object *child, void *opaque)
{
    OtEgSocChildReset *cr = opaque;

    if (object_dynamic_cast(child, TYPE_SYS_BUS_DEVICE)) {
        /*
         * sysbus devices being connected to the OT bus, and the bus performing
         * its own children traversal to perform reset, skip this kind of
         * devices to avoid resetting each of them twice
         */
        return 0;
    }

    if (object_dynamic_cast(child, TYPE_RESETTABLE_INTERFACE)) {
        cr->cb(child, cr->opaque, cr->type);
    }

    /* resume with next child */
    return 0;
}

static void ot_eg_soc_reset_child_foreach(
    Object *obj, ResettableChildCallback cb, void *opaque, ResetType type)
{
    OtEGSoCState *s = RISCV_OT_EG_SOC(obj);

    OtEgSocChildReset r = {
        .soc = s,
        .cb = cb,
        .opaque = opaque,
        .type = type,
    };

    /* execute reset stage for each child */
    object_child_foreach(obj, &ot_eg_soc_reset_child, &r);
}

static void ot_eg_soc_hw_reset(void *opaque, int irq, int level)
{
    OtEGSoCState *s = opaque;

    g_assert(irq == 0);

    if (level) {
        resettable_reset(OBJECT(s), RESET_TYPE_WAKEUP);
    }
}

static void ot_eg_soc_reset_hold(Object *obj, ResetType type)
{
    OtEGSoCClass *c = RISCV_OT_EG_SOC_GET_CLASS(obj);
    OtEGSoCState *s = RISCV_OT_EG_SOC(obj);

    if (c->parent_phases.hold) {
        c->parent_phases.hold(obj, type);
    }

    /*
     * This function is called after all children have been reset_hold,
     * before any child has been reset_exit.
     *
     * Power-On-Reset: leave hart disabled on reset
     * PowerManager takes care of managing Ibex reset when ready
     */
    CPUState *cs = CPU(s->devices[OT_EG_SOC_DEV_HART]);
    cs->disabled = true;
}

static void ot_eg_soc_reset_exit(Object *obj, ResetType type)
{
    OtEGSoCClass *c = RISCV_OT_EG_SOC_GET_CLASS(obj);
    OtEGSoCState *s = RISCV_OT_EG_SOC(obj);

    if (c->parent_phases.exit) {
        c->parent_phases.exit(obj, type);
    }

    /* Kick off ROM check and boot */
    object_property_set_bool(OBJECT(s->devices[OT_EG_SOC_DEV_ROM_CTRL]), "load",
                             true, &error_fatal);
}

static void ot_eg_soc_realize(DeviceState *dev, Error **errp)
{
    OtEGSoCState *s = RISCV_OT_EG_SOC(dev);
    (void)errp;

    CPUState *cpu = CPU(s->devices[OT_EG_SOC_DEV_HART]);
    cpu->memory = get_system_memory();
    cpu->cpu_index = 0;

    /* Create the private bus on which all OpenTitan IPs are connected */
    s->ot_bus = BUS(object_new(TYPE_SYSTEM_BUS));
    qbus_init(s->ot_bus, sizeof(*s->ot_bus), TYPE_SYSTEM_BUS, DEVICE(s),
              "ot.bus");

    /* Link, define properties and realize devices, then connect GPIOs */
    ot_common_configure_devices_with_id(s->devices, s->ot_bus, "soc", false,
                                        ot_eg_soc_devices,
                                        ARRAY_SIZE(ot_eg_soc_devices));

    MemoryRegion *lc_ctrl_tap_mr = g_new0(MemoryRegion, 1u);
    memory_region_init(lc_ctrl_tap_mr, OBJECT(dev), OT_EG_LC_CTRL_TAP_XBAR,
                       OT_EG_LC_CTRL_TAP_TL_SIZE);

    MemoryRegion *mrs[IBEX_MEMMAP_REGIDX_COUNT] = {
        [OT_EG_DEFAULT_MEMORY_REGION] = get_system_memory(),
        [OT_EG_LC_CTRL_TAP_MEMORY_REGION] = lc_ctrl_tap_mr,
    };
    ibex_map_devices_mask(s->devices, mrs, ot_eg_soc_devices,
                          ARRAY_SIZE(ot_eg_soc_devices),
                          IBEX_MEMMAP_MAKE_REG_MASK(
                              OT_EG_DEFAULT_MEMORY_REGION) |
                              IBEX_MEMMAP_MAKE_REG_MASK(
                                  OT_EG_LC_CTRL_TAP_MEMORY_REGION));
    Object *oas;
    AddressSpace *as = g_new0(AddressSpace, 1u);
    address_space_init(as, lc_ctrl_tap_mr, OT_EG_LC_CTRL_TAP_AS);
    oas = object_new(TYPE_OT_ADDRESS_SPACE);
    object_property_add_child(OBJECT(dev), as->name, oas);
    ot_address_space_set(OT_ADDRESS_SPACE(oas), as);

    qdev_connect_gpio_out_named(DEVICE(s->devices[OT_EG_SOC_DEV_RSTMGR]),
                                OT_RSTMGR_SOC_RST, 0,
                                qdev_get_gpio_in_named(DEVICE(s),
                                                       OT_EG_SOC_RST_REQ, 0));

    ot_common_check_rom_configuration();

    /* load kernel if provided */
    ibex_load_kernel(cpu);
}

static void ot_eg_soc_init(Object *obj)
{
    OtEGSoCState *s = RISCV_OT_EG_SOC(obj);

    s->devices = ibex_create_devices(ot_eg_soc_devices,
                                     ARRAY_SIZE(ot_eg_soc_devices), DEVICE(s));

    qdev_init_gpio_in_named(DEVICE(obj), &ot_eg_soc_hw_reset, OT_EG_SOC_RST_REQ,
                            1);
}

static void ot_eg_soc_class_init(ObjectClass *oc, const void *data)
{
    OtEGSoCClass *sc = RISCV_OT_EG_SOC_CLASS(oc);
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(dc);
    (void)data;

    resettable_class_set_parent_phases(rc, NULL, &ot_eg_soc_reset_hold,
                                       &ot_eg_soc_reset_exit,
                                       &sc->parent_phases);
    rc->child_foreach = &ot_eg_soc_reset_child_foreach;
    dc->realize = &ot_eg_soc_realize;
    dc->user_creatable = false;
}

static const TypeInfo ot_eg_soc_type_info = {
    .name = TYPE_RISCV_OT_EG_SOC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(OtEGSoCState),
    .instance_init = &ot_eg_soc_init,
    .class_init = &ot_eg_soc_class_init,
    .class_size = sizeof(OtEGSoCClass),
};

static void ot_eg_soc_register_types(void)
{
    type_register_static(&ot_eg_soc_type_info);
}

type_init(ot_eg_soc_register_types);

/* ------------------------------------------------------------------------ */
/* Board */
/* ------------------------------------------------------------------------ */

static void ot_eg_board_set_spiflash0(Object *obj, const char *value,
                                      Error **errp)
{
    OtEGBoardState *board = RISCV_OT_EG_BOARD(obj);
    (void)errp;

    g_free(board->spiflash[OT_EG_MTD_SPI0]);
    board->spiflash[OT_EG_MTD_SPI0] = g_strdup(value);
}

static void ot_eg_board_set_spiflash1(Object *obj, const char *value,
                                      Error **errp)
{
    OtEGBoardState *board = RISCV_OT_EG_BOARD(obj);
    (void)errp;

    g_free(board->spiflash[OT_EG_MTD_SPI1]);
    board->spiflash[OT_EG_MTD_SPI1] = g_strdup(value);
}

static void ot_eg_board_child_foreach(Object *obj, ResettableChildCallback cb,
                                      void *opaque, ResetType type)
{
    OtEGBoardState *s = RISCV_OT_EG_BOARD(obj);

    for (unsigned ix = 0; ix < OT_EG_BOARD_DEV_COUNT; ix++) {
        /* flash devices are optional */
        if (s->devices[ix]) {
            cb(OBJECT(s->devices[ix]), opaque, type);
        }
    }
}

static void ot_eg_board_realize(DeviceState *dev, Error **errp)
{
    OtEGBoardState *board = RISCV_OT_EG_BOARD(dev);

    DeviceState *proxy = board->devices[OT_EG_BOARD_DEV_PROXY];
    object_property_add_child(OBJECT(board), "proxy", OBJECT(proxy));
    if (!qdev_find_global_prop(OBJECT(proxy), "chardev")) {
        Chardev *chr = ibex_get_chardev_by_id("proxy");
        if (!chr) {
            chr = ibex_get_chardev_by_id("gpio");
        }
        if (chr) {
            qdev_prop_set_chr(proxy, "chardev", chr);
        }
    }
    qdev_realize_and_unref(proxy, NULL, &error_fatal);

    DeviceState *soc = board->devices[OT_EG_BOARD_DEV_SOC];
    object_property_add_child(OBJECT(board), "soc", OBJECT(soc));

    BusState *bus = sysbus_get_default();
    qdev_realize_and_unref(soc, bus, &error_fatal);

    for (unsigned fix = 0; fix < OT_EG_MTD_SPI_COUNT; fix++) {
        const char *flash_type = board->spiflash[OT_EG_MTD_SPI0 + fix];
        /*
         * skip this flash slot if no device type has been defined on the QEMU
         * command line
         */
        if (!flash_type) {
            continue;
        }

        /* qdev_new aborts if the specified device is not supported */
        DeviceState *flash = qdev_new(flash_type);

        if (!object_dynamic_cast(OBJECT(flash), TYPE_M25P80)) {
            error_setg(errp, "%s is not a SPI dataflash device", flash_type);
        }

        /*
         * retrieve the SPI host controller bus. Although each SPI host only
         * has one SPI bus, each bus name in QEMU needs to be unique. The SPI
         * host controller uses its bus-num property as a suffix for naming its
         * bus
         */
        DeviceState *spihost =
            RISCV_OT_EG_SOC(soc)->devices[OT_EG_SOC_DEV_SPI_HOST0 + fix];
        char *busname = g_strdup_printf("spi%u", fix);
        BusState *spibus = qdev_get_child_bus(spihost, busname);
        g_assert(spibus);

        /*
         * if a "drive" property for this bus/unit pair is defined on the QEMU
         * command line, assigned it to the flash device
         */
        DriveInfo *dinfo = drive_get(IF_MTD, (int)fix, 0);
        if (dinfo) {
            qdev_prop_set_drive_err(DEVICE(flash), "drive",
                                    blk_by_legacy_dinfo(dinfo), &error_fatal);
        }

        /* the flash device is a child of the board */
        char *flashname = g_strdup_printf("dataflash%u", fix);
        object_property_add_child(OBJECT(board), flashname, OBJECT(flash));
        /* connect it as a peripheral of the SPI host controller bus */
        ssi_realize_and_unref(flash, SSI_BUS(spibus), errp);

        board->devices[OT_EG_BOARD_DEV_FLASH0 + fix] = flash;

        /*
         * finally, connect the first CS line of the SPI controller to control
         * to select this SPI flash device
         */
        qemu_irq cs = qdev_get_gpio_in_named(flash, SSI_GPIO_CS, 0);
        qdev_connect_gpio_out_named(spihost, SSI_GPIO_CS, 0, cs);

        g_free(flashname);
        g_free(busname);
    }

    for (unsigned i2c_idx = 0; i2c_idx < 3; i2c_idx++) {
        DeviceState *i2cdev =
            RISCV_OT_EG_SOC(soc)->devices[OT_EG_SOC_DEV_I2C0 + i2c_idx];
        char *busname = g_strdup_printf("ot-i2c%u", i2c_idx);
        BusState *i2cbus = qdev_get_child_bus(i2cdev, busname);
        g_assert(i2cbus);

        /* PMOD I2C Sensor / Stretch / FRAM / EEPROM targets */
        static const uint8_t pmod_sensor_addrs[] = {
            0x10u, 0x1du, 0x22u, 0x29u, 0x30u, 0x40u, 0x51u, 0x52u, 0x59u, 0x7cu
        };
        for (size_t s_idx = 0; s_idx < ARRAY_SIZE(pmod_sensor_addrs); s_idx++) {
            DeviceState *sensor = qdev_new("pmod-i2c-sensor");
            qdev_prop_set_uint8(sensor, "address", pmod_sensor_addrs[s_idx]);
            char *sensor_name = g_strdup_printf("pmod-sensor%u-%02x", i2c_idx,
                                                pmod_sensor_addrs[s_idx]);
            object_property_add_child(OBJECT(board), sensor_name,
                                      OBJECT(sensor));
            qdev_realize_and_unref(sensor, i2cbus, &error_fatal);
            g_free(sensor_name);
        }

        g_free(busname);
    }

    DeviceState *pad_ring =
        RISCV_OT_EG_SOC(soc)->devices[OT_EG_SOC_DEV_PAD_RING];
    for (unsigned ix = 0; ix < OT_EG_PAD_COUNT; ix++) {
        qdev_connect_gpio_out_named(pad_ring, OT_PAD_RING_EXT_OUT, (int)ix,
                                    qdev_get_gpio_in_named(proxy,
                                                           OT_PROXY_PAD_IN,
                                                           (int)ix));
        qdev_connect_gpio_out_named(proxy, OT_PROXY_PAD_OUT, (int)ix,
                                    qdev_get_gpio_in_named(pad_ring,
                                                           OT_PAD_RING_EXT_IN,
                                                           (int)ix));
        qdev_connect_gpio_out_named(proxy, OT_PROXY_PAD_ATTR, (int)ix,
                                    qdev_get_gpio_in_named(pad_ring,
                                                           OT_PAD_RING_EXT_ATTR,
                                                           (int)ix));
    }
}

static void ot_eg_board_init(Object *obj)
{
    object_property_add_str(obj, "spiflash0", NULL, &ot_eg_board_set_spiflash0);
    object_property_set_description(obj, "spiflash0",
                                    "SPI dataflash on SPI0 bus");
    object_property_add_str(obj, "spiflash1", NULL, &ot_eg_board_set_spiflash1);
    object_property_set_description(obj, "spiflash1",
                                    "SPI dataflash on SPI1 bus");

    OtEGBoardState *s = RISCV_OT_EG_BOARD(obj);

    s->devices = g_new0(DeviceState *, OT_EG_BOARD_DEV_COUNT);
    s->devices[OT_EG_BOARD_DEV_SOC] = qdev_new(TYPE_RISCV_OT_EG_SOC);
    s->devices[OT_EG_BOARD_DEV_PROXY] = qdev_new(TYPE_OT_PROXY);
    qdev_prop_set_string(s->devices[OT_EG_BOARD_DEV_PROXY], OT_COMMON_DEV_ID,
                         "proxy");
    qdev_prop_set_uint8(s->devices[OT_EG_BOARD_DEV_PROXY], "version",
                        OT_PAD_RING_VERSION_EG);
}

static void ot_eg_board_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    (void)data;

    dc->realize = &ot_eg_board_realize;

    ResettableClass *rc = RESETTABLE_CLASS(oc);
    rc->child_foreach = &ot_eg_board_child_foreach;
}

static const TypeInfo ot_eg_board_type_info = {
    .name = TYPE_RISCV_OT_EG_BOARD,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(OtEGBoardState),
    .instance_init = &ot_eg_board_init,
    .class_init = &ot_eg_board_class_init,
};

static void ot_eg_board_register_types(void)
{
    type_register_static(&ot_eg_board_type_info);
}

type_init(ot_eg_board_register_types);

/* ------------------------------------------------------------------------ */
/* Machine */
/* ------------------------------------------------------------------------ */

static bool ot_eg_machine_get_no_epmp_cfg(Object *obj, Error **errp)
{
    OtEGMachineState *s = RISCV_OT_EG_MACHINE(obj);
    (void)errp;

    return s->no_epmp_cfg;
}

static void ot_eg_machine_set_no_epmp_cfg(Object *obj, bool value, Error **errp)
{
    OtEGMachineState *s = RISCV_OT_EG_MACHINE(obj);
    (void)errp;

    s->no_epmp_cfg = value;
}

static bool ot_eg_machine_get_ignore_elf_entry(Object *obj, Error **errp)
{
    OtEGMachineState *s = RISCV_OT_EG_MACHINE(obj);
    (void)errp;

    return s->ignore_elf_entry;
}

static void
ot_eg_machine_set_ignore_elf_entry(Object *obj, bool value, Error **errp)
{
    OtEGMachineState *s = RISCV_OT_EG_MACHINE(obj);
    (void)errp;

    s->ignore_elf_entry = value;
}

static bool ot_eg_machine_get_verilator(Object *obj, Error **errp)
{
    OtEGMachineState *s = RISCV_OT_EG_MACHINE(obj);
    (void)errp;

    return s->verilator;
}

static void ot_eg_machine_set_verilator(Object *obj, bool value, Error **errp)
{
    OtEGMachineState *s = RISCV_OT_EG_MACHINE(obj);
    (void)errp;

    s->verilator = value;
}

static ResettableState *ot_eg_machine_get_reset_state(Object *obj)
{
    OtEGMachineState *s = RISCV_OT_EG_MACHINE(obj);

    return &s->reset;
}

static void ot_eg_machine_child_foreach(Object *obj, ResettableChildCallback cb,
                                        void *opaque, ResetType type)
{
    Object *board = object_property_get_link(obj, "board", &error_fatal);

    cb(board, opaque, type);
}

static void ot_eg_machine_reset(MachineState *ms, ResetType reason)
{
    OtEGMachineState *s = RISCV_OT_EG_MACHINE(ms);

    g_assert(reason == RESET_TYPE_COLD);

    resettable_reset(OBJECT(s), reason);
}

static void ot_eg_machine_instance_init(Object *obj)
{
    OtEGMachineState *s = RISCV_OT_EG_MACHINE(obj);

    s->no_epmp_cfg = false;
    object_property_add_bool(obj, "no-epmp-cfg", &ot_eg_machine_get_no_epmp_cfg,
                             &ot_eg_machine_set_no_epmp_cfg);
    object_property_set_description(obj, "no-epmp-cfg",
                                    "Skip default ePMP configuration");
    object_property_add_bool(obj, "ignore-elf-entry",
                             &ot_eg_machine_get_ignore_elf_entry,
                             &ot_eg_machine_set_ignore_elf_entry);
    object_property_set_description(obj, "ignore-elf-entry",
                                    "Do not set vCPU PC with ELF entry point");
    object_property_add_bool(obj, "verilator", &ot_eg_machine_get_verilator,
                             &ot_eg_machine_set_verilator);
    object_property_set_description(obj, "verilator", "Use Verilator clocks");
}

static void ot_eg_machine_init(MachineState *state)
{
    DeviceState *dev = qdev_new(TYPE_RISCV_OT_EG_BOARD);

    object_property_add_child(OBJECT(state), "board", OBJECT(dev));

    qdev_realize(dev, NULL, &error_fatal);
}

static void ot_eg_machine_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    (void)data;

    mc->desc = "RISC-V Board compatible with OpenTitan EarlGrey FPGA platform";
    mc->init = ot_eg_machine_init;
    mc->reset = &ot_eg_machine_reset;
    mc->max_cpus = 1u;
    mc->default_cpus = 1u;

    /*
     * Implement the resettable interface to ensure the proper initialization
     * sequence.
     */
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    rc->get_state = &ot_eg_machine_get_reset_state;
    rc->child_foreach = &ot_eg_machine_child_foreach;
}

static const TypeInfo ot_eg_machine_type_info = {
    .name = TYPE_RISCV_OT_EG_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(OtEGMachineState),
    .instance_init = &ot_eg_machine_instance_init,
    .class_init = &ot_eg_machine_class_init,
    .interfaces = (InterfaceInfo[]){ { TYPE_RESETTABLE_INTERFACE }, {} },
};

static void ot_eg_machine_register_types(void)
{
    type_register_static(&ot_eg_machine_type_info);
}

type_init(ot_eg_machine_register_types);
