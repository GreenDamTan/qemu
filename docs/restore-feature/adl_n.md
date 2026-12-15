# Alder Lake-N PCIe Root Port

标准 Q35 上用独立设备组合 PCIe 拓扑。管理端指定槽位、功能号和下游设备。

```sh
qemu-system-x86_64 -machine pc-q35-11.0,usb=off \
  -device adl-n-pcie-root-port-1c0,id=rp0,bus=pcie.0,addr=1c.0,chassis=1,slot=1
```

## 设备 ID 表

新增文件中用一个表描述每个 root port：

```c
typedef struct ADLNRootPortInfo {
    const char *name;
    uint16_t device_id;
    const char *desc;
} ADLNRootPortInfo;
```

设备映射：

```text
adl-n-pcie-root-port-1c0 -> 0x54b8
adl-n-pcie-root-port-1c1 -> 0x54b9
adl-n-pcie-root-port-1c2 -> 0x54ba
adl-n-pcie-root-port-1c3 -> 0x54bb
adl-n-pcie-root-port-1c6 -> 0x54be
adl-n-pcie-root-port-1d0 -> 0x54b0
adl-n-pcie-root-port-1d2 -> 0x54b2
adl-n-pcie-root-port-1d3 -> 0x54b3
```

QOM 注册使用 `type_register_static_array()`，每个 `TypeInfo` 通过 `class_data` 指向对应的 `ADLNRootPortInfo`。

这样避免写 8 份重复 class init 函数。

## Class Init 说明

`adl_n_root_port_class_init()` 是最重要的函数。它设置：

```c
k->vendor_id = PCI_VENDOR_ID_INTEL;
k->device_id = info->device_id;
k->revision = ADL_N_ROOT_PORT_REVISION;
dc->desc = info->desc;
dc->vmsd = &vmstate_adl_n_root_port;
```

这些字段影响 `lspci -nn` 中看到的 vendor/device ID 和 revision。

Root port class 参数：

```c
rpc->aer_vector = adl_n_root_port_aer_vector;
rpc->interrupts_init = adl_n_root_port_interrupts_init;
rpc->interrupts_uninit = adl_n_root_port_interrupts_uninit;
rpc->exp_offset = ADL_N_ROOT_PORT_EXP_OFFSET;
rpc->aer_offset = ADL_N_ROOT_PORT_AER_OFFSET;
rpc->acs_offset = ADL_N_ROOT_PORT_ACS_OFFSET;
rpc->ssvid_offset = ADL_N_ROOT_PORT_SSVID_OFFSET;
rpc->ssid = 0;
```

当前 offset 取值：

```text
SSVID offset  0x40
PCIe offset   0x90
AER offset    0x100
ACS offset    0x100 + PCI_ERR_SIZEOF
```

这些值参考 QEMU 现有 root port 写法，尚未按实机 `lspci -xxxx` 校准。后续如果要做更真实的 `lspci -vv`，应先拿到实机 root port config dump，再决定是否调整。

## Root Port Realize 路径

`adl_n_root_port.c` 没有自己的 realize。它继承 `hw/pci-bridge/pcie_root_port.c` 中的 `rp_realize()`。

关键流程：

```c
pci_config_set_interrupt_pin(d->config, 1);
pci_bridge_initfn(d, TYPE_PCIE_BUS);
pcie_port_init_reg(d);
pci_bridge_ssvid_init(d, rpc->ssvid_offset, dc->vendor_id, rpc->ssid, errp);
rpc->interrupts_init(d, errp);
pcie_cap_init(d, rpc->exp_offset, PCI_EXP_TYPE_ROOT_PORT, p->port, errp);
pcie_cap_arifwd_init(d);
pcie_cap_deverr_init(d);
pcie_cap_slot_init(d, s);
pcie_cap_root_init(d);
pcie_chassis_create(s->chassis);
pcie_chassis_add_slot(s);
pcie_aer_init(d, PCI_ERR_VER, rpc->aer_offset, PCI_ERR_SIZEOF, errp);
pcie_aer_root_init(d);
pcie_acs_init(d, rpc->acs_offset);
```

这解释了为什么命令行要传：

```text
port=<n>
chassis=<n>
slot=<n>
```

`port` 会进入 PCIe capability 的 port number。`chassis` 和 `slot` 用于 QEMU PCIe slot/chassis 管理，避免 slot 冲突。

## VMState 说明

新增类型使用：

```c
static const VMStateDescription vmstate_adl_n_root_port = {
    .name = "adl-n-pcie-root-port",
    .priority = MIG_PRI_PCI_BUS,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = pcie_cap_slot_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj.parent_obj.parent_obj, PCIESlot),
        VMSTATE_STRUCT(parent_obj.parent_obj.parent_obj.exp.aer_log,
                       PCIESlot, 0, vmstate_pcie_aer_log, PCIEAERLog),
        VMSTATE_MSIX(parent_obj.parent_obj.parent_obj, PCIESlot),
        VMSTATE_END_OF_LIST()
    }
};
```

这里直接继承 `TYPE_PCIE_ROOT_PORT`，实际对象布局是：

```text
PCIESlot
  PCIEPort parent_obj
    PCIBridge parent_obj
      PCIDevice parent_obj
```

所以 `VMSTATE_PCI_DEVICE(parent_obj.parent_obj.parent_obj, PCIESlot)` 指向 `PCIDevice`。

如果后续新增自己的 instance struct，例如：

```c
typedef struct ADLNRootPort {
    PCIESlot parent_obj;
    ...
} ADLNRootPort;
```

则 VMState 字段路径要重新调整，不能照抄当前写法。

## MSI-X 说明

当前中断初始化使用：

```c
msix_init_exclusive_bar(d, ADL_N_ROOT_PORT_MSIX_NR_VECTOR, 0, errp);
msix_vector_use(d, 0);
```

这与 QEMU generic `pcie-root-port` 的做法接近。AER vector 固定返回 0：

```c
static uint8_t adl_n_root_port_aer_vector(const PCIDevice *d)
{
    return 0;
}
```

如果后续希望更贴近实机，需要比较实机 root port 的 MSI/MSI-X capability。某些 Intel root port 样例使用 MSI 而不是 MSI-X，例如 `ioh3420.c`。是否切换取决于目标实机 config space。
