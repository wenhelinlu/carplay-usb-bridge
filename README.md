# carplay-usb-bridge

Companion **Root + Kernel Gadget** bridge enabling **direct wired Apple CarPlay** on rooted Android phones (paired with [hypercar-wired](https://github.com/wenhelinlu/hypercar-wired), forked from [fw867/hypercar](https://github.com/fw867/hypercar)).

> **Why a separate repo?**
> `hypercar` upstream focuses on root-free wireless CarPlay. Isolating the kernel module (`carplay_gadget.ko`), Root daemon (`carplay-usbd`), and KernelSU packaging here keeps `hypercar-wired` a thin, rebase-friendly adapter while letting us iterate rapidly on M1/M2/M3 without rebuilding the Android APK.

## Target Reference Device

Verified live on **Redmi K90 Pro Max (`25102RKBEC` / `myron` / `SM8850`)**:
- OS: HyperOS `OS4.0` (Android 17, SDK 37)
- Kernel: `6.12.69-android16-6-g43b5ab7e247d-abogki561813157-4k` (GKI, `CFI_CLANG=y`, `# CONFIG_MODULE_SIG_FORCE is not set`)
- Root: KernelSU `3.3.2`
- UDC: `a600000.dwc3` (`CONFIG_USB_DWC3_DUAL_ROLE=y`)
- Role control: `/sys/class/usb_role/a600000.ssusb-role-switch/role` and `/sys/devices/platform/soc/a600000.ssusb/mode`
- Host NCM driver: `cdc_ncm.ko` (`CONFIG_USB_NET_CDC_NCM=m`, already loaded)

See [docs/DEVICE-PROFILE-MYRON.md](docs/DEVICE-PROFILE-MYRON.md) for the full probe snapshot.

## Architecture

```text
[kmod/carplay_gadget.ko]   Standalone usb_gadget_driver (no kprobe / CFI-safe)
   └─ Binds a600000.dwc3, spoofs 0x05AC:0x12A8, handles EP0 0x53/0x51,
      emits structured events via /dev/carplay_gadget
            │
[daemon/carplay-usbd]      Root daemon (Rust)
   ├─ Saves & restores /config/usb_gadget/g1 + sys.usb.config (adb/mtp)
   ├─ Switches USB role to host on 0x51 (WITHOUT forcing power_role=source)
   ├─ Opens car head unit iAP2 interface (0xFF/0xF0/0x00) via usbfs
   ├─ Tracks CDC NCM interface (0x02/0x0D) link-local fe80:: address
   └─ Serves hypercar-wired over Unix socket (iAP2 frames + SCM_RIGHTS FDs)
            │
[hypercar-wired]           Thin Kotlin/Rust adapter
   ├─ UsbIap2LinkChannel -> Iap2SenderSession + Mfi3AccessoryVerifier
   └─ UsbSocketProvider  -> RustCoreBridge -> rust-core AirPlay engine
```

## Layout

| Path | Description |
|---|---|
| `kmod/` | `carplay_gadget.c` standalone USB gadget driver + Kbuild Makefile + build script |
| `daemon/` | `carplay-usbd` Rust daemon (ConfigFS, role switch, usbfs iAP2, NCM, Unix IPC) |
| `ksu-module/` | KernelSU module packaging template (`service.sh`, `module.prop`) |
| `tools/` | `m1-probe.ps1` and emergency `m2-restore.sh` |
| `docs/` | Device profile, IPC wire protocol, and M1–M4 roadmap |

## Milestones

- **M1 (Observe-only):** Unbind `g1`, load `carplay_gadget.ko` (`mode=observe`), plug into car, capture exact EP0 `0x53`/`0x51` setup packets.
- **M2 (Role Switch & Re-enum):** Respond to `0x51`, switch `a600000.ssusb-role-switch` to `host` (keep VBUS sink), confirm car enumerates with `FF/F0/00` (iAP2) + `02/0D` (CDC NCM).
- **M3 (Raw Protocol Probe):** Run `FF 55 02 00 EE 10` -> `0x1D01` -> `0xAA05` over USB iAP2, verify `fe80::` reachability and `_airplay._tcp` mDNS on the NCM interface.
- **M4 (HyperCar Integration):** Connect `hypercar-wired` `feat/wired-usb` branch to `carplay-usbd` and verify video, audio, and touch.

## Safety Notice

**Always keep wireless ADB enabled while testing M1/M2.** Taking over `a600000.dwc3` disconnects USB ADB until `tools/m2-restore.sh` (or a reboot) restores `sys.usb.config`. Never force `power_role=source` when connected to a car head unit that supplies VBUS.

## License

Match upstream compatibility expectations (GPL-2.0 for kernel module `kmod/`, GPL-3.0 recommended for userspace components interacting with `hypercar-wired`).
