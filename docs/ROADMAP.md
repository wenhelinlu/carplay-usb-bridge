# Wired CarPlay Bring-Up Roadmap

## M1 — Apple Descriptor Spoof & EP0 Request Capture (Observe Only)

Goal: Confirm the car head unit recognizes `0x05AC:0x12A8` and logs the exact vendor control requests (`0x53`, `0x51`, or others) without risking a role-switch wedge.

- [ ] Build `kmod/carplay_gadget.ko` against `android16-6.12` GKI headers matching `6.12.69-android16-6-g43b5ab7e247d-abogki561813157-4k`.
- [ ] Keep wireless ADB active (`ksu_adb_port`).
- [ ] Unbind `g1` (`setprop sys.usb.config none`, clear `/config/usb_gadget/g1/UDC`).
- [ ] Load `insmod carplay_gadget.ko udc_name=a600000.dwc3 auto_signal_51=0`.
- [ ] Plug phone into car head unit USB port.
- [ ] Record `dmesg` / `/dev/carplay_gadget` lines for `USB_TYPE_VENDOR` requests (`bmRequestType`, `bRequest`, `wValue`, `wIndex`, `wLength`).
- [ ] Restore USB via `tools/m2-restore.sh`.

**Pass criteria:** Car sends Apple role-switch probe (expected `0x53` and/or `0x51`).

## M2 — Role Switch & Host Re-Enumeration

Goal: Flip the phone from USB Device to USB Host **without forcing VBUS power source** and enumerate the car head unit.

- [ ] Test whether `a600000.ssusb-role-switch/role` (`echo host`) or `a600000.ssusb/mode` (`echo host`) cleanly switches data role on the car cable (A-to-C vs C-to-C).
- [ ] Confirm `power_role` does not fight the car's VBUS 5V supply.
- [ ] Trigger switch immediately upon EP0 `0x51` event from `/dev/carplay_gadget` (unload `carplay_gadget.ko` or keep unbound during host mode).
- [ ] Inspect `/sys/bus/usb/devices/*/bInterfaceClass` or `carplay-usbd probe`.

**Pass criteria:** Car head unit appears as a USB device exposing:
- iAP2 interface: `bInterfaceClass=0xff`, `bInterfaceSubClass=0xf0`, `bInterfaceProtocol=0x00`
- CDC NCM interface: `bInterfaceClass=0x02`, `bInterfaceSubClass=0x0d`

## M3 — USB iAP2 Handshake & NCM IPv6 Reachability

- [ ] Open iAP2 bulk/interrupt endpoints in `carplay-usbd`.
- [ ] Send `FF 55 02 00 EE 10` detect marker, complete `SYN` / `SYN|ACK`, `0x1D01`, and MFi check (`0xAA00`–`0xAA05`).
- [ ] Bring up CDC NCM network interface (`cdc_ncm.ko` default; fallback plan: userspace NTB + `smoltcp` if HyperOS framework interferes).
- [ ] Verify link-local `fe80::` neighbor discovery and mDNS (`_airplay._tcp` / `_carplay-ctrl._tcp`) over the NCM interface.

## M4 — `hypercar-wired` Integration

- [ ] Implement `UsbIap2LinkChannel` against `Iap2LinkChannel`.
- [ ] Add wired mode branch in `Iap2SenderSession` (skip `0x5702`/`0x5703`, use `0x4300` wired group 0).
- [ ] Implement `UsbSocketProvider` using `SCM_RIGHTS` FD passing from `carplay-usbd`.
- [ ] Validate display, touch, audio, cluster/HUD, and clean disconnect/restore on Redmi K90 Pro Max.
