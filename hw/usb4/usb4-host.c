/*
 * USB4 / Thunderbolt 3 host interface (the "NHI" PCI function)
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project from the USB4
 * Specification 2.0 chapter 12 ("Host Interface Adapter Layer"). FreeBSD
 * sys/dev/thunderbolt/nhi_reg.h was used only as a cross-check of the
 * register offsets; no code was taken from it.
 *
 * What this file implements (docs/ARCHITECTURE.md section 4.1):
 *  - the PCI function: identity per profile, BAR0, PM, MSI, MSI-X, PCIe
 *    endpoint capability and the USB4 DVSEC when on a PCIe bus;
 *  - the Spec 2.0 section 12.6 register file in BAR0;
 *  - the transmit and receive descriptor ring engine (Spec 12.3, 12.4);
 *  - interrupt status, mask, vector allocation (Spec 12.5, 12.6.3.4);
 *  - host interface reset and host router reset;
 *  - the usb4 bus that device routers (usb4-device) plug into.
 *
 * Ring 0 carries control packets between the guest connection manager and
 * the fabric (usb4-fabric.c). Other rings can be programmed but carry no
 * traffic: TX descriptors on them are consumed and completed, and nothing
 * is ever received on them.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/bswap.h"
#include "qemu/range.h"
#include "qemu/cutils.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/pcie.h"
#include "hw/pci/msi.h"
#include "hw/pci/msix.h"
#include "hw/pci/pci_bridge.h"
#include "qemu/timer.h"
#include "qemu/main-loop.h"
#include "system/reset.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/hotplug.h"
#include "monitor/qdev.h"
#include "system/system.h"
#include "hw/usb/usb.h"
#include "hw/usb/hcd-xhci-pci.h"
#include "hw/usb/desc.h"
#include "hw/scsi/scsi.h"
#include "migration/vmstate.h"
#include "system/dma.h"
#include "system/block-backend.h"
#include "block/block-io.h"
#include "qom/object.h"
#include "usb4-fabric-int.h"
#include "ui/console.h"
#include "trace.h"

OBJECT_DECLARE_SIMPLE_TYPE(USB4Host, USB4_HOST)

/* ------------------------------------------------------------------ */
/* Constants                                                            */
/* ------------------------------------------------------------------ */

/*
 * Total Paths (Spec 12.6.3.1.1, Host Interface Capabilities). Rings
 * 0..N-1 exist for TX and RX. It must agree with the Max HopID the
 * fabric advertises for the host router's Host Interface adapter, so it
 * comes from the shared header when the fabric defines it. 3N = 48
 * interrupt causes fit in two status DWs.
 */
#ifdef USB4_HOST_IF_TOTAL_PATHS
#define USB4_HI_PATHS           USB4_HOST_IF_TOTAL_PATHS
#else
#define USB4_HI_PATHS           16
#endif
#define USB4_HI_CAUSES          (3 * USB4_HI_PATHS)
#define USB4_HI_ISR_DWORDS      DIV_ROUND_UP(USB4_HI_CAUSES, 32)
#define USB4_HI_IVAR_DWORDS     DIV_ROUND_UP(USB4_HI_CAUSES, 8)
#define USB4_HI_VAC_DWORDS      DIV_ROUND_UP(USB4_HI_PATHS, 8)
#define USB4_HI_MSIX_VECTORS    16     /* Spec 12.5.3: up to 16 */
#define USB4_HI_MAX_RING_SIZE   4096   /* Spec Table 12-20, 12-25 */
#define USB4_HI_MAX_BUF         4096   /* Data Length 0 means 4096 */
#define USB4_HI_RX_FIFO_DEPTH   128    /* ring 0 frames held for the guest */
#define USB4_HI_MAX_PORTS       8

/* BAR0 layout. Registers per Spec Table 12-10, MSI-X at the top. */
#define USB4_HI_BAR_SIZE        0x40000
#define USB4_HI_REGS_SIZE       0x3e000
#define USB4_HI_MSIX_TABLE      0x3e000
#define USB4_HI_MSIX_PBA        0x3f000

/* Spec Table 12-10 offsets. n is the ring (HopID). */
#define R_TX_BASE_LO            0x00000 /* + n * 0x10 */
#define R_RX_BASE_LO            0x08000 /* + n * 0x10 */
#define   R_RING_BASE_LO        0x0
#define   R_RING_BASE_HI        0x4
#define   R_RING_INDEX          0x8
#define   R_RING_SIZE           0xc
#define R_RX_VAC_CTRL           0x18c00 /* Spec 12.6.3.4.9 */
#define R_RX_VAC_STATUS         0x19400 /* Spec 12.6.3.4.10 */
#define R_TX_RING_CTRL          0x19800 /* + n * 0x20 */
#define R_RX_RING_CTRL          0x29800 /* + n * 0x20 */
#define R_RX_PDF_MASKS          0x29804 /* + n * 0x20 */
#define R_ISR                   0x37800 /* Spec 12.6.3.4.1 */
#define R_ISC                   0x37808 /* Spec 12.6.3.4.2 */
#define R_ISS                   0x37810 /* Spec 12.6.3.4.3 */
#define R_IMR                   0x38200 /* Spec 12.6.3.4.4 */
#define R_IMC                   0x38208 /* Spec 12.6.3.4.5 */
#define R_IMS                   0x38210 /* Spec 12.6.3.4.6 */
#define R_ITR                   0x38c00 /* Spec 12.6.3.4.7, 16 DWs */
#define R_IVAR                  0x38c40 /* Spec 12.6.3.4.8 */
#define R_HI_CAPS               0x39640 /* Spec 12.6.3.1.1 */
#define R_HI_RESET              0x39858 /* Spec 12.6.3.1.3 */
#define R_HI_CONTROL            0x39864 /* Spec 12.6.3.1.4 */
#define R_HI_CL1_ENABLE         0x39880 /* Spec 12.6.3.1.5 */
#define R_HI_CL2_ENABLE         0x39884 /* Spec 12.6.3.1.6 */
#define R_HR_RESET              0x39898 /* Spec 12.6.3.1.2 */
/* Intel firmware CM registers, tb3-alpine-ridge only (ICM-PROTOCOL.md 2). */
#define R_TB3_INMAIL_DATA       0x39900
#define R_TB3_INMAIL_CMD        0x39904
#define R_TB3_OUTMAIL_CMD       0x3990c
#define R_TB3_FW_STS            0x39944

/* Ring Control (Spec Tables 12-21 and 12-26). */
#define RING_CTRL_E2E           (1u << 28)
#define RING_CTRL_NS            (1u << 29)
#define RING_CTRL_RAW           (1u << 30)
#define RING_CTRL_VALID         (1u << 31)
#define TX_RING_CTRL_WMASK      0xf0000000u
#define RX_RING_CTRL_WMASK      0xf007f000u

/* Host Interface Control (Spec Table 12-14). */
#define HI_CONTROL_DISABLE_ISR_AUTO_CLEAR (1u << 17)

/* Descriptor DW2 (Spec Tables 12-6, 12-7, 12-8). */
#define DESC_LEN_MASK           0x00000fffu
#define DESC_EOF_PDF_SHIFT      12
#define DESC_SOF_PDF_SHIFT      16
#define DESC_CRC_ERROR          (1u << 20)   /* RX write-back */
#define DESC_DD                 (1u << 21)
#define DESC_RS                 (1u << 22)   /* TX, RX as posted */
#define DESC_BO                 (1u << 22)   /* RX write-back */
#define DESC_IE                 (1u << 23)
#define DESC_OFFSET_SHIFT       24

/* Interrupt causes (Spec 12.6.3.4.1, Figure 12-8). */
/*
 * Causes are packed by the profile's ring count: 16 on usb4-generic, 12
 * on tb3-alpine-ridge, where RX ring 0 is bit 12 (ICM-PROTOCOL.md 2.1).
 */
#define CAUSE_TX(s, n)          (n)
#define CAUSE_RX(s, n)          ((s)->paths + (n))
#define CAUSE_VACANCY(s, n)     (2 * (s)->paths + (n))

/*
 * Router identity handed to the fabric for the host router's ROUTER_CS_0.
 * usb4-generic: emulator-specific, never Intel. 0x46f4 is the vendor ID
 * QEMU's emulated USB devices already use; 0x4040 is picked here for the
 * usb4-emu host router. tb3-alpine-ridge: Intel JHL6240 Alpine Ridge LP
 * as captured on the P14s Gen 1 (ICM-PROTOCOL.md 1, 5.1; R1).
 */
#define USB4_GENERIC_ROUTER_VENDOR  0x46f4
#define USB4_GENERIC_ROUTER_DEVICE  0x4040
#define TB3_AR_ROUTER_VENDOR        0x8086
#define TB3_AR_ROUTER_DEVICE        0x15c0   /* Alpine Ridge LP bridge */
#define TB3_AR_NHI_DEVICE           0x15bf   /* Alpine Ridge LP NHI */
#define TB3_AR_SUBSYS_VENDOR        0x17aa
#define TB3_AR_SUBSYS_DEVICE        0x22b0
#define TB3_AR_CLASS                0x0880   /* system peripheral, other */
#define TB3_AR_PATHS                12       /* HI capabilities 0x0c */

/*
 * host-model=asm4242 (usb4-generic profile): ASMedia ASM4242 host
 * interface as public lspci dumps show it (docs/research/AM5-USB4.md 2.1:
 * 1b21:2425 rev 01, class 0C0340, subsystem 1b21:2425) and its USB4
 * router identity 174c:2428 (2.3, [lkml]). Not an Intel ID, so guests
 * still take the software-CM path (AGENTS.md).
 */
#define ASM_VENDOR                  0x1b21
#define ASM_NHI_DEVICE              0x2425
#define ASM_ROUTER_VENDOR           0x174c
#define ASM_ROUTER_DEVICE           0x2428

/*
 * host-model=amd (usb4-generic profile, docs/USB4-HOSTS.md 7, inferred):
 * AMD's USB4 router vendor ID 0x0438 and the four router device IDs
 * 0x0208-0x020b that Linux lists for the Yellow Carp and Pink Sardine
 * host routers (drivers/thunderbolt/quirks.c, CL states disabled);
 * PCI NHI IDs follow pci.ids. Pairing the four router IDs with these
 * NHIs in domain order is a model convention, not a hardware capture.
 */
#define AMD_ROUTER_VENDOR           0x0438
#define AMD_ROUTER_DEVICE           0x0208
#define AMD_ROUTER_DEVICES          4

/*
 * Controller variants of the TB3 firmware-CM profile: the thin profile
 * layer of docs/ARCHITECTURE.md 2. Everything else (BAR0 register set,
 * interrupt rules, mailbox, tb3 config dialect, ICM-programmed paths) is
 * shared. Titan Ridge identities are those the Linux driver lists
 * (docs/ICM-TITAN-RIDGE.md 1); revision 6 is not captured.
 */
typedef struct USB4Tb3Identity {
    const char *name;           /* trace and error text */
    uint16_t nhi_device;        /* NHI PCI device ID */
    uint16_t router_device;     /* host router (bridge) ID, router dword 0 */
    uint8_t revision;
    USB4Tb3Host host;
    USB4ICMDialect dialect;
    uint32_t nvm_version;       /* TR driver-ready word 2 */
} USB4Tb3Identity;

static const USB4Tb3Identity usb4_tb3_ids[] = {
    [USB4_TB3_HOST_AR_LP] = {
        "tb3-alpine-ridge", TB3_AR_NHI_DEVICE, TB3_AR_ROUTER_DEVICE, 1,
        USB4_TB3_HOST_AR_LP, USB4_ICM_DIALECT_AR, 0,
    },
    [USB4_TB3_HOST_TR_2C] = {
        "tb3-titan-ridge (2C)", 0x15e8, 0x15e7, 6,
        USB4_TB3_HOST_TR_2C, USB4_ICM_DIALECT_TR, 0x00500000,
    },
    [USB4_TB3_HOST_TR_4C] = {
        "tb3-titan-ridge (4C)", 0x15eb, 0x15ea, 6,
        USB4_TB3_HOST_TR_4C, USB4_ICM_DIALECT_TR, 0x00500000,
    },
    /*
     * Ice Lake (docs/ICM-ICE-LAKE.md 1): NHI0 0x8a17 from Linux nhi.h
     * (PCI_DEVICE_ID_INTEL_ICL_NHI0); host-domain=1 gives NHI1 0x8a0d.
     * The host router reports the NHI's device ID in ROUTER_CS_0: Linux
     * switch.c (tb_switch_get_generation) lists the two ICL NHI IDs among
     * the router IDs of generation 3 [inf]. Revision 3 [emu].
     */
    [USB4_TB3_HOST_ICL] = {
        "tb3-ice-lake", 0x8a17, 0x8a17, 3,
        USB4_TB3_HOST_ICL, USB4_ICM_DIALECT_ICL, 0x00500000,
    },
};

#define ICL_NHI1_DEVICE             0x8a0d   /* Linux nhi.h ICL_NHI1 */

/*
 * Ice Lake NHI vendor-specific PCI config registers (Linux nhi_regs.h
 * "ICL NHI VSEC registers", used by pci.c icl_nhi_ops and icm.c
 * icm_icl_set_uuid; docs/ICM-ICE-LAKE.md 2, inferred). The offsets are
 * fixed config space offsets, so the PCIe capability of this variant
 * moves below them (0x40).
 */
#define ICL_VS_CAP_9                0xc8    /* bit 31 firmware ready */
#define  ICL_VS_CAP_9_FW_READY      (1u << 31)
#define ICL_VS_CAP_10               0xcc    /* host UUID dword 0 */
#define ICL_VS_CAP_11               0xd0    /* host UUID dword 1 */
#define ICL_VS_CAP_15               0xe0    /* LTR, written by the driver */
#define ICL_VS_CAP_16               0xe4    /* maximum LTR, 15:0 */
#define ICL_VS_CAP_18               0xec    /* LC mailbox: bit 0 done */
#define  ICL_VS_CAP_18_DONE         (1u << 0)
#define ICL_VS_CAP_19               0xf0    /* LC mailbox: cmd 7:1, valid */
#define  ICL_VS_CAP_19_VALID        (1u << 0)
#define ICL_VS_CAP_22               0xfc    /* force power, DMA delay */
#define  ICL_VS_CAP_22_FORCE_POWER  (1u << 1)
#define  ICL_VS_CAP_22_WMASK        0xff000002u
/* [emu]: no capture gives the value; 70 x 1024 ns */
#define ICL_MAX_LTR                 0x00000846u
#define ICL_PCIE_CAP                0x40

/*
 * R2: BAR0 values with the firmware running (ICM-PROTOCOL.md 2.1, 13.5).
 * At power-on the outbound mailbox reads 0x800003f0 and DMA misc
 * 0x01000012 (Windows 98 A1P1_OR PCIDUMPN, the P14s ORICO runs R1-R4,
 * mmio dumps "-1-initial"); the low nibble becomes 5 once the NHI has
 * been in D3 (R1 watch at 145.874), and DMA misc bit 2 is the client's
 * auto-clear enable (R7), so 0x01000016 is a value seen after a client
 * bound.
 */
#define TB3_AR_FW_STS               0x800001a1u
#define TB3_AR_OUTMAIL              0x800003f0u
#define TB3_AR_OUTMAIL_AFTER_D3     0x00000005u
#define TB3_AR_DMA_MISC             0x01000012u
#define TB3_AR_DMA_MISC_AUTO_CLEAR  (1u << 2)    /* R7 */
/*
 * Interrupt Throttling Rate (Spec Table 12-34): both captured Intel hosts
 * read Interval (bits 15:0) 0x1f4 in every entry, whatever the client
 * wrote (CAPTURE-VS-LINUX.md AR-7, ADL-10, contradiction C1).
 */
#define INTEL_ITR_INTERVAL          0x000001f4u
#define TB3_INMAIL_ERROR            (1u << 30)   /* R3 */
#define TB3_INMAIL_REQUEST          (1u << 31)
/* R1: MSI-X in BAR1, 4 KiB, table at 0, PBA at 0xfa0 */
#define TB3_AR_BAR1_SIZE            0x1000
#define TB3_AR_MSIX_PBA             0xfa0

/* USB4 DVSEC (USB4 DVSEC Specification 1.0 section 3, 4). */
#define USB4_DVSEC_OFFSET       0x10c
#define USB4_DVSEC_LEN          0x10
#define USB4_DVSEC_VENDOR_USBIF 0x1ec0
#define USB4_DVSEC_ID_USBIF     0x01
#define USB4_DVSEC_PORT_NHI     0x0
#define USB4_DSN_OFFSET         0x100

/* ------------------------------------------------------------------ */
/* State                                                                */
/* ------------------------------------------------------------------ */

typedef struct USB4Ring {
    uint32_t base_lo;
    uint32_t base_hi;
    uint16_t pi;          /* Producer Index */
    uint16_t ci;          /* Consumer Index */
    uint16_t size;        /* Ring Size in descriptors */
    uint16_t buf_size;    /* RX Data Buffer Size field, 0 = 4096 */
    uint32_t ctrl;        /* Ring Control */
    uint32_t pdf_masks;   /* RX PDF Bit Masks */
    bool busy;            /* re-entrancy guard for the ring walker */
    bool vacancy;         /* last evaluated Receive Ring Vacancy Status */
    /* TX frame mode: bytes gathered so far for the current frame */
    uint32_t frame_len;
} USB4Ring;

typedef struct USB4RxFrame {
    uint8_t pdf;
    uint16_t len;
    uint8_t data[];
} USB4RxFrame;

struct USB4Host {
    PCIDevice parent_obj;

    MemoryRegion bar;
    MemoryRegion regs;
    BusState *bus;

    /* properties */
    char *profile_str;
    char *host_model_str;       /* minimal|intel-adl|asm4242|amd */
    USB4HostModel host_model;
    uint8_t host_domain;        /* intel-adl: domain 0-1; amd: 0-3 */
    USB4AsmConfig asm_cfg;      /* asm4242: layout, quirks a and c, NVM */
    bool asm_quirk_e2e;         /* asm4242 quirk b: Tx E2E never credited */
    bool intx_on;               /* advertise and assert INTA# */
    bool preos_cm;              /* firmware CM before the OS (usb4-preos.c) */
    bool preos_usb3;            /* ... which also builds USB3 tunnels */
    uint32_t num_ports;
    uint32_t preset[2];
    uint32_t display_port;
    char *display_mode;
    uint32_t display_width;
    uint32_t display_height;
    uint32_t display_rate;
    QemuConsole *display;
    bool display_active;
    char *tunnel_port_id;       /* tunnel target for USB4 port 1 */
    char *tunnel_port2_id;      /* tunnel target for USB4 port 2 */
    /* USB3 Down adapter <-> xHCI mapping, ACPI only (usb4-usb3.c) */
    char *usb3_xhci_id;         /* qemu-xhci id */
    uint32_t usb3_port[2];      /* QEMU USB port on it, per USB4 port */
    bool msi_on;
    bool msix_on;
    /*
     * tb3 profiles on q35: PCIe Device Serial Number capability (R29);
     * 0 = derived from the uuid property.
     */
    bool dsn_on;
    uint64_t dsn_value;
    QemuUUID uuid;
    bool loopback;
    uint8_t hi_version;
    char *security_str;         /* tb3-alpine-ridge: none | user */
    bool rtd3;                  /* tb3-alpine-ridge: driver-ready RTD3 */
    bool preboot;               /* tb3-alpine-ridge: pre-boot support, R25 */
    bool preboot_acl_only;      /* R25: pre-boot for boot-ACL devices only */
    char *boot_acl;             /* tb3-alpine-ridge: initial boot ACL, R26 */
    bool bios_assist;           /* tb3-alpine-ridge: BIOS Assist, R30 */
    char *power_str;            /* auto | always */
    uint32_t power_off_delay_ms;
    uint32_t power_off_delay_usb4_ms;   /* after a USB4 device, 0: same */
    bool last_left_usb4;        /* the last device to leave was USB4 */
    bool assist_silence;        /* R32: ICM silent until power-off */
    char *xhci_id;              /* TB3: the controller's own xHCI (R33) */
    uint32_t usb_fallback_ms;   /* R33: USB4 device's USB fallback delay */
    char *usb_fallback_str;     /* R33: uas (default) | bot */
    bool usb_uas;               /* R33: the USB side is UAS, else BOT */
    int32_t first_ready_hold_ms;  /* R8: -1 auto (2770 under Assist) */
    uint32_t ready_hold_ms;
    uint32_t approve_link_ms;   /* R10 timing, 0: synchronous */
    uint32_t approve_resp_ms;
    OnOffAuto itr_fixed_prop;   /* itr-fixed: ITR Interval reads 0x1f4 */
    bool itr_fixed;
    OnOffAuto intel_autoclear_prop;
    bool intel_autoclear;       /* intel-adl: Intel MSI-X auto-clear */
    bool force_power;           /* R28, runtime (qom-set) */

    USB4Profile profile;
    USB4Tb3Host tb3_host;       /* TB3 profile: controller variant */
    unsigned paths;             /* rings reported in HI capabilities */
    MemoryRegion bar1;          /* tb3-alpine-ridge MSI-X BAR */
    USB4ICM *icm;               /* tb3-alpine-ridge firmware CM */
    uint32_t inmail_data;       /* tb3-alpine-ridge NHI mailbox, R3 */
    uint32_t inmail_cmd;
    bool been_d3;               /* NHI entered D3 since reset (R2) */
    bool nhi_hidden;            /* R33: BIOS Assist exposes the xHCI */

    /* tb3-alpine-ridge controller power (R27) */
    bool power_auto;            /* powers down when empty (Assist on) */
    bool powered;
    bool power_cycle;           /* a controller power-up reset, not boot */
    QEMUBH *power_on_bh;
    QEMUBH *presence_bh;
    QEMUTimer *power_off_timer;
    Notifier post_reset;        /* cold insertion of firmware tunnels */
    Notifier machine_done;      /* check the xhci property (R33) */
    bool post_reset_on;         /* post_reset registered (ICM, preos-cm) */
    USB4Fabric *fabric;
    USB4Faults *faults;         /* test-only fault injection, FAULTS.md */
    USB4Device *port_dev[USB4_HI_MAX_PORTS + 1];
    /* R33: a port's device in USB mode, a usb-uas or usb-storage */
    DeviceState *usb_dev[USB4_HI_MAX_PORTS + 1];
    QEMUBH *usb_bh;
    /*
     * R33: the drive was still held (the NVMe endpoint of a tunnel that
     * went down is removed later), retry; attempts per port, reset when
     * the port's device changes.
     */
    QEMUTimer *usb_retry;
    unsigned usb_tries[USB4_HI_MAX_PORTS + 1];

    /* registers */
    USB4Ring tx[USB4_HI_PATHS];
    USB4Ring rx[USB4_HI_PATHS];
    uint32_t isr[USB4_HI_ISR_DWORDS];
    uint32_t imr[USB4_HI_ISR_DWORDS];
    uint32_t ivar[USB4_HI_IVAR_DWORDS];
    uint32_t itr[USB4_HI_MSIX_VECTORS];
    uint32_t vac_ctrl[USB4_HI_VAC_DWORDS];
    uint32_t hi_control;
    uint32_t cl1_enable;
    uint32_t cl2_enable;

    /* ring 0 receive FIFO, frames waiting for a guest descriptor */
    GQueue rx_fifo;
    bool rx_flushing;
    bool tx_blocked;            /* ring 0 TX stopped by fabric backpressure */
    int intx_level;

    /* scratch buffer for TX gather */
    uint8_t txbuf[USB4_HI_MAX_BUF];
};

static void usb4_host_power_eval(USB4Host *s);
static void usb4_host_reconcile_tunnels(Notifier *n, void *data);

static bool usb4_host_icl(USB4Host *s)
{
    return s->profile == USB4_PROFILE_TB3_ALPINE_RIDGE &&
           s->tb3_host == USB4_TB3_HOST_ICL;
}

/* TB3 profile: NHI device ID, also the host router ID on Ice Lake */
static uint16_t usb4_tb3_nhi_device(USB4Host *s)
{
    if (usb4_host_icl(s) && s->host_domain == 1) {
        return ICL_NHI1_DEVICE;
    }
    return usb4_tb3_ids[s->tb3_host].nhi_device;
}

/*
 * R29: the NHI's Device Serial Number. The captured value is a per-unit
 * serial ([obs] ICM-PROTOCOL.md 10.1); the model derives one from the
 * uuid property unless dsn-value sets it, so a launcher that passes
 * either gets a stable Windows identity across boots [emu].
 */
static uint64_t usb4_host_dsn(USB4Host *s)
{
    return s->dsn_value ? s->dsn_value : ldq_be_p(s->uuid.data);
}

static uint16_t usb4_tb3_router_device(USB4Host *s)
{
    if (usb4_host_icl(s) && s->host_domain == 1) {
        return ICL_NHI1_DEVICE;
    }
    return usb4_tb3_ids[s->tb3_host].router_device;
}

/*
 * Ice Lake vendor-specific config registers at reset (ICM-ICE-LAKE.md
 * 2): force power off, firmware not reported ready, LC mailbox idle.
 * VS_CAP_10/11 carry the first two dwords of the host UUID, the same
 * dwords the host router's link controller reports (router dwords
 * 0x102-0x103), so Linux's root switch UUID (VS_CAP_10, VS_CAP_11, then
 * all ones; icm.c icm_icl_set_uuid) is stable per host [emu].
 */
static void usb4_host_icl_vs_reset(USB4Host *s)
{
    PCIDevice *pd = PCI_DEVICE(s);

    pci_set_long(pd->config + ICL_VS_CAP_9, 0);
    pci_set_long(pd->config + ICL_VS_CAP_10, ldl_le_p(s->uuid.data));
    pci_set_long(pd->config + ICL_VS_CAP_11, ldl_le_p(s->uuid.data + 4));
    pci_set_long(pd->config + ICL_VS_CAP_15, 0);
    pci_set_long(pd->config + ICL_VS_CAP_16, ICL_MAX_LTR);
    pci_set_long(pd->config + ICL_VS_CAP_18, 0);
    pci_set_long(pd->config + ICL_VS_CAP_19, 0);
    pci_set_long(pd->config + ICL_VS_CAP_22, 0);
}

/*
 * After a guest write: Linux pci.c icl_nhi_force_power sets Force Power
 * and polls VS_CAP_9 FW_READY; icl_nhi_lc_mailbox_cmd writes a command
 * with Valid to VS_CAP_19 and polls VS_CAP_18 Done, then clears
 * VS_CAP_19 [inf]. The model's firmware is always running: it reports
 * ready while Force Power is set and completes every LC mailbox command
 * at once (ICL_LC_GO2SX 0x02, GO2SX_NO_WAKE 0x03, PREPARE_FOR_RESET
 * 0x21; no effect on the fabric) [emu].
 */
static void usb4_host_icl_vs_write(USB4Host *s, uint32_t addr, int len)
{
    PCIDevice *pd = PCI_DEVICE(s);
    uint32_t v22 = pci_get_long(pd->config + ICL_VS_CAP_22);
    uint32_t v19 = pci_get_long(pd->config + ICL_VS_CAP_19);

    if (ranges_overlap(addr, len, ICL_VS_CAP_22, 4)) {
        pci_set_long(pd->config + ICL_VS_CAP_9,
                     (v22 & ICL_VS_CAP_22_FORCE_POWER) ?
                     ICL_VS_CAP_9_FW_READY : 0);
        trace_usb4_host_icl_vs("force power", v22);
    }
    if (ranges_overlap(addr, len, ICL_VS_CAP_19, 4)) {
        pci_set_long(pd->config + ICL_VS_CAP_18,
                     (v19 & ICL_VS_CAP_19_VALID) ? ICL_VS_CAP_18_DONE : 0);
        trace_usb4_host_icl_vs("LC mailbox", v19);
    }
    if (ranges_overlap(addr, len, ICL_VS_CAP_15, 4)) {
        trace_usb4_host_icl_vs("LTR", pci_get_long(pd->config +
                                                   ICL_VS_CAP_15));
    }
}

static const char *usb4_profile_name(USB4Host *s)
{
    return s->profile == USB4_PROFILE_TB3_ALPINE_RIDGE ?
           usb4_tb3_ids[s->tb3_host].name : "usb4-generic";
}

/* ------------------------------------------------------------------ */
/* Interrupts (Spec 12.5, 12.6.3.4) and the profile clearing rules      */
/* ------------------------------------------------------------------ */

/*
 * Profile layer, docs/ARCHITECTURE.md section 4.1: does a read of the
 * Interrupt Status register clear the bits read?
 *  - usb4-generic: yes unless Disable ISR Auto-Clear is set (Spec Table
 *    12-28, Table 12-14 bit 17).
 *  - tb3-alpine-ridge: always read-to-clear (ICM-PROTOCOL.md 2.5, R6).
 *    Delivery clears only an MSI-X message's cause while the Intel
 *    auto-clear bit (DMA misc bit 2) is set (R7), see usb4_host_notify().
 * Delivery never clears status otherwise.
 */
static bool usb4_host_isr_read_clears(USB4Host *s)
{
    if (s->profile == USB4_PROFILE_TB3_ALPINE_RIDGE) {
        return true;
    }
    return !(s->hi_control & HI_CONTROL_DISABLE_ISR_AUTO_CLEAR);
}

/*
 * Intel MSI-X auto-clear (ICM-PROTOCOL.md 2.5, R7): while DMA misc bit 2
 * is set, sending a cause's MSI-X message clears its status bit. Always
 * on the TB3 profile. Linux nhi_check_quirks() also selects this
 * behavior for Intel Alder Lake based on the PCI vendor ID.
 */
static bool usb4_host_intel_autoclear(USB4Host *s)
{
    return (s->profile == USB4_PROFILE_TB3_ALPINE_RIDGE ||
            s->intel_autoclear) &&
           (s->hi_control & TB3_AR_DMA_MISC_AUTO_CLEAR);
}

static void usb4_host_update_intx(USB4Host *s)
{
    PCIDevice *pd = PCI_DEVICE(s);
    int level = 0;
    int i;

    /*
     * INTx is level triggered, asserted while any unmasked status bit is
     * set (ARCHITECTURE.md section 5), and only when neither MSI nor MSI-X
     * is enabled.
     */
    if (!msix_enabled(pd) && !msi_enabled(pd)) {
        for (i = 0; i < USB4_HI_ISR_DWORDS; i++) {
            if (s->isr[i] & s->imr[i]) {
                level = 1;
                break;
            }
        }
    }
    if (!pd->config[PCI_INTERRUPT_PIN]) {
        return;                 /* intx=off: no INTx pin at all */
    }
    if (level != s->intx_level) {
        s->intx_level = level;
        trace_usb4_host_irq_intx(level);
    }
    pci_set_irq(pd, level);
}

static unsigned usb4_host_cause_vector(USB4Host *s, unsigned cause)
{
    /* Spec 12.6.3.4.8: 4 bits per cause, 8 causes per DW. */
    return (s->ivar[cause / 8] >> (4 * (cause % 8))) & 0xf;
}

/* Send a message for one unmasked cause (Spec 12.5.2, 12.5.3). */
static void usb4_host_notify(USB4Host *s, unsigned cause)
{
    PCIDevice *pd = PCI_DEVICE(s);

    if (msix_enabled(pd)) {
        unsigned vec = usb4_host_cause_vector(s, cause);

        if (vec < USB4_HI_MSIX_VECTORS) {
            trace_usb4_host_irq_notify("msix", vec, cause);
            msix_notify(pd, vec);
            if (usb4_host_intel_autoclear(s) && !msix_is_masked(pd, vec)) {
                /* R7: sending the message clears the ring's bit. */
                s->isr[cause / 32] &= ~(1u << (cause % 32));
                trace_usb4_host_irq_status_clear(cause / 32,
                                                 1u << (cause % 32),
                                                 "MSI-X auto-clear");
            }
        }
    } else if (msi_enabled(pd)) {
        /* Spec 12.5.3: all causes share the single MSI vector. */
        trace_usb4_host_irq_notify("msi", 0, cause);
        msi_notify(pd, 0);
    }
    /* INTx is handled by usb4_host_update_intx(). */
}

/*
 * MSI-X vector use notifier: QEMU's MSI-X core calls it when a vector
 * becomes unmasked (entry or function mask) and then delivers the
 * vector's pending message itself, bypassing usb4_host_notify(). Under
 * the Intel auto-clear rule (ARCHITECTURE.md 4.1, ICM-PROTOCOL.md R7)
 * that delivery clears the status of the causes it stands for: every
 * pending, unmasked cause routed to the vector.
 */
static int usb4_host_msix_use(PCIDevice *pd, unsigned vector, MSIMessage msg)
{
    USB4Host *s = USB4_HOST(pd);

    if (!usb4_host_intel_autoclear(s) || !msix_is_pending(pd, vector)) {
        return 0;
    }
    for (unsigned cause = 0; cause < 3 * s->paths; cause++) {
        uint32_t bit = 1u << (cause % 32);

        if ((s->isr[cause / 32] & s->imr[cause / 32] & bit) &&
            usb4_host_cause_vector(s, cause) == vector) {
            s->isr[cause / 32] &= ~bit;
            trace_usb4_host_irq_status_clear(cause / 32, bit,
                                             "MSI-X auto-clear (unmask)");
        }
    }
    return 0;
}

static void usb4_host_msix_release(PCIDevice *pd, unsigned vector)
{
}

static void usb4_host_set_status(USB4Host *s, unsigned cause)
{
    unsigned w = cause / 32;
    uint32_t bit = 1u << (cause % 32);
    bool unmasked;

    if (cause >= 3 * s->paths) {
        return;                 /* ring beyond the reported ring count */
    }
    unmasked = s->imr[w] & bit;

    s->isr[w] |= bit;
    trace_usb4_host_irq_status_set(cause, unmasked, s->isr[0], s->isr[1]);
    if (unmasked) {
        usb4_host_notify(s, cause);
    }
    usb4_host_update_intx(s);
}

/* Newly unmasked causes that are already pending get a message. */
static void usb4_host_mask_changed(USB4Host *s, unsigned w, uint32_t old)
{
    uint32_t fire = s->imr[w] & ~old & s->isr[w];

    while (fire) {
        unsigned b = ctz32(fire);

        fire &= ~(1u << b);
        if (w * 32 + b < 3 * s->paths) {
            usb4_host_notify(s, w * 32 + b);
        }
    }
    usb4_host_update_intx(s);
}

/* ------------------------------------------------------------------ */
/* Ring helpers                                                         */
/* ------------------------------------------------------------------ */

static inline uint64_t ring_base(USB4Ring *r)
{
    return ((uint64_t)r->base_hi << 32) | r->base_lo;
}

static inline bool ring_valid(USB4Ring *r)
{
    return (r->ctrl & RING_CTRL_VALID) && r->size;
}

static inline unsigned ring_next(USB4Ring *r, unsigned idx)
{
    return (idx + 1) % r->size;
}

/* RX descriptors posted by the guest and not yet used (Spec 12.4.2). */
static unsigned rx_unused(USB4Ring *r)
{
    if (!r->size) {
        return 0;
    }
    return (r->ci + r->size - r->pi) % r->size;
}

static void usb4_host_eval_vacancy(USB4Host *s, unsigned n)
{
    USB4Ring *r = &s->rx[n];
    unsigned thr, unused;
    bool st = false;

    if (ring_valid(r)) {
        /* Spec 12.5.1 and Table 12-36. */
        thr = (s->vac_ctrl[n / 8] >> (4 * (n % 8))) & 0xf;
        unused = rx_unused(r);
        st = thr == 0 ? unused == 0 : unused <= (1u << (thr - 1));
        if (st != r->vacancy) {
            trace_usb4_host_vacancy(n, unused, st);
        }
    }
    if (st && !r->vacancy) {
        r->vacancy = true;
        usb4_host_set_status(s, CAUSE_VACANCY(s, n));
    }
    r->vacancy = st;
}

static void usb4_host_ring_reset_indices(USB4Ring *r, const char *dir,
                                         unsigned n, const char *why)
{
    r->pi = 0;
    r->ci = 0;
    r->frame_len = 0;
    trace_usb4_host_ring_index_reset(dir, n, why);
}

/* ------------------------------------------------------------------ */
/* Control packet tracing                                               */
/* ------------------------------------------------------------------ */

static const char *usb4_pdf_name(unsigned pdf)
{
    switch (pdf) {
    case USB4_PDF_READ: return "READ";
    case USB4_PDF_WRITE: return "WRITE";
    case USB4_PDF_NOTIFY: return "NOTIFICATION";
    case USB4_PDF_NOTIFY_ACK: return "NOTIFICATION_ACK";
    case 0x8: return "NOTIFICATION_ACK_ENH";
    case USB4_PDF_HOTPLUG: return "HOTPLUG";
    case USB4_PDF_XDOMAIN_REQ: return "XDOMAIN_REQ";
    case USB4_PDF_XDOMAIN_RESP: return "XDOMAIN_RESP";
    case USB4_PDF_ICM_EVENT: return "ICM_EVENT";
    case USB4_PDF_ICM_REQ: return "ICM_REQ";
    case USB4_PDF_ICM_RESP: return "ICM_RESP";
    default: return "PDF?";
    }
}

static uint32_t frame_dw(const uint8_t *f, size_t len, unsigned i)
{
    /* Control packets are big-endian DWs in the buffer (Spec 12.1.1). */
    return (i + 1) * 4 <= len ? ldl_be_p(f + i * 4) : 0;
}

static void usb4_host_trace_frame(bool tx, unsigned pdf,
                                  const uint8_t *f, size_t len)
{
    const char *dir = tx ? "TX" : "RX";
    unsigned i, ndw = len / 4;

    if (tx) {
        trace_usb4_host_frame_tx(pdf, len, frame_dw(f, len, 0),
                                 frame_dw(f, len, 1), frame_dw(f, len, 2),
                                 frame_dw(f, len, 3));
    } else {
        trace_usb4_host_frame_rx(pdf, len, frame_dw(f, len, 0),
                                 frame_dw(f, len, 1), frame_dw(f, len, 2),
                                 frame_dw(f, len, 3));
    }
    if (trace_event_get_state_backends(TRACE_USB4_HOST_FRAME_DECODE) &&
        len >= 12) {
        /*
         * Ring buffer payload = Route String High, Route String Low,
         * control data..., CRC (Spec 6.4.2.2, Table 6-1). For read and
         * write packets the third DW is Address[12:0], Size[18:13],
         * Adapter[24:19], CS[26:25], SN[28:27] (Spec Table 6-2).
         */
        uint32_t hi = frame_dw(f, len, 0), lo = frame_dw(f, len, 1);
        uint32_t d2 = frame_dw(f, len, 2);
        uint64_t route = ((uint64_t)(hi & 0x7fffffff) << 32) | lo;
        bool cm = hi >> 31;

        if (pdf == USB4_PDF_READ || pdf == USB4_PDF_WRITE) {
            trace_usb4_host_frame_decode(dir, usb4_pdf_name(pdf), route, cm,
                                         (d2 >> 25) & 3, (d2 >> 19) & 0x3f,
                                         d2 & 0x1fff, (d2 >> 13) & 0x3f,
                                         (d2 >> 27) & 3);
        } else {
            trace_usb4_host_frame_decode(dir, usb4_pdf_name(pdf), route, cm,
                                         0, 0, 0, ndw, 0);
        }
    }
    if (trace_event_get_state_backends(TRACE_USB4_HOST_FRAME_DATA)) {
        for (i = 0; i < ndw; i++) {
            trace_usb4_host_frame_data(dir, i, frame_dw(f, len, i));
        }
    }
}

/* ------------------------------------------------------------------ */
/* Receive (Spec 12.4)                                                   */
/* ------------------------------------------------------------------ */

/*
 * Post one packet into the next available descriptor of RX ring @n in
 * Raw Mode (Spec 12.4.2.2). Returns false when no descriptor is
 * available or DMA failed, in which case nothing was consumed.
 *
 * DMA failure: the spec gives a completed descriptor no status for a
 * host memory error (Table 12-8 has only buffer overrun and CRC error),
 * so a failed buffer or descriptor write is never reported as a
 * completion. The descriptor stays not-done (no DD), the Producer Index
 * does not advance, no status is raised and the frame stays queued.
 * Delivery is retried only on the next frame or RX doorbell, never in a
 * loop, so a descriptor the guest does not repair stalls ring 0 (newer
 * frames then drop at the FIFO limit) instead of exposing a buffer the
 * device did not fill.
 */
static bool usb4_host_rx_post(USB4Host *s, unsigned n, uint8_t pdf,
                              const uint8_t *data, size_t len)
{
    PCIDevice *pd = PCI_DEVICE(s);
    USB4Ring *r = &s->rx[n];
    uint32_t desc[4];
    uint64_t daddr, baddr;
    unsigned idx, offset, bufsz, avail, wlen;
    uint32_t dw2;
    bool rs, ie, bo;

    if (!ring_valid(r) || r->pi == r->ci) {
        return false;
    }
    idx = r->pi;
    daddr = ring_base(r) + idx * 16;
    if (pci_dma_read(pd, daddr, desc, sizeof(desc)) != MEMTX_OK) {
        trace_usb4_host_dma_error("rx descriptor read", daddr, 16);
        return false;
    }
    dw2 = le32_to_cpu(desc[2]);
    rs = dw2 & DESC_RS;
    ie = dw2 & DESC_IE;
    offset = dw2 >> DESC_OFFSET_SHIFT;
    baddr = ((uint64_t)le32_to_cpu(desc[1]) << 32) | le32_to_cpu(desc[0]);

    /* Spec Table 12-25: buffer size 0 means 4096; minus the Offset. */
    bufsz = r->buf_size ? r->buf_size : USB4_HI_MAX_BUF;
    avail = bufsz > offset ? bufsz - offset : 0;
    bo = len > avail;
    wlen = MIN(len, avail);
    if (wlen &&
        pci_dma_write(pd, baddr + offset, data, wlen) != MEMTX_OK) {
        trace_usb4_host_dma_error("rx buffer write", baddr + offset, wlen);
        return false;
    }

    /* Write back per Spec Table 12-8, Raw Mode: SOF PDF 0, no CRC error. */
    if (rs) {
        uint32_t wb = (wlen & DESC_LEN_MASK) |
                      ((uint32_t)(pdf & 0xf) << DESC_EOF_PDF_SHIFT) |
                      DESC_DD | (bo ? DESC_BO : 0) | (ie ? DESC_IE : 0) |
                      (offset << DESC_OFFSET_SHIFT);
        uint32_t wb_le = cpu_to_le32(wb);

        if (pci_dma_write(pd, daddr + 8, &wb_le, 4) != MEMTX_OK) {
            trace_usb4_host_dma_error("rx descriptor write", daddr + 8, 4);
            return false;
        }
        dw2 = wb;
    }
    /* Producer Index visible before any interrupt (polling rule). */
    r->pi = ring_next(r, idx);
    trace_usb4_host_rx_done(n, idx, baddr, wlen, pdf, bo, dw2, r->pi);
    if (rs && ie) {
        usb4_host_set_status(s, CAUSE_RX(s, n));
    }
    usb4_host_eval_vacancy(s, n);
    return true;
}

static void usb4_host_rx_fifo_clear(USB4Host *s)
{
    USB4RxFrame *fr;

    while ((fr = g_queue_pop_head(&s->rx_fifo))) {
        g_free(fr);
    }
}

/* Deliver queued ring 0 frames while the guest has descriptors posted. */
static void usb4_host_rx_flush(USB4Host *s)
{
    USB4RxFrame *fr;

    if (s->rx_flushing) {
        return;
    }
    s->rx_flushing = true;
    while ((fr = g_queue_peek_head(&s->rx_fifo))) {
        if (!usb4_host_rx_post(s, 0, fr->pdf, fr->data, fr->len)) {
            break;
        }
        g_queue_pop_head(&s->rx_fifo);
        g_free(fr);
    }
    s->rx_flushing = false;
}

void usb4_host_rx_frame(USB4Host *h, uint8_t pdf,
                        const uint8_t *frame, size_t len)
{
    if (!h) {
        return;
    }
    /* Test-only reply faults: drop or delay (usb4-fault.c, FAULTS.md) */
    if (h->faults && usb4_faults_rx(h->faults, pdf, frame, len)) {
        return;
    }
    usb4_host_rx_deliver(h, pdf, frame, len);
}

void usb4_host_rx_deliver(USB4Host *h, uint8_t pdf,
                          const uint8_t *frame, size_t len)
{
    USB4RxFrame *fr;

    usb4_host_trace_frame(false, pdf, frame, len);
    if (len > USB4_HI_MAX_BUF) {
        trace_usb4_host_frame_drop("too long", pdf, len);
        return;
    }
    /* Spec 12.4.2 step 2: a disabled ring discards packets. */
    if (!ring_valid(&h->rx[0])) {
        trace_usb4_host_frame_drop("RX ring 0 disabled", pdf, len);
        return;
    }
    if (g_queue_get_length(&h->rx_fifo) >= USB4_HI_RX_FIFO_DEPTH) {
        trace_usb4_host_frame_drop("fifo overflow", pdf, len);
        return;
    }
    fr = g_malloc(sizeof(*fr) + len);
    fr->pdf = pdf;
    fr->len = len;
    memcpy(fr->data, frame, len);
    g_queue_push_tail(&h->rx_fifo, fr);
    usb4_host_rx_flush(h);
    if (!g_queue_is_empty(&h->rx_fifo)) {
        trace_usb4_host_fifo(g_queue_get_length(&h->rx_fifo),
                             "waiting for RX descriptors");
    }
}

/* ------------------------------------------------------------------ */
/* Transmit (Spec 12.3)                                                 */
/* ------------------------------------------------------------------ */

static void usb4_host_tx_frame_out(USB4Host *s, uint8_t pdf,
                                   const uint8_t *buf, size_t len)
{
    usb4_host_trace_frame(true, pdf, buf, len);
    if (s->icm && pdf == USB4_PDF_ICM_REQ) {
        /* R5: ICM commands go to the firmware CM, not the fabric. */
        usb4_icm_tx_frame(s->icm, buf, len);
    } else if (s->loopback) {
        usb4_host_rx_frame(s, pdf, buf, len);
    } else if (s->fabric) {
        usb4_fabric_tx_frame(s->fabric, pdf, buf, len);
    } else {
        trace_usb4_host_no_fabric("ring 0 TX frame dropped");
    }
}

/*
 * Walk TX ring @n from the Consumer Index to the Producer Index.
 * Ring 0 operates in Raw Mode only (Spec 12.1): one descriptor carries one
 * control packet whose PDF is the EOF PDF (Spec 12.3.2.2). Other rings
 * carry no traffic in this model; their descriptors are fetched, completed
 * and dropped, honouring Frame Mode boundaries only for tracing.
 */
static void usb4_host_tx_kick(USB4Host *s, unsigned n)
{
    PCIDevice *pd = PCI_DEVICE(s);
    USB4Ring *r = &s->tx[n];

    if (r->busy) {
        return;
    }
    if (n > 0 && (r->ctrl & RING_CTRL_E2E) && s->asm_quirk_e2e &&
        s->host_model == USB4_HOST_MODEL_ASM4242) {
        /*
         * asm4242 quirk b ([lkml] net patch, docs/research/AM5-USB4.md
         * 2.3): end-to-end flow control credits for a Tx ring never
         * arrive, so nothing is sent and no descriptor completes.
         */
        if (r->ci != r->pi) {
            trace_usb4_host_ring_error("TX", n, "E2E credits never arrive "
                                       "(asm4242 quirk)");
        }
        return;
    }
    r->busy = true;
    while (ring_valid(r) && r->ci != r->pi) {
        uint32_t desc[4];
        uint64_t daddr, baddr;
        unsigned idx = r->ci, len, offset, eof, sof;
        uint32_t dw2;
        bool rs, ie;

        daddr = ring_base(r) + idx * 16;
        if (pci_dma_read(pd, daddr, desc, sizeof(desc)) != MEMTX_OK) {
            trace_usb4_host_dma_error("tx descriptor read", daddr, 16);
            break;
        }
        dw2 = le32_to_cpu(desc[2]);
        baddr = ((uint64_t)le32_to_cpu(desc[1]) << 32) |
                le32_to_cpu(desc[0]);
        len = dw2 & DESC_LEN_MASK;
        if (!len) {
            len = USB4_HI_MAX_BUF;       /* Spec Table 12-6 */
        }
        eof = (dw2 >> DESC_EOF_PDF_SHIFT) & 0xf;
        sof = (dw2 >> DESC_SOF_PDF_SHIFT) & 0xf;
        rs = dw2 & DESC_RS;
        ie = dw2 & DESC_IE;
        offset = dw2 >> DESC_OFFSET_SHIFT;
        trace_usb4_host_tx_desc(n, idx, baddr, len, eof, sof, dw2);

        bool have_frame = false;

        if (n == 0) {
            if (pci_dma_read(pd, baddr + offset, s->txbuf, len)
                != MEMTX_OK) {
                trace_usb4_host_dma_error("tx buffer read", baddr + offset,
                                          len);
            } else {
                have_frame = true;
            }
            if (have_frame && !(s->icm && eof == USB4_PDF_ICM_REQ) &&
                !s->loopback && !usb4_fabric_tx_ready(s->fabric, eof)) {
                /*
                 * The firmware CM holds config requests and its queue is
                 * full (ICM-PROTOCOL.md 6.2): leave this descriptor
                 * pending, not completed, until the hold drains, so no
                 * request is lost and the guest sees the backpressure
                 * as a TX ring that does not advance.
                 */
                s->tx_blocked = true;
                trace_usb4_host_ring_error("TX", n, "fabric busy, "
                                           "descriptor left pending");
                break;
            }
        } else if (!(r->ctrl & RING_CTRL_RAW)) {
            r->frame_len += len;
            if (eof) {
                trace_usb4_host_ring_error("TX", n,
                                           "frame dropped (no traffic)");
                r->frame_len = 0;
            }
        }

        /*
         * Complete the descriptor (DD, Consumer Index, TX cause) before
         * the packet reaches the fabric, so a guest never sees the reply
         * on RX ring 0 before the request's own TX completion. The data
         * buffer has been fetched at this point (Spec 12.3.2.2).
         */
        if (rs) {
            uint32_t wb = cpu_to_le32(dw2 | DESC_DD);

            if (pci_dma_write(pd, daddr + 8, &wb, 4) != MEMTX_OK) {
                trace_usb4_host_dma_error("tx descriptor write", daddr + 8,
                                          4);
            }
        }
        r->ci = ring_next(r, idx);
        trace_usb4_host_tx_done(n, idx, rs, ie, r->ci);
        if (rs && ie) {
            usb4_host_set_status(s, CAUSE_TX(s, n));
        }
        if (have_frame) {
            usb4_host_tx_frame_out(s, eof, s->txbuf, len);
        }
    }
    r->busy = false;
}

void usb4_host_tx_resume(USB4Host *h)
{
    /* inside a ring walk the walker itself carries on */
    if (h && h->tx_blocked && !h->tx[0].busy) {
        h->tx_blocked = false;
        usb4_host_tx_kick(h, 0);
    }
}

/* ------------------------------------------------------------------ */
/* Reset                                                                */
/* ------------------------------------------------------------------ */

/* Host Interface Reset (Spec 12.6.3.1.3): every HI register to default. */
static void usb4_host_hi_reset(USB4Host *s, const char *why)
{
    trace_usb4_host_reset(why);
    memset(s->tx, 0, sizeof(s->tx));
    memset(s->rx, 0, sizeof(s->rx));
    memset(s->isr, 0, sizeof(s->isr));
    memset(s->imr, 0, sizeof(s->imr));
    memset(s->ivar, 0, sizeof(s->ivar));
    memset(s->itr, 0, sizeof(s->itr));
    memset(s->vac_ctrl, 0, sizeof(s->vac_ctrl));
    s->hi_control = 0;
    if (s->profile == USB4_PROFILE_TB3_ALPINE_RIDGE) {
        /* R2: DMA misc reset value as captured */
        s->hi_control = TB3_AR_DMA_MISC;
    }
    if (s->profile == USB4_PROFILE_TB3_ALPINE_RIDGE || s->itr_fixed) {
        /* R2 and the ADL capture: throttle entries read 0x1f4 */
        for (int i = 0; i < USB4_HI_MSIX_VECTORS; i++) {
            s->itr[i] = INTEL_ITR_INTERVAL;
        }
    }
    s->cl1_enable = 0;
    s->cl2_enable = 0;
    s->tx_blocked = false;
    usb4_host_rx_fifo_clear(s);
    if (s->faults) {
        /* delayed replies were inside the host interface: lost */
        usb4_faults_hi_reset(s->faults);
    }
    usb4_host_update_intx(s);
    if (s->fabric) {
        usb4_fabric_host_reset(s->fabric);
    }
}

static void usb4_host_router_reset(USB4Host *s)
{
    /* Spec 12.6.3.1.2: the whole host router, which includes the HI. */
    usb4_host_hi_reset(s, "host router reset");
    if (s->fabric) {
        usb4_fabric_reset(s->fabric);
    }
}

/*
 * Test-only (x-host-reset, docs/FAULTS.md): a reset the guest did not
 * ask for. @router: Host Router Reset (12.6.3.1.2, under a firmware CM
 * also the ICM's reset, usb4_fabric_reset()); else Host Interface Reset
 * (12.6.3.1.3). Offered on every profile, Alpine Ridge included, which
 * has no Host Router Reset register (R4): the fault models the
 * controller resetting behind the driver's back. Never from MMIO
 * context: QMP or a bottom half.
 */
void usb4_host_inject_reset(USB4Host *h, bool router)
{
    if (router) {
        usb4_host_hi_reset(h, "injected host router reset");
        if (h->fabric) {
            usb4_fabric_reset(h->fabric);
        }
    } else {
        usb4_host_hi_reset(h, "injected host interface reset");
    }
}

/* ------------------------------------------------------------------ */
/* MMIO                                                                 */
/* ------------------------------------------------------------------ */

typedef enum RegKind {
    RK_NONE,
    RK_TX_RING,        /* idx = ring, sub = register within ring */
    RK_RX_RING,
    RK_TX_CTRL,
    RK_TX_CTRL2,
    RK_RX_CTRL,
    RK_RX_PDF,
    RK_ISR, RK_ISC, RK_ISS, RK_IMR, RK_IMC, RK_IMS,
    RK_ITR, RK_IVAR, RK_VAC_CTRL, RK_VAC_STATUS,
    RK_HI_CAPS, RK_HI_RESET, RK_HI_CONTROL, RK_CL1, RK_CL2,
    RK_HR_RESET,
    RK_TB3_MAIL,
} RegKind;

static RegKind usb4_host_decode(hwaddr a, unsigned *idx, unsigned *sub)
{
    *idx = 0;
    *sub = 0;
    if (a < R_TX_BASE_LO + USB4_HI_PATHS * 0x10) {
        *idx = a / 0x10;
        *sub = a & 0xc;
        return RK_TX_RING;
    }
    if (a >= R_RX_BASE_LO && a < R_RX_BASE_LO + USB4_HI_PATHS * 0x10) {
        *idx = (a - R_RX_BASE_LO) / 0x10;
        *sub = a & 0xc;
        return RK_RX_RING;
    }
    if (a >= R_TX_RING_CTRL && a < R_TX_RING_CTRL + USB4_HI_PATHS * 0x20) {
        *idx = (a - R_TX_RING_CTRL) / 0x20;
        switch (a & 0x1f) {
        case 0: return RK_TX_CTRL;
        case 4: return RK_TX_CTRL2;
        default: return RK_NONE;
        }
    }
    if (a >= R_RX_RING_CTRL && a < R_RX_RING_CTRL + USB4_HI_PATHS * 0x20) {
        *idx = (a - R_RX_RING_CTRL) / 0x20;
        switch (a & 0x1f) {
        case 0: return RK_RX_CTRL;
        case 4: return RK_RX_PDF;
        default: return RK_NONE;
        }
    }
#define IN_ARRAY(base, n) (a >= (base) && a < (base) + 4 * (n))
    if (IN_ARRAY(R_ISR, USB4_HI_ISR_DWORDS)) {
        *idx = (a - R_ISR) / 4;
        return RK_ISR;
    }
    if (IN_ARRAY(R_ISC, USB4_HI_ISR_DWORDS)) {
        *idx = (a - R_ISC) / 4;
        return RK_ISC;
    }
    if (IN_ARRAY(R_ISS, USB4_HI_ISR_DWORDS)) {
        *idx = (a - R_ISS) / 4;
        return RK_ISS;
    }
    if (IN_ARRAY(R_IMR, USB4_HI_ISR_DWORDS)) {
        *idx = (a - R_IMR) / 4;
        return RK_IMR;
    }
    if (IN_ARRAY(R_IMC, USB4_HI_ISR_DWORDS)) {
        *idx = (a - R_IMC) / 4;
        return RK_IMC;
    }
    if (IN_ARRAY(R_IMS, USB4_HI_ISR_DWORDS)) {
        *idx = (a - R_IMS) / 4;
        return RK_IMS;
    }
    if (IN_ARRAY(R_ITR, USB4_HI_MSIX_VECTORS)) {
        *idx = (a - R_ITR) / 4;
        return RK_ITR;
    }
    if (IN_ARRAY(R_IVAR, USB4_HI_IVAR_DWORDS)) {
        *idx = (a - R_IVAR) / 4;
        return RK_IVAR;
    }
    if (IN_ARRAY(R_RX_VAC_CTRL, USB4_HI_VAC_DWORDS)) {
        *idx = (a - R_RX_VAC_CTRL) / 4;
        return RK_VAC_CTRL;
    }
    if (IN_ARRAY(R_RX_VAC_STATUS, DIV_ROUND_UP(USB4_HI_PATHS, 32))) {
        *idx = (a - R_RX_VAC_STATUS) / 4;
        return RK_VAC_STATUS;
    }
#undef IN_ARRAY
    switch (a) {
    case R_HI_CAPS: return RK_HI_CAPS;
    case R_HI_RESET: return RK_HI_RESET;
    case R_HI_CONTROL: return RK_HI_CONTROL;
    case R_HI_CL1_ENABLE: return RK_CL1;
    case R_HI_CL2_ENABLE: return RK_CL2;
    case R_HR_RESET: return RK_HR_RESET;
    case R_TB3_INMAIL_DATA:
    case R_TB3_INMAIL_CMD:
    case R_TB3_OUTMAIL_CMD:
    case R_TB3_FW_STS:
        return RK_TB3_MAIL;
    default:
        return RK_NONE;
    }
}

static const char *const ring_sub_name[] = {
    "BASE_LO", "BASE_HI", "PROD_CONS", "SIZE"
};

static const char *usb4_host_reg_name(RegKind k, unsigned sub, bool tx)
{
    switch (k) {
    case RK_TX_RING: return ring_sub_name[sub / 4];
    case RK_RX_RING: return ring_sub_name[sub / 4];
    case RK_TX_CTRL: return "TX_RING_CTRL";
    case RK_TX_CTRL2: return "TX_RING_CTRL+4";
    case RK_RX_CTRL: return "RX_RING_CTRL";
    case RK_RX_PDF: return "RX_PDF_MASKS";
    case RK_ISR: return "ISR";
    case RK_ISC: return "ISC";
    case RK_ISS: return "ISS";
    case RK_IMR: return "IMR";
    case RK_IMC: return "IMC";
    case RK_IMS: return "IMS";
    case RK_ITR: return "ITR";
    case RK_IVAR: return "IVAR";
    case RK_VAC_CTRL: return "RX_VACANCY_CTRL";
    case RK_VAC_STATUS: return "RX_VACANCY_STATUS";
    case RK_HI_CAPS: return "HI_CAPABILITIES";
    case RK_HI_RESET: return "HI_RESET";
    case RK_HI_CONTROL: return "HI_CONTROL";
    case RK_CL1: return "HI_CL1_ENABLE";
    case RK_CL2: return "HI_CL2_ENABLE";
    case RK_HR_RESET: return "HOST_ROUTER_RESET";
    case RK_TB3_MAIL: return "TB3_FW_MAILBOX";
    default: return "?";
    }
}

static void usb4_host_trace_access(bool write, hwaddr a, RegKind k,
                                   unsigned idx, unsigned sub, uint32_t v)
{
    char name[48];
    const char *base = usb4_host_reg_name(k, sub, true);

    switch (k) {
    case RK_TX_RING: case RK_TX_CTRL: case RK_TX_CTRL2:
        snprintf(name, sizeof(name), "TX%u.%s", idx, base);
        break;
    case RK_RX_RING: case RK_RX_CTRL: case RK_RX_PDF:
        snprintf(name, sizeof(name), "RX%u.%s", idx, base);
        break;
    case RK_ISR: case RK_ISC: case RK_ISS: case RK_IMR: case RK_IMC:
    case RK_IMS: case RK_ITR: case RK_IVAR: case RK_VAC_CTRL:
    case RK_VAC_STATUS:
        snprintf(name, sizeof(name), "%s[%u]", base, idx);
        break;
    default:
        snprintf(name, sizeof(name), "%s", base);
        break;
    }
    if (write) {
        trace_usb4_host_mmio_write(a, name, v);
    } else {
        trace_usb4_host_mmio_read(a, name, v);
    }
}

static uint32_t usb4_host_ring_read(USB4Ring *r, unsigned sub, bool tx)
{
    switch (sub) {
    case R_RING_BASE_LO: return r->base_lo;
    case R_RING_BASE_HI: return r->base_hi;
    case R_RING_INDEX: return ((uint32_t)r->pi << 16) | r->ci;
    case R_RING_SIZE:
        return tx ? r->size : (r->size | ((uint32_t)r->buf_size << 16));
    }
    return 0;
}

static uint64_t usb4_host_mmio_read(void *opaque, hwaddr a, unsigned size)
{
    USB4Host *s = opaque;
    unsigned idx, sub;
    RegKind k = usb4_host_decode(a, &idx, &sub);
    uint32_t v = 0;

    usb4_fabric_preos_end(s->fabric);       /* the OS driver is here */
    switch (k) {
    case RK_TX_RING:
        v = usb4_host_ring_read(&s->tx[idx], sub, true);
        break;
    case RK_RX_RING:
        v = usb4_host_ring_read(&s->rx[idx], sub, false);
        break;
    case RK_TX_CTRL:
        v = s->tx[idx].ctrl;
        break;
    case RK_TX_CTRL2:
        v = 0;
        break;
    case RK_RX_CTRL:
        v = s->rx[idx].ctrl;
        break;
    case RK_RX_PDF:
        v = s->rx[idx].pdf_masks;
        break;
    case RK_ISR:
        v = s->isr[idx];
        if (v && usb4_host_isr_read_clears(s)) {
            s->isr[idx] = 0;
            trace_usb4_host_irq_status_clear(idx, v, "read");
            usb4_host_update_intx(s);
        }
        break;
    case RK_IMR:
        v = s->imr[idx];
        break;
    case RK_ISC: case RK_ISS: case RK_IMC: case RK_IMS:
        v = 0;                       /* write-only, vendor defined */
        break;
    case RK_ITR:
        v = s->itr[idx];
        break;
    case RK_IVAR:
        v = s->ivar[idx];
        break;
    case RK_VAC_CTRL:
        v = s->vac_ctrl[idx];
        break;
    case RK_VAC_STATUS: {
        unsigned n;

        for (n = 0; n < USB4_HI_PATHS; n++) {
            v |= s->rx[n].vacancy ? 1u << n : 0;
        }
        break;
    }
    case RK_HI_CAPS:
        /* Spec Table 12-11: Total Paths [10:0], HI version [23:16]. */
        v = s->paths | ((uint32_t)s->hi_version << 16);
        break;
    case RK_HI_RESET:
    case RK_HR_RESET:
        v = 0;                       /* reset completes synchronously */
        break;
    case RK_HI_CONTROL:
        v = s->hi_control;
        break;
    case RK_CL1:
        v = s->cl1_enable;
        break;
    case RK_CL2:
        v = s->cl2_enable;
        break;
    case RK_TB3_MAIL:
        if (s->profile != USB4_PROFILE_TB3_ALPINE_RIDGE) {
            trace_usb4_host_mmio_unimpl_read(a);
            return 0;
        }
        /* ICM-PROTOCOL.md 2.1 - 2.3, R2, R3 */
        switch (a) {
        case R_TB3_INMAIL_DATA:
            v = s->inmail_data;
            break;
        case R_TB3_INMAIL_CMD:
            v = s->inmail_cmd;
            break;
        case R_TB3_OUTMAIL_CMD:
            v = TB3_AR_OUTMAIL |
                (s->been_d3 ? TB3_AR_OUTMAIL_AFTER_D3 : 0);
            if (s->faults) {
                /*
                 * Operating mode, bits 11:8 (2.3); x-icm-mode, test
                 * only: 0 safe mode, default 3 as captured.
                 */
                v = (v & ~0xf00u) |
                    ((uint32_t)usb4_faults_icm_mode(s->faults) << 8);
            }
            break;
        case R_TB3_FW_STS:
            v = TB3_AR_FW_STS;
            break;
        }
        break;
    case RK_NONE:
        trace_usb4_host_mmio_unimpl_read(a);
        return 0;
    }
    usb4_host_trace_access(false, a, k, idx, sub, v);
    return v;
}

static void usb4_host_ring_write(USB4Host *s, unsigned n, unsigned sub,
                                 uint32_t v, bool tx)
{
    USB4Ring *r = tx ? &s->tx[n] : &s->rx[n];
    const char *dir = tx ? "TX" : "RX";

    switch (sub) {
    case R_RING_BASE_LO:
        /* Spec Tables 12-17, 12-22: 16-byte aligned; resets indices. */
        r->base_lo = v & ~0xfu;
        usb4_host_ring_reset_indices(r, dir, n, "base write");
        break;
    case R_RING_BASE_HI:
        r->base_hi = v;
        usb4_host_ring_reset_indices(r, dir, n, "base write");
        break;
    case R_RING_SIZE:
        r->size = v & 0xffff;
        if (!tx) {
            r->buf_size = (v >> 16) & 0xfff;
        }
        if (r->size > USB4_HI_MAX_RING_SIZE) {
            qemu_log_mask(LOG_GUEST_ERROR, "usb4-host: %s ring %u size %u "
                          "exceeds 4096\n", dir, n, r->size);
            r->size = USB4_HI_MAX_RING_SIZE;
        }
        usb4_host_ring_reset_indices(r, dir, n, "size write");
        trace_usb4_host_ring_config(dir, n, ring_base(r), r->size,
                                    r->buf_size, r->ctrl);
        break;
    case R_RING_INDEX:
        if (tx) {
            /* Spec Table 12-19: Producer [31:16] R/W, Consumer RO. */
            unsigned pi = v >> 16;

            if (r->size && pi >= r->size) {
                trace_usb4_host_ring_error(dir, n, "producer >= ring size");
                qemu_log_mask(LOG_GUEST_ERROR, "usb4-host: TX ring %u "
                              "producer %u >= size %u\n", n, pi, r->size);
                break;
            }
            r->pi = pi;
            trace_usb4_host_tx_doorbell(n, r->pi, r->ci);
            usb4_host_tx_kick(s, n);
        } else {
            /* Spec Table 12-24: Consumer [15:0] R/W, Producer RO. */
            unsigned ci = v & 0xffff;

            if (r->size && ci >= r->size) {
                trace_usb4_host_ring_error(dir, n, "consumer >= ring size");
                qemu_log_mask(LOG_GUEST_ERROR, "usb4-host: RX ring %u "
                              "consumer %u >= size %u\n", n, ci, r->size);
                break;
            }
            r->ci = ci;
            trace_usb4_host_rx_doorbell(n, r->pi, r->ci);
            if (n == 0) {
                usb4_host_rx_flush(s);
            }
            usb4_host_eval_vacancy(s, n);
        }
        break;
    }
}

static void usb4_host_ring_ctrl_write(USB4Host *s, unsigned n, uint32_t v,
                                      bool tx)
{
    USB4Ring *r = tx ? &s->tx[n] : &s->rx[n];
    const char *dir = tx ? "TX" : "RX";
    bool was = r->ctrl & RING_CTRL_VALID;
    bool now;

    r->ctrl = v & (tx ? TX_RING_CTRL_WMASK : RX_RING_CTRL_WMASK);
    now = r->ctrl & RING_CTRL_VALID;
    if (n == 0 && now && !(r->ctrl & RING_CTRL_RAW)) {
        /* Spec 12.1: ring 0 is Raw Mode only; we treat it as raw. */
        qemu_log_mask(LOG_GUEST_ERROR, "usb4-host: %s ring 0 enabled "
                      "without Raw Mode\n", dir);
    }
    trace_usb4_host_ring_config(dir, n, ring_base(r), r->size, r->buf_size,
                                r->ctrl);
    if (was == now) {
        return;
    }
    trace_usb4_host_ring_enable(dir, n, now, !!(r->ctrl & RING_CTRL_RAW));
    if (!now) {
        /*
         * Disable. Inferred: the hardware-owned index returns to its
         * default so a later re-enable starts at descriptor 0, matching
         * the CM note under Table 12-24 that the CM resets its own index
         * after clearing Ring Valid. Frames queued for ring 0 belonged
         * to the previous driver instance and are discarded (12.4.2).
         */
        usb4_host_ring_reset_indices(r, dir, n, "ring disabled");
        r->vacancy = false;
        if (!tx && n == 0) {
            usb4_host_rx_fifo_clear(s);
        }
        return;
    }
    if (tx) {
        usb4_host_tx_kick(s, n);
    } else {
        if (n == 0) {
            usb4_host_rx_flush(s);
        }
        usb4_host_eval_vacancy(s, n);
    }
}

/*
 * NHI mailbox, ICM-PROTOCOL.md 2.3 and R3: a command write with the
 * request bit runs synchronously, so the guest's first poll sees the
 * request bit clear; the code stays in bits 7:0 and bit 30 reports an
 * unsupported command. Firmware status and the outbound mailbox are
 * read-only here (R4: the firmware start path is not implemented).
 */
static void usb4_host_mailbox_write(USB4Host *s, hwaddr a, uint32_t v)
{
    bool ok;

    switch (a) {
    case R_TB3_INMAIL_DATA:
        s->inmail_data = v;
        break;
    case R_TB3_INMAIL_CMD:
        if (!(v & TB3_INMAIL_REQUEST)) {
            s->inmail_cmd = v & (0xffu | TB3_INMAIL_ERROR);
            break;
        }
        ok = s->icm && usb4_icm_mailbox(s->icm, v & 0xff, s->inmail_data);
        s->inmail_cmd = (v & 0xff) | (ok ? 0 : TB3_INMAIL_ERROR);
        trace_usb4_host_mailbox(v, ok);
        break;
    default:
        trace_usb4_host_mmio_unimpl_write(a, v);
        break;
    }
}

static void usb4_host_mmio_write(void *opaque, hwaddr a, uint64_t val,
                                 unsigned size)
{
    USB4Host *s = opaque;
    unsigned idx, sub, n;
    RegKind k = usb4_host_decode(a, &idx, &sub);
    uint32_t v = val, old;

    usb4_fabric_preos_end(s->fabric);

    if (k == RK_NONE ||
        (k == RK_TB3_MAIL && s->profile != USB4_PROFILE_TB3_ALPINE_RIDGE)) {
        /* Spec 12.6: writes to non-implemented registers are discarded. */
        trace_usb4_host_mmio_unimpl_write(a, v);
        return;
    }
    usb4_host_trace_access(true, a, k, idx, sub, v);

    switch (k) {
    case RK_TX_RING:
        usb4_host_ring_write(s, idx, sub, v, true);
        break;
    case RK_RX_RING:
        usb4_host_ring_write(s, idx, sub, v, false);
        break;
    case RK_TX_CTRL:
        usb4_host_ring_ctrl_write(s, idx, v, true);
        break;
    case RK_RX_CTRL:
        usb4_host_ring_ctrl_write(s, idx, v, false);
        break;
    case RK_TX_CTRL2:
        break;
    case RK_RX_PDF:
        s->rx[idx].pdf_masks = v;
        break;
    case RK_ISR:
        /* Spec Table 12-28: "A Host shall not write to this register." */
        qemu_log_mask(LOG_GUEST_ERROR, "usb4-host: write to ISR ignored\n");
        break;
    case RK_ISC:
        if (s->profile == USB4_PROFILE_TB3_ALPINE_RIDGE) {
            /*
             * ICM-PROTOCOL.md 2.5 (R6): the Linux client never writes
             * this register on Intel hardware (it reads or uses MSI-X
             * auto-clear). The Intel Windows driver (1.41.1379.0, MSI-X
             * without the auto-clear bit) clears a ring's cause by
             * writing the bit of its interrupt index to 0x37808 for a TX
             * ring and to 0x3780c for an RX ring (RX ring 0: 0x00001000
             * at 0x3780c), after masking it through 0x38208 and before
             * unmasking it through 0x38210 [inf: the driver's register
             * traffic under the emulator, 2026-10-23; the hardware is not
             * captured]. Without this the unmask re-sends the message
             * forever. So either dword clears status dword 0.
             */
            old = s->isr[0] & v;
            s->isr[0] &= ~v;
            if (old) {
                trace_usb4_host_irq_status_clear(0, old, "ISC write (Intel)");
            }
            usb4_host_update_intx(s);
            break;
        }
        old = s->isr[idx] & v;
        s->isr[idx] &= ~v;
        if (old) {
            trace_usb4_host_irq_status_clear(idx, old, "ISC write");
        }
        usb4_host_update_intx(s);
        break;
    case RK_ISS:
        /* Spec Table 12-30: set the bits, as if the causes occurred. */
        for (n = 0; n < 32; n++) {
            if ((v & (1u << n)) && idx * 32 + n < 3 * s->paths) {
                usb4_host_set_status(s, idx * 32 + n);
            }
        }
        break;
    case RK_IMR:
        old = s->imr[idx];
        s->imr[idx] = v;
        usb4_host_mask_changed(s, idx, old);
        break;
    case RK_IMC:
        old = s->imr[idx];
        s->imr[idx] &= ~v;
        usb4_host_mask_changed(s, idx, old);
        break;
    case RK_IMS:
        old = s->imr[idx];
        s->imr[idx] |= v;
        usb4_host_mask_changed(s, idx, old);
        break;
    case RK_ITR:
        if (s->itr_fixed) {
            /*
             * C1: the captured Intel hosts keep Interval at 0x1f4 on any
             * write. Counter (bits 31:16) is not modelled and reads 0.
             */
            trace_usb4_host_mmio_unimpl_write(a, v);
            break;
        }
        /* Stored only; moderation is not modelled (interval treated 0). */
        s->itr[idx] = v;
        break;
    case RK_IVAR:
        s->ivar[idx] = v;
        break;
    case RK_VAC_CTRL:
        s->vac_ctrl[idx] = v;
        for (n = 0; n < USB4_HI_PATHS; n++) {
            usb4_host_eval_vacancy(s, n);
        }
        break;
    case RK_VAC_STATUS:
    case RK_HI_CAPS:
        break;                      /* RO */
    case RK_HI_RESET:
        if (v & 1) {
            usb4_host_hi_reset(s, "host interface reset (RST)");
        }
        break;
    case RK_HR_RESET:
        if (s->profile == USB4_PROFILE_TB3_ALPINE_RIDGE) {
            /* R4: no host router reset on Alpine Ridge (version 0). */
            trace_usb4_host_mmio_unimpl_write(a, v);
            break;
        }
        if (v & 1) {
            usb4_host_router_reset(s);
        }
        break;
    case RK_HI_CONTROL:
        s->hi_control = v;
        break;
    case RK_CL1:
        s->cl1_enable = v & ~1u;
        break;
    case RK_CL2:
        s->cl2_enable = v & ~1u;
        break;
    case RK_TB3_MAIL:
        usb4_host_mailbox_write(s, a, v);
        break;
    case RK_NONE:
        break;
    }
}

static const MemoryRegionOps usb4_host_mmio_ops = {
    .read = usb4_host_mmio_read,
    .write = usb4_host_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    /* Spec 12.6: aligned 32-bit accesses. 64-bit ones are split. */
    .valid = {
        .min_access_size = 4,
        .max_access_size = 8,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

/* ------------------------------------------------------------------ */
/* Accessors for the other components                                    */
/* ------------------------------------------------------------------ */

USB4Fabric *usb4_host_get_fabric(USB4Host *h)
{
    return h ? h->fabric : NULL;
}

/*
 * The tunnel target (usb4-tunnel-port or usb4-tunnel-bridge) backing the
 * PCIe Down adapter of USB4 port @port, or NULL. Resolved lazily because
 * the target may be created after this device.
 */
USB4TunnelPort *usb4_host_get_port_tunnel(USB4Host *h, unsigned port)
{
    const char *id;
    Object *o;

    if (!h || port < 1 || port > 2) {
        return NULL;
    }
    id = port == 1 ? h->tunnel_port_id : h->tunnel_port2_id;
    if (!id) {
        return NULL;
    }
    /*
     * Resolved on every use, never cached: the target may be created
     * after this device, and it may be unrealized and freed before the
     * device router whose tunnel it carries (removal of a whole
     * controller, review 2 #1). Only a realized target is returned.
     */
    o = object_resolve_path_component(
            object_resolve_path("/machine/peripheral", NULL), id);
    if (!o || !object_dynamic_cast(o, "usb4-tunnel-target") ||
        !DEVICE(o)->realized) {
        return NULL;
    }
    return (USB4TunnelPort *)o;
}

USB4TunnelPort *usb4_host_get_tunnel_port(USB4Host *h)
{
    return usb4_host_get_port_tunnel(h, 1);
}

USB4Profile usb4_host_profile(USB4Host *h)
{
    return h->profile;
}

USB4Host *usb4_host_from_bus(BusState *bus)
{
    if (!bus || !bus->parent) {
        return NULL;
    }
    return (USB4Host *)object_dynamic_cast(OBJECT(bus->parent),
                                           TYPE_USB4_HOST);
}

unsigned usb4_host_num_ports(USB4Host *h)
{
    return h->num_ports;
}

bool usb4_host_claim_port(USB4Host *h, unsigned port, USB4Device *d,
                          Error **errp)
{
    if (port < 1 || port > h->num_ports) {
        error_setg(errp, "usb4 port %u out of range (host has %u ports)",
                   port, h->num_ports);
        return false;
    }
    if (h->port_dev[port]) {
        error_setg(errp, "usb4 port %u is already in use", port);
        return false;
    }
    h->port_dev[port] = d;
    h->usb_tries[port] = 0;
    trace_usb4_host_port_claim(port, object_get_canonical_path(OBJECT(d)));
    usb4_host_power_eval(h);
    return true;
}

void usb4_host_release_port(USB4Host *h, unsigned port, USB4Device *d)
{
    if (port >= 1 && port <= h->num_ports && h->port_dev[port] == d) {
        h->port_dev[port] = NULL;
        h->usb_tries[port] = 0;
        trace_usb4_host_port_release(port);
        h->last_left_usb4 = usb4_device_dialect(d) == USB4_DIALECT_USB4;
        usb4_host_power_eval(h);
        /* R33: its USB side goes with it */
        usb4_host_usb_mode_changed(h);
    }
}

USB4Device *usb4_host_port_device(USB4Host *h, unsigned port)
{
    if (port < 1 || port > h->num_ports) {
        return NULL;
    }
    return h->port_dev[port];
}

/* ------------------------------------------------------------------ */
/* USB fallback of a USB4 device router, TB3 profiles (R33)             */
/* ------------------------------------------------------------------ */

/*
 * The P14s's ORICO, not approved in time, re-enumerated as a SuperSpeed
 * USB mass storage device on the Alpine Ridge xHCI (ICM-PROTOCOL.md
 * 13.1, R1-D:161.956) and bound Linux's uas driver (R1-D:1.631). The
 * stand-in sits on the xHCI named by the "xhci" property, backed by the
 * device's NVMe drive, which is free while there is no PCIe tunnel:
 *
 * - usb-fallback=uas: a usb-uas with one scsi-hd, carrying the captured
 *   USB and SCSI identity (usb4_host_uas_desc(), usb4_host_uas_disk());
 *   The default on every machine type, i440FX included: xhci98 ships a
 *   UAS driver for Windows 98 to 7 (xhciuas.sys).
 * - usb-fallback=bot: a Bulk-Only usb-storage with QEMU's identity, an
 *   opt-in for guests without a UAS driver. QEMU's usb-uas has no
 *   Bulk-Only alternate setting; whether the ASM246X has one is not
 *   captured (no lsusb -v) [inf: UAS devices usually do].
 *
 * The disk is attached through the drive's node with share-rw, so
 * removing it does not delete a -drive (blockdev_mark_auto_del()).
 * Not modelled: SuperSpeed Plus Gen 2x1 (R1-D:1.510); QEMU's xHCI runs
 * SuperSpeed devices at 5 Gb/s.
 */
/* The USB bus of an xHCI PCI function, NULL if @o is none. */
static BusState *usb4_host_xhci_bus(Object *o)
{
    BusState *b;

    if (!o || !object_dynamic_cast(o, TYPE_XHCI_PCI)) {
        return NULL;
    }
    QLIST_FOREACH(b, &DEVICE(o)->child_bus, sibling) {
        if (object_dynamic_cast(OBJECT(b), TYPE_USB_BUS)) {
            return b;
        }
    }
    return NULL;
}

/*
 * Check the "xhci" property (R33). A missing device is accepted at
 * realize (it may come later on the command line, @final false); an
 * existing one, and any at machine init done (@final), must be an xHCI
 * with a USB bus.
 */
static bool usb4_host_xhci_check(USB4Host *s, bool final, Error **errp)
{
    Object *o;

    if (!s->xhci_id) {
        return true;
    }
    if (s->profile != USB4_PROFILE_TB3_ALPINE_RIDGE) {
        error_setg(errp, "usb4-host: xhci needs a TB3 profile");
        return false;
    }
    o = object_resolve_path_component(
            object_resolve_path("/machine/peripheral", NULL), s->xhci_id);
    if (!o && !final) {
        return true;
    }
    if (!usb4_host_xhci_bus(o)) {
        error_setg(errp, "usb4-host: xhci=%s is not an xHCI controller "
                   "with a USB bus (use the usb4-tb3-xhci id)", s->xhci_id);
        return false;
    }
    return true;
}

/* 60 Hz timings, 24 bits per pixel. Keep the original 1080p default. */
static bool usb4_display_mode_init(USB4Host *s, Error **errp)
{
    static const struct {
        const char *name;
        unsigned width, height, clock_khz;
    } modes[] = {
        { "1920x1080", 1920, 1080, 148500 },
        { "1280x720",  1280,  720,  74250 },
        { "1024x768",  1024,  768,  65000 },
        { "1280x1024", 1280, 1024, 108000 },
        { "1600x900",  1600,  900, 108000 },
        { "1080x1920", 1080, 1920, 148500 },
    };

    if (s->display_mode && !s->display_port) {
        error_setg(errp, "display-mode requires display-port");
        return false;
    }
    for (size_t i = 0; i < ARRAY_SIZE(modes); i++) {
        if (!s->display_mode || !strcmp(s->display_mode, modes[i].name)) {
            s->display_width = modes[i].width;
            s->display_height = modes[i].height;
            s->display_rate = modes[i].clock_khz * 24 / 1000;
            return true;
        }
    }
    error_setg(errp, "Unsupported USB4 display-mode '%s'", s->display_mode);
    return false;
}

/* Linux enables DP OUT via ADP_DP_CS_0. With ICM the firmware owns the
 * tunnel, so the guest never programs the adapters directly. */
static void usb4_display_changed(USB4Host *s)
{
    USB4Port *p = &s->fabric->hr->ports[s->display_port - 1];
    bool active = p->partner && usb4_port_link_up(p);
    QemuUIInfo info = { 0 };

    if (active && !s->icm) {
        USB4Router *r = p->partner->router;
        USB4Adapter *out = usb4_router_find_kind(r, USB4_ADP_DP_OUT, 0);

        active = out && (out->cs[0x10] & 0xc0000000) == 0xc0000000;
    }
    if (s->display_active == active) {
        return;
    }
    if (active) {
        info.width = s->display_width;
        info.height = s->display_height;
        info.width_mm = (info.width * 509 + 960) / 1920;
        info.height_mm = (info.height * 286 + 540) / 1080;
        info.refresh_rate = 60000;
    }
    dpy_set_ui_info(s->display, &info, false);
    p->display_mbps = active ? s->display_rate : 0;
    s->display_active = active;
}

static void usb4_host_machine_done(Notifier *n, void *data)
{
    USB4Host *s = container_of(n, USB4Host, machine_done);
    Error *err = NULL;

    if (!usb4_host_xhci_check(s, true, &err)) {
        error_report_err(err);
        exit(1);
    }
    if (s->display_port) {
        s->display = qemu_console_lookup_by_device_name("vga", 1, &err);
        if (!s->display || !dpy_ui_info_supported(s->display)) {
            error_report("usb4-host: display requires vga head 1 with UI info");
            error_free(err);
            exit(1);
        }
        s->fabric->display_changed = usb4_display_changed;
        usb4_display_changed(s);
    }
}

static DeviceState *usb4_host_xhci(USB4Host *s)
{
    Object *o;

    if (!s->xhci_id) {
        return NULL;
    }
    o = object_resolve_path_component(
            object_resolve_path("/machine/peripheral", NULL), s->xhci_id);
    if (!usb4_host_xhci_bus(o) || !DEVICE(o)->realized) {
        return NULL;
    }
    return DEVICE(o);
}

/*
 * R33: the ORICO's USB device identity in USB mode [obs] R1-D:1.524
 * (idVendor=174c, idProduct=2463, bcdDevice=1.00, Mfr=2, Product=3,
 * "ASM246X series", "ASMedia"; also R1-D:161.969). The serial number
 * and its string index are redacted in the capture; index 1 is [inf]
 * (the one left free) and its text is the NVMe serial, as before, or
 * QEMU's per-port default built from "USB4EMU". The configurations,
 * interfaces and endpoints stay QEMU's usb-uas ones.
 */
#define USB4_UAS_VID        0x174c
#define USB4_UAS_PID        0x2463
#define USB4_UAS_BCD        0x0100
#define USB4_UAS_STR_SERIAL 1
#define USB4_UAS_STR_MFR    2
#define USB4_UAS_STR_PROD   3

static const USBDesc *usb4_host_uas_desc(USBDevice *u)
{
    static USBDesc desc;
    static USBDescStrings str;
    const USBDesc *base = USB_DEVICE_GET_CLASS(u)->usb_desc;

    if (!desc.str) {
        desc = *base;
        memcpy(str, base->str, sizeof(str));
        /* QEMU's usb-uas uses 1-3 for these and 4-5 for configurations */
        assert(desc.id.iManufacturer < 4 && desc.id.iProduct < 4 &&
               desc.id.iSerialNumber < 4);
        str[USB4_UAS_STR_SERIAL] = "USB4EMU";
        str[USB4_UAS_STR_MFR] = "ASMedia";
        str[USB4_UAS_STR_PROD] = "ASM246X series";
        desc.id.idVendor = USB4_UAS_VID;
        desc.id.idProduct = USB4_UAS_PID;
        desc.id.bcdDevice = USB4_UAS_BCD;
        desc.id.iManufacturer = USB4_UAS_STR_MFR;
        desc.id.iProduct = USB4_UAS_STR_PROD;
        desc.id.iSerialNumber = USB4_UAS_STR_SERIAL;
        desc.str = str;
    }
    return &desc;
}

/* Unplug and drop a realized (or never realized) fallback USB device. */
static void usb4_host_usb_drop(DeviceState *dev)
{
    HotplugHandler *hh = dev->realized ? qdev_get_hotplug_handler(dev)
                                       : NULL;

    if (hh) {
        /* the USB bus detaches and unparents it */
        hotplug_handler_unplug(hh, dev, &error_abort);
    }
    object_unparent(OBJECT(dev));
    object_unref(OBJECT(dev));
}

/* A new USB device of the fallback with id "<host id>-usb<p>". */
static DeviceState *usb4_host_usb_dev_new(USB4Host *s, unsigned p,
                                          const char *type,
                                          const char *serial, Error **errp)
{
    DeviceState *dev = qdev_new(type);

    if (!qdev_set_id(dev, g_strdup_printf("%s-usb%u",
                                          DEVICE(s)->id ? DEVICE(s)->id :
                                          "usb4-host", p), errp) ||
        (serial && *serial &&
         !object_property_set_str(OBJECT(dev), "serial", serial, errp))) {
        object_unparent(OBJECT(dev));
        object_unref(OBJECT(dev));
        return NULL;
    }
    return dev;
}

/*
 * Realize @dev on @bus, keeping a reference for usb_dev[]. On failure
 * (e.g. a permission conflict with a holder not yet released) it is
 * dropped and @retry set.
 */
static bool usb4_host_usb_realize(DeviceState *dev, BusState *bus,
                                  unsigned p, bool *retry)
{
    Error *err = NULL;

    object_ref(OBJECT(dev));
    if (!qdev_realize_and_unref(dev, bus, &err)) {
        object_unparent(OBJECT(dev));
        object_unref(OBJECT(dev));
        trace_usb4_host_usb_fallback(p, error_get_pretty(err));
        error_free(err);
        *retry = true;
        return false;
    }
    return true;
}

/* usb-fallback=bot: QEMU's Bulk-Only usb-storage. */
static DeviceState *usb4_host_bot_new(USB4Host *s, unsigned p,
                                      DeviceState *x, const char *node,
                                      const char *serial, bool *retry)
{
    Error *err = NULL;
    DeviceState *dev = usb4_host_usb_dev_new(s, p, "usb-storage", serial,
                                             &err);

    if (!dev ||
        !object_property_set_str(OBJECT(dev), "drive", node, &err) ||
        !object_property_set_bool(OBJECT(dev), "share-rw", true, &err)) {
        if (dev) {
            object_unparent(OBJECT(dev));
            object_unref(OBJECT(dev));
        }
        warn_reportf_err(err, "usb4-host: USB fallback device: ");
        return NULL;
    }
    if (!usb4_host_usb_realize(dev, usb4_host_xhci_bus(OBJECT(x)), p,
                               retry)) {
        return NULL;
    }
    return dev;
}

/*
 * R33, usb-fallback=uas: the disk behind the ORICO's UAS interface,
 * SCSI identity as captured [obs] R1-D:1.633757 (vendor "ASMT",
 * product "ASM246X", revision "0"), 1.636958 (write cache disabled),
 * 1.663835-1.663993 (preferred minimum I/O 512 bytes, optimal transfer
 * size 2097152 bytes). The capacity is the drive's.
 */
static bool usb4_host_uas_disk(DeviceState *uas, const char *node,
                               Error **errp)
{
    DeviceState *hd = qdev_new("scsi-hd");
    BusState *b, *sbus = NULL;

    QLIST_FOREACH(b, &uas->child_bus, sibling) {
        if (object_dynamic_cast(OBJECT(b), TYPE_SCSI_BUS)) {
            sbus = b;
        }
    }
    assert(sbus);
    if (!object_property_set_str(OBJECT(hd), "drive", node, errp) ||
        !object_property_set_bool(OBJECT(hd), "share-rw", true, errp) ||
        !object_property_set_str(OBJECT(hd), "vendor", "ASMT", errp) ||
        !object_property_set_str(OBJECT(hd), "product", "ASM246X", errp) ||
        !object_property_set_str(OBJECT(hd), "ver", "0", errp) ||
        !object_property_set_str(OBJECT(hd), "write-cache", "off", errp) ||
        !object_property_set_uint(OBJECT(hd), "min_io_size", 512, errp) ||
        !object_property_set_uint(OBJECT(hd), "opt_io_size", 2097152,
                                  errp)) {
        object_unparent(OBJECT(hd));
        object_unref(OBJECT(hd));
        return false;
    }
    /* on failure qdev_realize_and_unref() drops the last reference */
    return qdev_realize_and_unref(hd, sbus, errp);
}

/*
 * usb-fallback=uas: usb-uas with the captured identity and one scsi-hd.
 * A usb-uas created after machine init does not attach by itself (QEMU
 * waits for its SCSI devices); it is attached once the disk exists, in
 * this same bottom half, so the guest never sees it without its disk.
 */
static DeviceState *usb4_host_uas_new(USB4Host *s, unsigned p,
                                      DeviceState *x, const char *node,
                                      const char *serial, bool *retry)
{
    Error *err = NULL;
    DeviceState *dev = usb4_host_usb_dev_new(s, p, "usb-uas", serial, &err);

    if (!dev) {
        warn_reportf_err(err, "usb4-host: USB fallback device: ");
        return NULL;
    }
    USB_DEVICE(dev)->usb_desc = usb4_host_uas_desc(USB_DEVICE(dev));
    if (!usb4_host_usb_realize(dev, usb4_host_xhci_bus(OBJECT(x)), p,
                               retry)) {
        return NULL;
    }
    /* the name QEMU reports (info usb), from the device's own string */
    pstrcpy(USB_DEVICE(dev)->product_desc,
            sizeof(USB_DEVICE(dev)->product_desc), "ASM246X series");
    if (!usb4_host_uas_disk(dev, node, &err)) {
        usb4_host_usb_drop(dev);
        trace_usb4_host_usb_fallback(p, error_get_pretty(err));
        error_free(err);
        *retry = true;
        return NULL;
    }
    if (!USB_DEVICE(dev)->attached &&
        !object_property_set_bool(OBJECT(dev), "attached", true, &err)) {
        usb4_host_usb_drop(dev);
        warn_reportf_err(err, "usb4-host: USB fallback device: ");
        return NULL;
    }
    return dev;
}

static void usb4_host_usb_remove(USB4Host *s, unsigned p)
{
    DeviceState *dev = s->usb_dev[p];

    s->usb_dev[p] = NULL;
    trace_usb4_host_usb_fallback(p, "USB device removed");
    usb4_host_usb_drop(dev);
}

/*
 * Create the USB device of port @p. True if it should be tried again
 * later: the NVMe endpoint of a tunnel that just went down (a machine
 * reset with pre-boot off, an unplug race) still holds the drive. The
 * tunnel's access gate is already closed then; its endpoint is removed
 * from a bottom half and released after RCU, so the handoff waits for
 * that instead of competing for write permission.
 */
static bool usb4_host_usb_create(USB4Host *s, unsigned p)
{
    USB4Device *d = s->port_dev[p];
    const char *drive = usb4_device_nvme_drive(d);
    const char *serial = usb4_device_nvme_serial(d);
    DeviceState *x = usb4_host_xhci(s), *dev;
    BlockBackend *blk;
    bool retry = false;

    if (!x) {
        trace_usb4_host_usb_fallback(p, "no xhci: the device is unusable");
        return false;
    }
    if (!drive || !*drive) {
        trace_usb4_host_usb_fallback(p, "no drive: nothing on the xhci");
        return false;
    }
    blk = blk_by_name(drive);
    if (blk && blk_get_attached_dev(blk)) {
        trace_usb4_host_usb_fallback(p, "drive still held, retry");
        return true;
    }
    if (blk && blk_bs(blk)) {
        drive = bdrv_get_node_name(blk_bs(blk));
    }
    dev = s->usb_uas ? usb4_host_uas_new(s, p, x, drive, serial, &retry)
                     : usb4_host_bot_new(s, p, x, drive, serial, &retry);
    if (!dev) {
        return retry;
    }
    s->usb_dev[p] = dev;
    trace_usb4_host_usb_fallback(p, "USB device on the xhci");
    return false;
}

/*
 * R30, R33 at machine power-on, BIOS Assist: the firmware shows the
 * function that matches the attached link (ICM-PROTOCOL.md 12.3, 13.1).
 * A Thunderbolt link (or none): the NHI, the xHCI hidden. A USB4 device
 * that fell back to USB during POST: the xHCI, which the BIOS had left
 * without resources because it saw the NHI when it enumerated, and the
 * NHI hidden for the whole session (R3: no Thunderbolt traffic through
 * every replug). Without Assist both are always visible.
 */
static void usb4_host_assist_functions(USB4Host *s)
{
    bool usb = false;

    for (unsigned p = 1; p <= s->num_ports; p++) {
        usb |= s->port_dev[p] && usb4_fabric_port_usb_mode(s->fabric, p);
    }
    s->nhi_hidden = s->bios_assist && usb;
    if (s->nhi_hidden) {
        trace_usb4_host_power_state("hidden: USB4 device in USB mode under "
                                    "BIOS Assist");
    }
    usb4_tb3_xhci_set_mode(usb4_host_xhci(s),
                           !s->bios_assist ? USB4_XHCI_NORMAL :
                           usb ? USB4_XHCI_NO_RESOURCES : USB4_XHCI_HIDDEN);
}

#define USB4_USB_RETRY_MS    100
#define USB4_USB_RETRIES     100     /* 10 s */

/*
 * Bring the USB side of every port in line with the fabric (R33). Every
 * attempt, including a retry, re-reads the port's device and mode, so a
 * retry never acts on a device that has since left or changed mode.
 */
static void usb4_host_usb_reconcile(USB4Host *s)
{
    bool retry = false;

    for (unsigned p = 1; p <= s->num_ports; p++) {
        bool want = s->port_dev[p] &&
                    usb4_fabric_port_usb_mode(s->fabric, p);

        if (s->usb_dev[p] && !want) {
            usb4_host_usb_remove(s, p);
        }
        if (!want) {
            s->usb_tries[p] = 0;
            continue;
        }
        if (s->usb_dev[p] || !usb4_host_usb_create(s, p)) {
            s->usb_tries[p] = 0;
        } else if (++s->usb_tries[p] < USB4_USB_RETRIES) {
            retry = true;
        } else if (s->usb_tries[p] == USB4_USB_RETRIES) {
            warn_report("usb4-host: USB4 port %u: drive %s stays in use, no "
                        "USB fallback device", p,
                        usb4_device_nvme_drive(s->port_dev[p]));
        }
    }
    if (retry) {
        timer_mod(s->usb_retry, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                                USB4_USB_RETRY_MS);
    }
}

/*
 * The retry timer only schedules the bottom half: device creation and
 * removal never run on a timer stack (AGENTS.md); the bottom half
 * re-reads the port's device and mode.
 */
static void usb4_host_usb_retry(void *opaque)
{
    USB4Host *s = opaque;

    if (s->usb_bh) {
        qemu_bh_schedule(s->usb_bh);
    }
}

static void usb4_host_usb_bh(void *opaque)
{
    usb4_host_usb_reconcile(opaque);
}

/* Never from MMIO or reset context directly: a bottom half (AGENTS.md). */
void usb4_host_usb_mode_changed(USB4Host *h)
{
    if (h && h->usb_bh) {
        qemu_bh_schedule(h->usb_bh);
    }
}

/* ------------------------------------------------------------------ */
/* Controller power, tb3-alpine-ridge (ICM-PROTOCOL.md 12.2, R27, R28)   */
/* ------------------------------------------------------------------ */

/*
 * The power domain is the secondary bus of the bridge on the root bus
 * above the usb4-host: the PCH root port (q35) or root bridge (i440FX)
 * with the controller's PCIe switch behind it (TOPOLOGY=switch). With
 * the host on the root bus there is no domain and the controller is
 * always powered.
 */
static PCIDevice *usb4_host_power_port(USB4Host *s)
{
    PCIBus *b = pci_get_bus(PCI_DEVICE(s));
    PCIDevice *top = NULL;

    while (!pci_bus_is_root(b)) {
        top = b->parent_dev;
        b = pci_get_bus(top);
    }
    return top;
}

/*
 * What the Windows 98 BIOS matrix shows (ICM-PROTOCOL.md 12.2, README
 * of tests/captures/p14s-gen1): with BIOS Assist on and nothing
 * attached the whole controller is powered down; with Assist off it
 * stays powered. Force power (R28) and an attached device power it.
 */
static bool usb4_host_power_wanted(USB4Host *s)
{
    if (!s->power_auto || s->force_power) {
        return true;
    }
    for (unsigned p = 1; p <= s->num_ports; p++) {
        if (s->port_dev[p]) {
            return true;
        }
    }
    return false;
}

static void usb4_host_presence(USB4Host *s, bool notify)
{
    PCIDevice *rp = usb4_host_power_port(s);

    if (rp && pci_is_express(rp) && rp->exp.exp_cap &&
        (pci_get_word(rp->config + rp->exp.exp_cap + PCI_EXP_FLAGS) &
         PCI_EXP_FLAGS_SLOT)) {
        pcie_cap_slot_set_presence(rp, s->powered, notify);
    }
}

/* Presence after the port's own reset has recomputed it. */
static void usb4_host_presence_bh(void *opaque)
{
    usb4_host_presence(opaque, false);
}

/*
 * The root port (or root bridge) must be a gated tunnel bridge
 * (usb4-tunnel-port on q35, usb4-tunnel-bridge on i440FX): its access
 * gate covers config, INTx, the windows and DMA/MSI of everything below
 * (review 2 #2), and its slot removes the controller from a bottom half.
 */
static USB4TunnelPort *usb4_host_power_domain(USB4Host *s)
{
    PCIDevice *rp = usb4_host_power_port(s);

    if (!rp || !object_dynamic_cast(OBJECT(rp), "usb4-tunnel-target")) {
        return NULL;
    }
    return (USB4TunnelPort *)rp;
}

static void usb4_host_gate(USB4Host *s)
{
    USB4TunnelPort *dom = usb4_host_power_domain(s);

    trace_usb4_host_power(s->powered, s->force_power);
    if (dom) {
        usb4_tunnel_port_power_domain(dom, s->powered);
    }
}

static void usb4_host_power_on_bh(void *opaque)
{
    USB4Host *s = opaque;
    PCIDevice *rp = usb4_host_power_port(s);

    if (s->powered || !usb4_host_power_wanted(s) ||
        !usb4_host_power_domain(s)) {
        return;
    }
    /*
     * Power-up: every function below the root port starts from reset,
     * with the domain still gated; it opens once the reset is complete.
     */
    s->power_cycle = true;
    bus_cold_reset(BUS(pci_bridge_get_sec_bus(PCI_BRIDGE(rp))));
    s->power_cycle = false;
    s->powered = true;
    usb4_host_gate(s);
    /* Root port: presence and link up, hot-plug event to the guest. */
    usb4_host_presence(s, true);
}

static void usb4_host_power_off_timer(void *opaque)
{
    USB4Host *s = opaque;

    if (!s->powered || usb4_host_power_wanted(s)) {
        return;
    }
    s->powered = false;
    usb4_host_presence(s, true);
    usb4_host_gate(s);
}

/* Re-evaluate after a plug, an unplug or a force power change. */
static void usb4_host_power_eval(USB4Host *s)
{
    if (!s->power_on_bh) {
        return;                 /* not the AR profile, or not realized */
    }
    if (usb4_host_power_wanted(s)) {
        timer_del(s->power_off_timer);
        usb4_icm_set_silent(s->icm, false);
        if (!s->powered) {
            qemu_bh_schedule(s->power_on_bh);
        }
    } else if (s->powered && !timer_pending(s->power_off_timer)) {
        /*
         * 35 s fits the dock (ICM-PROTOCOL.md 12.3); after the ORICO
         * the controller read all-ones 10.4-11.4 s after the departure
         * (13.4, R32): power-off-delay-usb4-ms when a USB4 device left
         * last.
         */
        timer_mod(s->power_off_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                  (s->last_left_usb4 && s->power_off_delay_usb4_ms ?
                   s->power_off_delay_usb4_ms : s->power_off_delay_ms));
        /*
         * R32: the firmware stops answering ICM commands from the last
         * device's departure until the power-off (ICM-PROTOCOL.md 12.3,
         * observed on Alpine Ridge; Titan Ridge follows it, inferred).
         */
        usb4_icm_set_silent(s->icm, s->assist_silence);
    }
}

static bool usb4_host_get_force_power(Object *obj, Error **errp)
{
    return USB4_HOST(obj)->force_power;
}

static void usb4_host_set_force_power(Object *obj, bool v, Error **errp)
{
    USB4Host *s = USB4_HOST(obj);

    s->force_power = v;
    usb4_host_power_eval(s);
}

/* ------------------------------------------------------------------ */
/* QOM                                                                  */
/* ------------------------------------------------------------------ */

static void usb4_host_realize(PCIDevice *pd, Error **errp)
{
    USB4Host *s = USB4_HOST(pd);
    bool express = pci_bus_is_express(pci_get_bus(pd));
    USB4FabricConfig cfg = { 0 };
    USB4ICMConfig icfg = { 0 };
    int ret;

    if (!s->profile_str || !strcmp(s->profile_str, "usb4-generic")) {
        s->profile = USB4_PROFILE_USB4_GENERIC;
    } else if (!strcmp(s->profile_str, "tb3-alpine-ridge")) {
        s->profile = USB4_PROFILE_TB3_ALPINE_RIDGE;
        s->tb3_host = USB4_TB3_HOST_AR_LP;
    } else if (!strcmp(s->profile_str, "tb3-titan-ridge")) {
        /*
         * Titan Ridge (docs/ICM-TITAN-RIDGE.md): 4C with two ports by
         * default, 2C with ports=1. This name was a deprecated alias of
         * tb3-alpine-ridge until the Titan Ridge variant existed.
         */
        s->profile = USB4_PROFILE_TB3_ALPINE_RIDGE;
        if (s->num_ports != 1 && s->num_ports != 2) {
            error_setg(errp, "usb4-host: tb3-titan-ridge has ports=1 (2C) "
                       "or ports=2 (4C)");
            return;
        }
        s->tb3_host = s->num_ports == 1 ? USB4_TB3_HOST_TR_2C
                                        : USB4_TB3_HOST_TR_4C;
    } else if (!strcmp(s->profile_str, "tb3-ice-lake")) {
        /*
         * Ice Lake integrated Thunderbolt under its firmware CM
         * (docs/ICM-ICE-LAKE.md, inferred from the Linux client): two
         * ports, NHI0 or with host-domain=1 NHI1.
         */
        s->profile = USB4_PROFILE_TB3_ALPINE_RIDGE;
        s->tb3_host = USB4_TB3_HOST_ICL;
        if (s->num_ports != 2) {
            error_setg(errp, "usb4-host: tb3-ice-lake has two ports");
            return;
        }
        if (s->host_domain > 1) {
            error_setg(errp, "usb4-host: tb3-ice-lake needs host-domain "
                       "0 (NHI0 8a17) or 1 (NHI1 8a0d)");
            return;
        }
        /*
         * BIOS Assist, pre-boot, the TB xHCI and its USB fallback are
         * the P14s platform (ICM-PROTOCOL.md 12, 13); an integrated Ice
         * Lake host has none of them in this model (ICM-ICE-LAKE.md 5).
         */
        if (s->bios_assist || s->xhci_id || s->usb_fallback_str ||
            s->preboot) {
            error_setg(errp, "usb4-host: tb3-ice-lake has no bios-assist, "
                       "preboot, xhci or usb-fallback");
            return;
        }
    } else {
        error_setg(errp, "usb4-host: unknown profile '%s' (use usb4-generic"
                   ", tb3-alpine-ridge, tb3-titan-ridge or tb3-ice-lake)",
                   s->profile_str);
        return;
    }
    s->paths = s->profile == USB4_PROFILE_TB3_ALPINE_RIDGE ? TB3_AR_PATHS
                                                           : USB4_HI_PATHS;
    /* docs/USB4-HOSTS.md: host router preset of the generic profile */
    if (!s->host_model_str || !strcmp(s->host_model_str, "minimal")) {
        s->host_model = USB4_HOST_MODEL_MINIMAL;
    } else if (!strcmp(s->host_model_str, "intel-adl") &&
               s->profile == USB4_PROFILE_USB4_GENERIC) {
        s->host_model = USB4_HOST_MODEL_INTEL_ADL;
        if (s->host_domain > 1) {
            error_setg(errp, "usb4-host: host-model=intel-adl needs host-domain 0..1");
            return;
        }
        /*
         * Captured: 12 rings (HOST_CAPS 0x0000000c in the NHI BAR0
         * dump), matching Max HopID 11 of the host interface adapter.
         */
        s->paths = 12;
        s->num_ports = 2;
    } else if (!strcmp(s->host_model_str, "asm4242") &&
               s->profile == USB4_PROFILE_USB4_GENERIC) {
        /* docs/USB4-HOSTS.md 5: two USB4 ports ([vendor]) */
        s->host_model = USB4_HOST_MODEL_ASM4242;
        s->num_ports = 2;
        if (!usb4_asm_config_check(&s->asm_cfg, errp)) {
            return;
        }
    } else if (!strcmp(s->host_model_str, "amd") &&
               s->profile == USB4_PROFILE_USB4_GENERIC) {
        /* docs/USB4-HOSTS.md 7: minimal layout, AMD router identity */
        s->host_model = USB4_HOST_MODEL_AMD;
        if (s->host_domain >= AMD_ROUTER_DEVICES) {
            error_setg(errp, "usb4-host: host-model=amd needs host-domain "
                       "0..%d", AMD_ROUTER_DEVICES - 1);
            return;
        }
    } else {
        error_setg(errp, "usb4-host: host-model must be minimal, intel-adl, "
                   "asm4242 or amd (usb4-generic profile only)");
        return;
    }
    /*
     * C1: auto follows the captured Intel hosts (TB3 and intel-adl).
     * minimal and asm4242 store writes: no ASM4242 capture or public
     * source documents its throttle registers (docs/USB4-HOSTS.md 5).
     */
    s->itr_fixed = s->itr_fixed_prop == ON_OFF_AUTO_ON ||
                   (s->itr_fixed_prop == ON_OFF_AUTO_AUTO &&
                    (s->profile == USB4_PROFILE_TB3_ALPINE_RIDGE ||
                     s->host_model == USB4_HOST_MODEL_INTEL_ADL));
    /*
     * ADL-8 is intel-adl behaviour: refused on minimal and asm4242, and
     * on the TB3 profiles, where R7 auto-clear is always on and the
     * property would otherwise be silently ignored.
     */
    s->intel_autoclear = s->intel_autoclear_prop == ON_OFF_AUTO_ON ||
                         (s->intel_autoclear_prop == ON_OFF_AUTO_AUTO &&
                          s->host_model == USB4_HOST_MODEL_INTEL_ADL);
    if (s->intel_autoclear && (s->profile != USB4_PROFILE_USB4_GENERIC ||
                               s->host_model != USB4_HOST_MODEL_INTEL_ADL)) {
        error_setg(errp, "usb4-host: intel-autoclear needs "
                   "profile=usb4-generic and host-model=intel-adl");
        return;
    }
    /*
     * R33: the USB side of the fallback, UAS as captured (R1-D:1.631
     * "scsi host0: uas") on every machine type (xhci98 has a UAS driver
     * for Windows 98 to 7), or Bulk-Only on request for guests without
     * one. Only the TB3 firmware CM profiles fall back to USB.
     */
    if (!s->usb_fallback_str || !strcmp(s->usb_fallback_str, "uas")) {
        s->usb_uas = true;
    } else if (!strcmp(s->usb_fallback_str, "bot")) {
        s->usb_uas = false;
    } else {
        error_setg(errp, "usb4-host: usb-fallback must be uas or bot");
        return;
    }
    if (s->usb_fallback_str && s->profile != USB4_PROFILE_TB3_ALPINE_RIDGE) {
        error_setg(errp, "usb4-host: usb-fallback needs a TB3 profile");
        return;
    }
    if (s->profile == USB4_PROFILE_TB3_ALPINE_RIDGE) {
        if (!s->security_str && usb4_host_icl(s)) {
            /*
             * ICM-ICE-LAKE.md 3.4: the Linux Ice Lake client has no
             * approve, so the firmware tunnels by itself (security
             * none) unless security=user is asked for.
             */
            icfg.security = 0;
        } else if (!s->security_str || !strcmp(s->security_str, "user")) {
            icfg.security = 1;
        } else if (!strcmp(s->security_str, "none")) {
            icfg.security = 0;
        } else {
            error_setg(errp, "usb4-host: security must be none or user");
            return;
        }
        icfg.rtd3 = s->rtd3;
        icfg.bios_assist = s->bios_assist;
        icfg.dialect = usb4_tb3_ids[s->tb3_host].dialect;
        icfg.device_id = usb4_tb3_nhi_device(s);
        icfg.nvm_version = usb4_tb3_ids[s->tb3_host].nvm_version;
        /* Ice Lake: no boot ACL in the Linux client (ICM-ICE-LAKE.md 3) */
        icfg.boot_acl_slots = usb4_host_icl(s) ? 0 : 16;
        icfg.preboot = s->preboot;
        icfg.preboot_acl_only = s->preboot_acl_only;
        icfg.usb_fallback_ms = usb4_host_icl(s) ? 0 : s->usb_fallback_ms;
        /* R33: the TB xHCI; a forward reference is checked at init done */
        if (!usb4_host_xhci_check(s, DEVICE(s)->hotplugged, errp)) {
            return;
        }
        /*
         * Observed first driver ready to host router answer: 2.77 s
         * under BIOS Assist with the pre-boot ORICO (R4,
         * ICM-PROTOCOL.md 13.5). Assist off, 0.13-0.80 s; the default
         * keeps 0 there (immediate, as before), and on Titan Ridge,
         * which is not captured.
         */
        icfg.first_ready_hold_ms = s->first_ready_hold_ms >= 0 ?
                                   s->first_ready_hold_ms :
                                   s->bios_assist &&
                                   s->tb3_host == USB4_TB3_HOST_AR_LP ?
                                   2770 : 0;
        icfg.ready_hold_ms = s->ready_hold_ms;
        icfg.approve_link_ms = s->approve_link_ms;
        icfg.approve_resp_ms = s->approve_resp_ms;
        if (!usb4_icm_parse_boot_acl(s->boot_acl, icfg.boot_acl, errp)) {
            return;
        }
        /*
         * Alpine Ridge LP: one Thunderbolt port (ICM-PROTOCOL.md 1);
         * Titan Ridge 2C one, 4C two (ICM-TITAN-RIDGE.md 1); Ice Lake
         * two (ICM-ICE-LAKE.md 1).
         */
        s->num_ports = usb4_tb3_host_two_ports(s->tb3_host) ? 2 : 1;
        /* R27: power follows BIOS Assist unless power=always */
        if (!s->power_str || !strcmp(s->power_str, "auto")) {
            s->power_auto = s->bios_assist;
        } else if (!strcmp(s->power_str, "always")) {
            s->power_auto = false;
        } else {
            error_setg(errp, "usb4-host: power must be auto or always");
            return;
        }
    }
    if (s->num_ports < 1 || s->num_ports > USB4_HI_MAX_PORTS) {
        error_setg(errp, "usb4-host: ports must be 1..%d",
                   USB4_HI_MAX_PORTS);
        return;
    }

    /* Identity (docs/ARCHITECTURE.md section 2, Spec 12.6 class code). */
    if (s->profile == USB4_PROFILE_TB3_ALPINE_RIDGE) {
        /* R1, ICM-PROTOCOL.md 1 */
        pci_config_set_vendor_id(pd->config, PCI_VENDOR_ID_INTEL);
        pci_config_set_device_id(pd->config, usb4_tb3_nhi_device(s));
        pci_config_set_class(pd->config, TB3_AR_CLASS);
        pci_config_set_prog_interface(pd->config, 0);
        pci_set_word(pd->config + PCI_SUBSYSTEM_VENDOR_ID,
                     TB3_AR_SUBSYS_VENDOR);
        pci_set_word(pd->config + PCI_SUBSYSTEM_ID, TB3_AR_SUBSYS_DEVICE);
    } else if (s->host_model == USB4_HOST_MODEL_INTEL_ADL ||
               s->host_model == USB4_HOST_MODEL_AMD) {
        /* Linux nhi.h and pci.ids. NHI PCI IDs differ from router IDs. */
        static const uint16_t adl[] = { 0x463e, 0x466d };
        static const uint16_t amd[] = { 0x162e, 0x162f, 0x1668, 0x1669 };
        bool intel = s->host_model == USB4_HOST_MODEL_INTEL_ADL;
        uint16_t vendor = intel ? PCI_VENDOR_ID_INTEL : PCI_VENDOR_ID_AMD;
        uint16_t device = (intel ? adl : amd)[s->host_domain];

        pci_config_set_vendor_id(pd->config, vendor);
        pci_config_set_device_id(pd->config, device);
        pci_config_set_class(pd->config, PCI_CLASS_SERIAL_USB4);
        pci_config_set_prog_interface(pd->config, PCI_PROGIF_USB4);
        pci_set_word(pd->config + PCI_SUBSYSTEM_VENDOR_ID, vendor);
        pci_set_word(pd->config + PCI_SUBSYSTEM_ID, device);
    } else if (s->host_model == USB4_HOST_MODEL_ASM4242) {
        pci_config_set_vendor_id(pd->config, ASM_VENDOR);
        pci_config_set_device_id(pd->config, ASM_NHI_DEVICE);
        pci_config_set_class(pd->config, PCI_CLASS_SERIAL_USB4);
        pci_config_set_prog_interface(pd->config, PCI_PROGIF_USB4);
        pci_set_word(pd->config + PCI_SUBSYSTEM_VENDOR_ID, ASM_VENDOR);
        pci_set_word(pd->config + PCI_SUBSYSTEM_ID, ASM_NHI_DEVICE);
    } else {
        pci_config_set_vendor_id(pd->config, PCI_VENDOR_ID_REDHAT);
        pci_config_set_device_id(pd->config, PCI_DEVICE_ID_REDHAT_USB4_HOST);
        pci_config_set_class(pd->config, PCI_CLASS_SERIAL_USB4);
        pci_config_set_prog_interface(pd->config, PCI_PROGIF_USB4);
    }
    pci_config_set_revision(pd->config,
                            s->profile == USB4_PROFILE_TB3_ALPINE_RIDGE ?
                            usb4_tb3_ids[s->tb3_host].revision : 1);
    /*
     * INTA#. asm4242: INTx support of the real function is [unk]
     * (AM5-USB4.md 8); kept by default for legacy guests, intx=off
     * removes it so a driver has to work by polling or MSI.
     */
    pd->config[PCI_INTERRUPT_PIN] = s->intx_on ? 1 : 0;
    pd->config[PCI_CACHE_LINE_SIZE] = 0x10;

    /* BAR0: 32-bit non-prefetchable, registers then MSI-X table/PBA. */
    memory_region_init(&s->bar, OBJECT(s), "usb4-host-bar0",
                       USB4_HI_BAR_SIZE);
    memory_region_init_io(&s->regs, OBJECT(s), &usb4_host_mmio_ops, s,
                          "usb4-host-regs", USB4_HI_REGS_SIZE);
    memory_region_add_subregion(&s->bar, 0, &s->regs);
    pci_register_bar(pd, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->bar);

    if (pci_pm_init(pd, 0x80, errp) < 0) {
        return;
    }
    if (s->profile == USB4_PROFILE_TB3_ALPINE_RIDGE) {
        /*
         * The captured NHI enters D3 by runtime suspend (lspci "Status:
         * D3", ICM-PROTOCOL.md 6.5), which the outbound mailbox reflects
         * (R2, 13.5): PMCSR PowerState is writable (PCI PM 1.2 3.2.4).
         */
        pci_set_word(pd->wmask + pd->pm_cap + PCI_PM_CTRL,
                     PCI_PM_CTRL_STATE_MASK);
    }
    if (s->msi_on) {
        /* Spec 12.5.3: MSI mode uses a single vector. */
        Error *err = NULL;

        ret = msi_init(pd, 0x88, 1, true, false, &err);
        if (ret == -ENOTSUP) {
            /* Board without working MSI: INTx only. */
            error_free(err);
        } else if (ret < 0) {
            error_propagate(errp, err);
            return;
        }
    }
    if (s->msix_on && s->profile == USB4_PROFILE_TB3_ALPINE_RIDGE) {
        /* R1/R7: 16 vectors in a 4 KiB BAR1, PBA at 0xfa0 */
        memory_region_init(&s->bar1, OBJECT(s), "usb4-host-msix",
                           TB3_AR_BAR1_SIZE);
        pci_register_bar(pd, 1, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->bar1);
        ret = msix_init(pd, USB4_HI_MSIX_VECTORS,
                        &s->bar1, 1, 0,
                        &s->bar1, 1, TB3_AR_MSIX_PBA, 0xa0, errp);
        if (ret < 0) {
            return;
        }
        for (int i = 0; i < USB4_HI_MSIX_VECTORS; i++) {
            msix_vector_use(pd, i);
        }
    } else if (s->msix_on) {
        ret = msix_init(pd, USB4_HI_MSIX_VECTORS,
                        &s->bar, 0, USB4_HI_MSIX_TABLE,
                        &s->bar, 0, USB4_HI_MSIX_PBA, 0xa0, errp);
        if (ret < 0) {
            return;
        }
        for (int i = 0; i < USB4_HI_MSIX_VECTORS; i++) {
            msix_vector_use(pd, i);
        }
    }
    if (express && usb4_host_icl(s)) {
        /* below the vendor-specific registers 0xc8-0xff [emu] */
        ret = pcie_endpoint_cap_init(pd, ICL_PCIE_CAP);
        if (ret < 0) {
            error_setg(errp, "usb4-host: PCIe capability init failed");
            return;
        }
    } else if (express && s->profile == USB4_PROFILE_TB3_ALPINE_RIDGE) {
        /* R1: PCIe endpoint capability at 0xc0, no USB4 DVSEC */
        ret = pcie_endpoint_cap_init(pd, 0xc0);
        if (ret < 0) {
            error_setg(errp, "usb4-host: PCIe capability init failed");
            return;
        }
        if (s->dsn_on) {
            /*
             * R29 (ICM-PROTOCOL.md 1, 10.1): the captured NHI's first
             * extended capability is the Device Serial Number, the same
             * value as on the controller's switch ports (usb4-tb3-*
             * dsn-value); Windows builds the instance IDs from it.
             */
            pcie_dev_ser_num_init(pd, USB4_DSN_OFFSET, usb4_host_dsn(s));
        }
    } else if (express) {
        /* Alder Lake also uses icl_nhi_ops, reserve 0xc8..0xff. */
        int pos = s->host_model == USB4_HOST_MODEL_INTEL_ADL ?
                  ICL_PCIE_CAP : 0xb0;
        ret = pcie_endpoint_cap_init(pd, pos);
        if (ret < 0) {
            error_setg(errp, "usb4-host: PCIe capability init failed");
            return;
        }
        /*
         * USB4 DVSEC Spec 1.0 section 2: a DVSEC implementer also
         * implements the Device Serial Number capability.
         */
        pcie_dev_ser_num_init(pd, USB4_DSN_OFFSET,
                              ldq_be_p(s->uuid.data));
        /* USB4 DVSEC section 3 and 4: NHI port type, instance 0. */
        pcie_add_capability(pd, PCI_EXT_CAP_ID_DVSEC, 1, USB4_DVSEC_OFFSET,
                            USB4_DVSEC_LEN);
        pci_set_long(pd->config + USB4_DVSEC_OFFSET + 4,
                     USB4_DVSEC_VENDOR_USBIF | (0u << 16) |
                     ((uint32_t)USB4_DVSEC_LEN << 20));
        pci_set_long(pd->config + USB4_DVSEC_OFFSET + 8,
                     USB4_DVSEC_ID_USBIF |
                     ((uint32_t)USB4_DVSEC_PORT_NHI << 16));
        pci_set_long(pd->config + USB4_DVSEC_OFFSET + 12, 0);
    }

    if (usb4_host_icl(s) || s->host_model == USB4_HOST_MODEL_INTEL_ADL) {
        /*
         * ICM-ICE-LAKE.md 2: read-only but for VS_CAP_15, _19 and _22
         * (QEMU leaves bytes after the header writable by default).
         */
        memset(pd->wmask + ICL_VS_CAP_9, 0,
               PCI_CONFIG_SPACE_SIZE - ICL_VS_CAP_9);
        pci_set_long(pd->wmask + ICL_VS_CAP_15, 0xffffffffu);
        pci_set_long(pd->wmask + ICL_VS_CAP_19, 0x000000ffu);
        pci_set_long(pd->wmask + ICL_VS_CAP_22, ICL_VS_CAP_22_WMASK);
        usb4_host_icl_vs_reset(s);
    }

    g_queue_init(&s->rx_fifo);

    /* The usb4 bus for device routers, named "<id>.0". */
    s->bus = qbus_new(TYPE_USB4_BUS, DEVICE(s), NULL);
    qbus_set_hotplug_handler(s->bus, OBJECT(s));

    cfg.profile = s->profile;
    cfg.dialect = s->profile == USB4_PROFILE_TB3_ALPINE_RIDGE ?
                  USB4_DIALECT_TB3 : USB4_DIALECT_USB4;
    if (s->profile == USB4_PROFILE_TB3_ALPINE_RIDGE) {
        cfg.router_vendor_id = TB3_AR_ROUTER_VENDOR;
        cfg.router_device_id = usb4_tb3_router_device(s);
        cfg.tb3_host = s->tb3_host;
    } else if (s->host_model == USB4_HOST_MODEL_ASM4242) {
        cfg.router_vendor_id = ASM_ROUTER_VENDOR;
        cfg.router_device_id = ASM_ROUTER_DEVICE;
    } else if (s->host_model == USB4_HOST_MODEL_AMD) {
        cfg.router_vendor_id = AMD_ROUTER_VENDOR;
        cfg.router_device_id = AMD_ROUTER_DEVICE + s->host_domain;
    } else {
        cfg.router_vendor_id = USB4_GENERIC_ROUTER_VENDOR;
        cfg.router_device_id = USB4_GENERIC_ROUTER_DEVICE;
    }
    cfg.num_usb4_ports = s->num_ports;
    cfg.display_port = s->display_port;
    cfg.uuid = s->uuid;
    {
        /*
         * host_salt: FNV-1a of the canonical QOM path (stable for the same
         * command line, distinct per host) and host-domain. The host UUID
         * would not do: it is random per run unless given.
         */
        g_autofree char *path = object_get_canonical_path(OBJECT(s));
        uint64_t h = 0xcbf29ce484222325ULL;

        for (const char *p = path; p && *p; p++) {
            h = (h ^ (uint8_t)*p) * 0x100000001b3ULL;
        }
        cfg.host_salt = (h ^ s->host_domain) * 0x100000001b3ULL;
    }
    cfg.host_model = s->host_model;
    cfg.host_domain = s->host_domain;
    cfg.asm4242 = s->asm_cfg;
    cfg.preos_cm = s->preos_cm && s->profile == USB4_PROFILE_USB4_GENERIC;
    cfg.preos_usb3 = cfg.preos_cm && s->preos_usb3;
    if (s->preset[0] > 3 || s->preset[1] > 3 ||
        (s->preset[1] && s->num_ports < 2)) {
        error_setg(errp, "Invalid USB4 port mode or port number");
        return;
    }
    if (s->display_port && (s->display_port > s->num_ports ||
                            DEVICE(s)->hotplugged)) {
        error_setg(errp, "display-port requires an existing cold-plug port");
        return;
    }
    if (!usb4_display_mode_init(s, errp)) {
        return;
    }
    s->fabric = usb4_fabric_new(s, &cfg);
    if (s->display_port && (!s->fabric ||
                            s->display_port > s->fabric->hr->nports)) {
        error_setg(errp, "display-port is unavailable on this router");
        if (s->fabric) {
            usb4_fabric_free(s->fabric);
            s->fabric = NULL;
        }
        return;
    }
    if (s->fabric) {
        for (unsigned i = 0; i < MIN(s->fabric->hr->nports, 2); i++) {
            USB4Port *p = &s->fabric->hr->ports[i];

            p->gen2_only = s->preset[i] & 1;
            p->single_lane = s->preset[i] & 2;
        }
    }
    if (!s->fabric) {
        warn_report_once("usb4-host: no fabric available (stub build); "
                         "ring 0 frames will be dropped");
        trace_usb4_host_no_fabric("usb4_fabric_new returned NULL");
    }
    if (s->profile == USB4_PROFILE_TB3_ALPINE_RIDGE) {
        /* ARCHITECTURE.md 4.2b: the emulated firmware CM owns the fabric */
        s->icm = usb4_icm_new(s->fabric, &icfg);
        s->usb_bh = qemu_bh_new(usb4_host_usb_bh, s);
        s->usb_retry = timer_new_ms(QEMU_CLOCK_VIRTUAL, usb4_host_usb_retry,
                                    s);
        s->powered = true;
        s->power_on_bh = qemu_bh_new(usb4_host_power_on_bh, s);
        s->presence_bh = qemu_bh_new(usb4_host_presence_bh, s);
        s->power_off_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL,
                                          usb4_host_power_off_timer, s);
        if (s->power_auto && !usb4_host_power_domain(s)) {
            warn_report("usb4-host: bios-assist power-down needs the "
                        "controller's switch behind a usb4-tunnel-port "
                        "(q35) or usb4-tunnel-bridge (i440FX); it stays "
                        "powered");
            s->power_auto = false;
        }
    }

    if ((s->xhci_id || s->display_port) && !DEVICE(s)->hotplugged) {
        s->machine_done.notify = usb4_host_machine_done;
        qemu_add_machine_init_done_notifier(&s->machine_done);
    }
    if (s->icm || cfg.preos_cm) {
        /* A firmware CM (ICM or preos-cm) builds tunnels during reset. */
        s->post_reset.notify = usb4_host_reconcile_tunnels;
        qemu_add_post_reset_notifier(&s->post_reset);
        s->post_reset_on = true;
    }
    if (msix_present(pd)) {
        /* Pending-vector delivery on unmask: Intel auto-clear (R7). */
        msix_set_vector_notifiers(pd, usb4_host_msix_use,
                                  usb4_host_msix_release, NULL);
    }
    trace_usb4_host_realize(usb4_profile_name(s), s->num_ports,
                            s->paths, express,
                            msi_present(pd), msix_present(pd));
}

static void usb4_host_exit(PCIDevice *pd)
{
    USB4Host *s = USB4_HOST(pd);

    usb4_host_rx_fifo_clear(s);
    usb4_faults_hi_reset(s->faults);
    usb4_icm_free(s->icm);
    s->icm = NULL;
    if (s->usb_bh) {
        qemu_bh_delete(s->usb_bh);
        s->usb_bh = NULL;
        timer_free(s->usb_retry);
        s->usb_retry = NULL;
    }
    if (s->machine_done.notify) {
        qemu_remove_machine_init_done_notifier(&s->machine_done);
        s->machine_done.notify = NULL;
    }
    for (unsigned p = 1; p <= USB4_HI_MAX_PORTS; p++) {
        if (s->usb_dev[p]) {
            usb4_host_usb_remove(s, p);
        }
    }
    if (s->post_reset_on) {
        qemu_remove_post_reset_notifier(&s->post_reset);
        s->post_reset_on = false;
    }
    if (s->power_on_bh) {
        qemu_bh_delete(s->power_on_bh);
        qemu_bh_delete(s->presence_bh);
        timer_free(s->power_off_timer);
        s->power_on_bh = NULL;
    }
    if (s->fabric) {
        s->fabric->display_changed = NULL;
        usb4_fabric_free(s->fabric);
        s->fabric = NULL;
    }
    if (msix_present(pd)) {
        MemoryRegion *mb = s->profile == USB4_PROFILE_TB3_ALPINE_RIDGE ?
                           &s->bar1 : &s->bar;

        msix_unset_vector_notifiers(pd);
        msix_unuse_all_vectors(pd);
        msix_uninit(pd, mb, mb);
    }
    msi_uninit(pd);
}

/*
 * A firmware CM tunnel that is up once the fabric has been reset
 * (pre-boot or security none, R22, R25), including one built before its
 * tunnel target existed, gets its endpoint as a cold insertion before
 * guest firmware enumerates PCI (review 2 #5, #6). It runs after the
 * machine reset has completed and before the CPUs run again: devices
 * may not be realized inside a reset phase.
 */
static void usb4_reconcile_path(USB4Fabric *fabric, USB4TunnelPort *tp,
                                USB4Device *dev)
{
    usb4_tunnel_port_cold_reconcile(tp, dev);
    if (!dev) {
        return;
    }

    /*
     * The parent switch creates the downstream targets. Finish each
     * active path before firmware assigns bus numbers and BARs.
     */
    for (unsigned i = 1; i <= usb4_device_downstream_ports(dev); i++) {
        USB4TunnelPort *down = usb4_device_get_pcie_down_target(dev, i);
        USB4Device *child;

        if (down && usb4_fabric_chained_tunnel(fabric, dev, i, &child) ==
                    USB4_TUNNEL_UP && child) {
            usb4_reconcile_path(fabric, down, child);
        }
    }
}

static void usb4_host_reconcile_tunnels(Notifier *n, void *data)
{
    USB4Host *s = container_of(n, USB4Host, post_reset);

    /*
     * R33: the power-on decided which devices run in USB mode. Their USB
     * device is settled first: one leaving USB mode frees the drive for
     * a pre-boot tunnel's endpoint below.
     */
    if (s->usb_bh) {
        qemu_bh_cancel(s->usb_bh);
        timer_del(s->usb_retry);
        for (unsigned p = 1; p <= s->num_ports; p++) {
            s->usb_tries[p] = 0;
        }
        usb4_host_usb_reconcile(s);
    }
    /* An Alpine Ridge controller switched off has no tunnels (R27). */
    if (!s->fabric || (s->power_on_bh && !s->powered)) {
        return;
    }
    for (unsigned p = 1; p <= s->num_ports; p++) {
        USB4TunnelPort *tp = usb4_host_get_port_tunnel(s, p);

        if (tp && usb4_fabric_tunnel_state(s->fabric, p) == USB4_TUNNEL_UP) {
            usb4_reconcile_path(s->fabric, tp, s->port_dev[p]);
        }
    }
}

static void usb4_host_reset_hold(Object *obj, ResetType type)
{
    USB4Host *s = USB4_HOST(obj);

    /*
     * A controller power-up: ours, or the root bridge resetting the
     * domain for a fresh arrival (ARCHITECTURE.md 4.4a).
     */
    bool cycling = s->power_cycle ||
        (s->power_on_bh &&
         usb4_tunnel_port_power_cycling(usb4_host_power_domain(s)));

    usb4_host_hi_reset(s, "device reset");
    if (usb4_host_icl(s) || s->host_model == USB4_HOST_MODEL_INTEL_ADL) {
        usb4_host_icl_vs_reset(s);
    }
    s->inmail_data = 0;
    s->inmail_cmd = 0;
    s->been_d3 = false;
    if (s->icm && cycling) {
        /* a controller power-up, not machine power-on (R25) */
        usb4_icm_next_reset_hot(s->icm);
    }
    if (s->power_on_bh && !cycling) {
        /* Machine power-on: powered iff wanted (R27, 12.2). */
        timer_del(s->power_off_timer);
        s->powered = usb4_host_power_wanted(s);
        usb4_host_gate(s);
        qemu_bh_schedule(s->presence_bh);
    }
    if (s->fabric) {
        if (type == RESET_TYPE_WAKEUP && !cycling) {
            usb4_fabric_wakeup_reset(s->fabric);
        } else {
            usb4_fabric_reset(s->fabric);
        }
        if (s->icm && !cycling) {
            usb4_host_assist_functions(s);
        }
        /* All devices exist by now: resolve the tunnel targets. */
        for (unsigned p = 1; p <= 2; p++) {
            USB4TunnelPort *tp = usb4_host_get_port_tunnel(s, p);

            if (tp) {
                usb4_fabric_set_pcie_down_rid(s->fabric, p,
                                              usb4_tunnel_port_rid(tp));
            }
        }
    }
}

/* R33: a hidden NHI reads as an empty function and ignores writes. */
static uint32_t usb4_host_read_config(PCIDevice *pd, uint32_t addr, int len)
{
    if (USB4_HOST(pd)->nhi_hidden) {
        return len == 4 ? 0xffffffffu : (1u << (8 * len)) - 1;
    }
    return pci_default_read_config(pd, addr, len);
}

static void usb4_host_write_config(PCIDevice *pd, uint32_t addr,
                                   uint32_t val, int len)
{
    USB4Host *s = USB4_HOST(pd);

    if (s->nhi_hidden) {
        return;
    }
    pci_default_write_config(pd, addr, val, len);
    if (usb4_host_icl(s) || s->host_model == USB4_HOST_MODEL_INTEL_ADL) {
        usb4_host_icl_vs_write(s, addr, len);
    }
    /* MSI/MSI-X enable changes INTx eligibility. */
    usb4_host_update_intx(s);
    /*
     * R2 (ICM-PROTOCOL.md 13.5): the outbound mailbox's low nibble
     * changes from 0 to 5 after the NHI's first D3 (PCI PM 1.2 PMCSR
     * PowerState 3) and stays so until reset.
     */
    if (pd->pm_cap && range_covers_byte(addr, len, pd->pm_cap + PCI_PM_CTRL) &&
        (pci_get_word(pd->config + pd->pm_cap + PCI_PM_CTRL) &
         PCI_PM_CTRL_STATE_MASK) == 3 && !s->been_d3) {
        s->been_d3 = true;
        trace_usb4_host_power_state("D3, outbound mailbox low nibble 5");
    }
}

static const Property usb4_host_properties[] = {
    DEFINE_PROP_STRING("profile", USB4Host, profile_str),
    DEFINE_PROP_STRING("host-model", USB4Host, host_model_str),
    DEFINE_PROP_UINT8("host-domain", USB4Host, host_domain, 0),
    DEFINE_PROP_BOOL("preos-cm", USB4Host, preos_cm, false),
    DEFINE_PROP_BOOL("preos-usb3", USB4Host, preos_usb3, false),
    /*
     * host-model=asm4242 (docs/USB4-HOSTS.md 5). Adapter numbers are
     * inferred; quirks default to the hedges of AM5-USB4.md 8 (on).
     */
    DEFINE_PROP_UINT8("asm-adp-dp", USB4Host, asm_cfg.adp_dp, 5),
    DEFINE_PROP_UINT8("asm-adp-hi", USB4Host, asm_cfg.adp_hi, 7),
    DEFINE_PROP_UINT8("asm-adp-pcie", USB4Host, asm_cfg.adp_pcie, 8),
    DEFINE_PROP_UINT8("asm-adp-usb3", USB4Host, asm_cfg.adp_usb3, 10),
    DEFINE_PROP_BOOL("asm-quirk-pending", USB4Host, asm_cfg.quirk_pending,
                     true),
    DEFINE_PROP_BOOL("asm-quirk-tx-e2e", USB4Host, asm_quirk_e2e, true),
    DEFINE_PROP_BOOL("asm-quirk-credits", USB4Host, asm_cfg.quirk_credits,
                     true),
    DEFINE_PROP_UINT32("asm-nvm-version", USB4Host, asm_cfg.nvm_version,
                       0x200011),
    DEFINE_PROP_UINT32("asm-nvm-date", USB4Host, asm_cfg.nvm_date, 0x250708),
    DEFINE_PROP_BOOL("intx", USB4Host, intx_on, true),
    DEFINE_PROP_UINT32("ports", USB4Host, num_ports, 2),
    DEFINE_PROP_UINT32("port1-mode", USB4Host, preset[0], 0),
    DEFINE_PROP_STRING("display-mode", USB4Host, display_mode),
    DEFINE_PROP_UINT32("display-port", USB4Host, display_port, 0),
    DEFINE_PROP_UINT32("port2-mode", USB4Host, preset[1], 0),
    DEFINE_PROP_STRING("tunnel-port", USB4Host, tunnel_port_id),
    DEFINE_PROP_STRING("tunnel-port2", USB4Host, tunnel_port2_id),
    DEFINE_PROP_STRING("usb3-xhci", USB4Host, usb3_xhci_id),
    DEFINE_PROP_UINT32("usb3-port1", USB4Host, usb3_port[0], 0),
    DEFINE_PROP_UINT32("usb3-port2", USB4Host, usb3_port[1], 0),
    DEFINE_PROP_BOOL("msi", USB4Host, msi_on, true),
    DEFINE_PROP_BOOL("msix", USB4Host, msix_on, true),
    DEFINE_PROP_UUID("uuid", USB4Host, uuid),
    /* R29: Device Serial Number on the tb3 profiles (q35 only) */
    DEFINE_PROP_BOOL("dsn", USB4Host, dsn_on, true),
    DEFINE_PROP_UINT64("dsn-value", USB4Host, dsn_value, 0),
    DEFINE_PROP_BOOL("x-loopback", USB4Host, loopback, false),
    /* Spec Table 12-11: 0x00 = USB4 1.0 / TBT3, 0x40 = USB4 2.0. */
    DEFINE_PROP_UINT8("hi-version", USB4Host, hi_version, 0x00),
    /* tb3-alpine-ridge firmware CM (ARCHITECTURE.md 4.2b, R8) */
    DEFINE_PROP_STRING("security", USB4Host, security_str),
    DEFINE_PROP_BOOL("rtd3", USB4Host, rtd3, false),
    /* BIOS "Support in Pre Boot Environment", off as captured (R25, R26) */
    DEFINE_PROP_BOOL("preboot", USB4Host, preboot, false),
    DEFINE_PROP_BOOL("preboot-acl-only", USB4Host, preboot_acl_only, false),
    DEFINE_PROP_STRING("boot-acl", USB4Host, boot_acl),
    /* BIOS "Thunderbolt BIOS Assist", off as captured (R30, R27) */
    DEFINE_PROP_BOOL("bios-assist", USB4Host, bios_assist, false),
    DEFINE_PROP_STRING("power", USB4Host, power_str),
    DEFINE_PROP_UINT32("power-off-delay-usb4-ms", USB4Host,
                       power_off_delay_usb4_ms, 0),
    DEFINE_PROP_UINT32("power-off-delay-ms", USB4Host, power_off_delay_ms,
                       35000),
    /* R32: ICM unanswered between the last unplug and power-off */
    DEFINE_PROP_BOOL("assist-icm-silence", USB4Host, assist_silence, true),
    /*
     * R33: id of the controller's xHCI (usb4-tb3-xhci) that a USB4
     * device falls back to, and the fallback delay (observed 9.385 s,
     * R1-T:151.727 to 161.112; 0 = never).
     */
    DEFINE_PROP_STRING("xhci", USB4Host, xhci_id),
    DEFINE_PROP_UINT32("usb-fallback-ms", USB4Host, usb_fallback_ms, 9385),
    /* R33: the USB side, uas (default) or bot (see realize) */
    DEFINE_PROP_STRING("usb-fallback", USB4Host, usb_fallback_str),
    /*
     * R8: config requests held after driver ready while devices are
     * announced (ICM-PROTOCOL.md 6.2: 580 ms on a rebind; 13.5: 2.77 s
     * at the first one under BIOS Assist). -1: auto.
     */
    DEFINE_PROP_INT32("first-ready-hold-ms", USB4Host, first_ready_hold_ms,
                      -1),
    DEFINE_PROP_UINT32("ready-hold-ms", USB4Host, ready_hold_ms, 0),
    /*
     * R10: approve timing (0, 0: synchronous). The ORICO: link up after
     * 89 ms, response after 383 ms (ICM-PROTOCOL.md 13.3); the dock:
     * about 60 ms and 358 ms (4.3).
     */
    DEFINE_PROP_UINT32("approve-link-ms", USB4Host, approve_link_ms, 0),
    DEFINE_PROP_UINT32("approve-resp-ms", USB4Host, approve_resp_ms, 0),
    /* C1: Interval fixed at 0x1f4 (auto: TB3, intel-adl; not asm4242) */
    DEFINE_PROP_ON_OFF_AUTO("itr-fixed", USB4Host, itr_fixed_prop,
                            ON_OFF_AUTO_AUTO),
    /* ADL-8: Intel MSI-X auto-clear (DMA misc bit 2) on intel-adl */
    DEFINE_PROP_ON_OFF_AUTO("intel-autoclear", USB4Host, intel_autoclear_prop,
                            ON_OFF_AUTO_AUTO),
};

static const VMStateDescription usb4_host_vmstate = {
    .name = "usb4-host",
    .unmigratable = 1,
};

static void usb4_host_unplug(HotplugHandler *hotplug_dev, DeviceState *dev,
                             Error **errp)
{
    qdev_unrealize(dev);
}

static void usb4_host_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    HotplugHandlerClass *hc = HOTPLUG_HANDLER_CLASS(klass);

    k->realize = usb4_host_realize;
    k->exit = usb4_host_exit;
    k->config_read = usb4_host_read_config;
    k->config_write = usb4_host_write_config;
    k->vendor_id = PCI_VENDOR_ID_REDHAT;
    k->device_id = PCI_DEVICE_ID_REDHAT_USB4_HOST;
    k->class_id = PCI_CLASS_SERIAL_USB4;
    k->revision = 1;
    rc->phases.hold = usb4_host_reset_hold;
    hc->unplug = usb4_host_unplug;
    dc->desc = "USB4 / Thunderbolt 3 host interface";
    dc->vmsd = &usb4_host_vmstate;
    device_class_set_props(dc, usb4_host_properties);
    set_bit(DEVICE_CATEGORY_USB, dc->categories);
}

static char *usb4_get_links(Object *obj, Error **errp)
{
    USB4Host *s = USB4_HOST(obj);
    USB4Fabric *f = s->fabric;
    GString *out;
    uint64_t count;

    if (!f) {
        return g_strdup("{}");
    }
    out = g_string_new(NULL);
    g_string_append_printf(out, "{\"display\":%s,\"ports\":[",
                           s->display_active ? "true" : "false");
    for (unsigned i = 0; i < f->hr->nports; i++) {
        USB4Port *p = &f->hr->ports[i];
        bool up = usb4_port_link_up(p);
        bool dual = !usb4_link_single(p) && (p->bonded || s->icm);
        bool usb3 = up && p->partner &&
                    p->partner->router->usb3.state == USB4_TUNNEL_UP;

        g_string_append_printf(out,
            "%s{\"port\":%u,\"speed\":%u,\"lanes\":%u,"
            "\"mode\":\"gen%ux%u\",\"usb3\":%s,"
            "\"display_mbps\":%u,\"rx_bytes\":%" PRIu64 ","
            "\"tx_bytes\":%" PRIu64 ",\"fault\":%s,\"pcie\":%s,\"retimer\":%s}",
            i ? "," : "", i + 1, up ? (usb4_link_gen2(p) ? 10 : 20) : 0,
            up ? (dual ? 2 : 1) : 0, p->gen2_only ? 2u : 3u,
            p->single_lane ? 1u : 2u, usb3 ? "true" : "false", p->display_mbps,
            p->transferred[1], p->transferred[0], p->link_fault ? "true" : "false",
            usb4_fabric_tunnel_state(f, i + 1) == USB4_TUNNEL_UP ?
            "true" : "false", p->has_retimer ? "true" : "false");
    }
    g_string_append(out, "],\"events\":[");
    count = MIN(f->event_seq, ARRAY_SIZE(f->link_events));
    for (uint64_t i = 0; i < count; i++) {
        uint64_t seq = f->event_seq - count + i;
        unsigned idx = seq % ARRAY_SIZE(f->link_events);

        g_string_append_printf(out,
            "%s{\"seq\":%" PRIu64 ",\"ms\":%" PRId64 ",\"port\":%u,"
            "\"up\":%s}", i ? "," : "", seq + 1, f->link_events[idx].ms,
            f->link_events[idx].port, f->link_events[idx].up ?
            "true" : "false");
    }
    g_string_append(out, "]}");
    return g_string_free(out, false);
}

static void usb4_set_link(Object *obj, const char *value, Error **errp)
{
    USB4Host *s = USB4_HOST(obj);
    USB4Port *p;
    unsigned port;
    const char *mode;

    if (!s->fabric || !value || value[0] < '1' || value[0] > '2' ||
        value[1] != ':' || value[0] - '0' > s->fabric->hr->nports) {
        error_setg(errp, "Expected a valid port:mode");
        return;
    }
    port = value[0] - '1';
    p = &s->fabric->hr->ports[port];
    mode = value + 2;
    if (!strcmp(mode, "down")) {
        p->link_fault = true;
    } else if (!strcmp(mode, "up")) {
        p->link_fault = false;
    } else {
        unsigned preset = s->preset[port];

        if (strcmp(mode, "restore") &&
            (qemu_strtoui(mode, NULL, 10, &preset) || preset > 3)) {
            error_setg(errp, "Expected down, up, restore or 0..3");
            return;
        }
        if (usb4_port_link_up(p) &&
            (p->gen2_only != !!(preset & 1) ||
             p->single_lane != !!(preset & 2))) {
            error_setg(errp, "Disconnect the link before changing its mode");
            return;
        }
        p->gen2_only = preset & 1;
        p->single_lane = preset & 2;
        if (!strcmp(mode, "restore")) {
            p->link_fault = false;
        }
    }
    usb4_fabric_port_changed(p);
}

static void usb4_host_instance_init(Object *obj)
{
    /* Hybrid device: express on a PCIe bus, conventional elsewhere. */
    PCI_DEVICE(obj)->cap_present |= QEMU_PCI_CAP_EXPRESS;
    object_property_add_str(obj, "link-state", usb4_get_links, NULL);
    object_property_add_str(obj, "link-control", NULL, usb4_set_link);
    /* R28: platform force power, settable at run time with qom-set */
    object_property_add_bool(obj, "force-power", usb4_host_get_force_power,
                             usb4_host_set_force_power);
    /* Test-only fault injection (usb4-fault.c, docs/FAULTS.md) */
    USB4_HOST(obj)->faults = usb4_faults_new(USB4_HOST(obj));
}

static void usb4_host_instance_finalize(Object *obj)
{
    usb4_faults_free(USB4_HOST(obj)->faults);
}

static const TypeInfo usb4_host_info = {
    .name = TYPE_USB4_HOST,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(USB4Host),
    .class_init = usb4_host_class_init,
    .instance_init = usb4_host_instance_init,
    .instance_finalize = usb4_host_instance_finalize,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_PCIE_DEVICE },
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { TYPE_HOTPLUG_HANDLER },
        { }
    },
};

static void usb4_host_register_types(void)
{
    type_register_static(&usb4_host_info);
}

type_init(usb4_host_register_types)
