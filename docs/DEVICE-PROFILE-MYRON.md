# Device Profile: Redmi K90 Pro Max (`myron`)

Captured read-only via wireless ADB (`192.168.8.100:5555`) on `2026-12-21`.

## Identity & OS

| Field | Value |
|---|---|
| `ro.product.model` | `25102RKBEC` |
| `ro.product.device` | `myron` |
| `ro.product.board` | `canoe` |
| `ro.soc.model` | `SM8850` |
| `ro.mi.os.version.name` | `OS4.0` |
| `ro.build.version.release` / `sdk` | `17` / `37` |
| `ro.build.display.id` | `CP2A.260605.016` |
| `getenforce` | `Enforcing` |
| Root | `KernelSU 3.3.2` (`uid=0`, `context=u:r:ksu:s0`) |

## Kernel

- `uname -a`: `Linux localhost 6.12.69-android16-6-g43b5ab7e247d-abogki561813157-4k #1 SMP PREEMPT Tue Sep  8 15:08:49 UTC 2026 aarch64 Toybox`
- Toolchain: `Android (14043575, +pgo, +bolt, +lto, +mlgo, based on r536225) clang version 19.0.1`, `LLD 19.0.1`
- BTF: `/sys/kernel/btf/vmlinux` present (`7078963` bytes)
- `kptr_restrict`: `2`
- `modules_disabled`: `0`
- `/sys/kernel/security/lockdown`: absent
- `vermagic`: `6.12.69-android16-6-g43b5ab7e247d-abogki561813157-4k SMP preempt mod_unload modversions aarch64`
- `modversions` / KMI trimming: `CONFIG_MODVERSIONS=y`, `CONFIG_ASM_MODVERSIONS=y`, `CONFIG_BASIC_MODVERSIONS=y`, `CONFIG_TRIM_UNUSED_KSYMS=y`
  - All core symbols needed by `carplay_gadget.ko` are verified exported in `/proc/kallsyms`: `usb_gadget_register_driver_owner`, `usb_gadget_unregister_driver`, `usb_ep_alloc_request`, `usb_ep_free_request`, `usb_ep_queue`, `usb_ep_dequeue`, `misc_register`, `misc_deregister`, `usb_role_switch_set_role`.
  - Note: `cdc_ncm.ko` already carries alias `usb:v05ACp12A8d*dc*dsc*dp*ic*isc*ip*in02*` and `ic02isc0Dip00`.

Relevant Kconfig flags:

```text
CONFIG_MODULES=y
CONFIG_MODULE_SIG=y
CONFIG_MODULE_SIG_ALL=y
# CONFIG_MODULE_SIG_FORCE is not set     # Unsigned out-of-tree .ko allowed
CONFIG_MODULE_SIG_PROTECT=y              # New module name unaffected
CONFIG_CFI_CLANG=y                       # Prefer clean usb_gadget_driver over kprobe pointer hacks
CONFIG_KPROBES=y
CONFIG_KALLSYMS=y
CONFIG_KALLSYMS_ALL=y
CONFIG_BPF=y / CONFIG_BPF_SYSCALL=y / CONFIG_BPF_LSM=y / CONFIG_BPF_JIT=y
CONFIG_TYPEC=y / CONFIG_TYPEC_UCSI=y / CONFIG_TYPEC_TCPM=y / CONFIG_TYPEC_TCPCI=y
CONFIG_USB_DWC3=y / CONFIG_USB_DWC3_DUAL_ROLE=y / CONFIG_USB_DWC3_QCOM=y
CONFIG_USB_ROLE_SWITCH=y
CONFIG_USB_CONFIGFS=y / CONFIG_USB_CONFIGFS_F_FS=y / CONFIG_USB_CONFIGFS_NCM=y / CONFIG_USB_CONFIGFS_F_HID=y
CONFIG_USB_NET_CDC_NCM=m                 # cdc_ncm.ko already loaded in lsmod
```

Present kernel symbols (verified in `/proc/kallsyms`):
- `composite_setup` (`T`)
- `configfs_composite_setup` (`t`)
- `usb_composite_probe` (`T`)
- `typec_set_data_role` (`T`)
- `usb_role_switch_set_role` (`T`)

## USB Subsystem

- **UDC**: `/sys/class/udc/a600000.dwc3`
- **Role switch**:
  - `/sys/class/usb_role/a600000.ssusb-role-switch/role` (`rw-r--r--`, idle value `none`)
  - `/sys/class/usb_role/a600000.dwc3-role-switch/` (no `role` sysfs attribute)
- **MSM glue mode**: `/sys/devices/platform/soc/a600000.ssusb/mode` (`rw-rw---- system usb`, idle value `none`)
- **Type-C PD**: `/sys/class/typec/port0/` (`usb_power_delivery_revision = 3.0`, idle `data_role = host [device]`, `power_role = source [sink]`)
- **ConfigFS**: `/config/usb_gadget/g1` (active, `UDC=a600000.dwc3`, `0x18d1:0x4e11`, `ffs.adb`); `/config/usb_gadget/g2` (unbound, `0x0000:0x0000`)
- **Props**:
  - `sys.usb.config = adb`
  - `persist.sys.usb.config = adb`
  - `sys.usb.configfs = 2`
  - `sys.usb.controller = a600000.dwc3`
- **Loaded USB modules of note**: `cdc_ncm`, `cdc_ether`, `usbnet`, `dwc3_msm`, `usbmon`, `xm_usb_pri_interface`
- **DebugFS**: `/sys/kernel/debug/usb/` not mounted by default (mount debugfs temporarily when capturing with `usbmon`).
- **Pre-installed KSU modules of note**: `ksu_adb_port` (keeps wireless ADB alive during USB gadget switching).

## Car Head Unit Cable

- **Port type**: **USB-A** on car head unit (connected with a **USB-A to USB-C cable**).
- **Implication**: No CC-to-CC USB Power Delivery (`DR_Swap`) negotiation exists over A-to-C. Do **not** rely on `/sys/class/typec/port0/data_role` for reversal; target `/sys/class/usb_role/a600000.ssusb-role-switch/role` (fallback `/sys/devices/platform/soc/a600000.ssusb/mode`) instead, and verify `dwc3_msm` keeps `power_role=sink` without fighting the car's 5V VBUS.

