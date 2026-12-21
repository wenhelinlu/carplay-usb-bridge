# IPC Protocol: `carplay-usbd` <-> `hypercar-wired`

Transport: Unix Domain Stream Socket (`AF_UNIX`, `SOCK_STREAM`).
Default path: `/dev/socket/carplay_usb.sock` (or configurable `--socket` path reachable by HyperCar).

## Frame Format

Little-endian header followed by payload bytes:

```text
+----------+---------------+---------------------+
| type: u8 | len: u32 LE   | payload: [u8; len]  |
+----------+---------------+---------------------+
```

Max frame payload: `65536` bytes.

## Message Types

### Bridge -> Client (events & incoming data)

| Type | Name | Payload |
|---|---|---|
| `0x01` | `StateEvent` | JSON UTF-8: `{"state":"idle\|spoofing\|role_switching\|connected\|error","detail":"...","ncm_ifname":"usb0","car_ipv6":"fe80::...","iap2_ready":true}` |
| `0x02` | `Iap2Rx` | Raw iAP2 link bytes read from the car USB Bulk IN endpoint (`0xFF/0xF0/0x00`) |
| `0x03` | `Ep0VendorEvent` | JSON UTF-8 mirroring `/dev/carplay_gadget` EP0 vendor setup packets |
| `0x11` | `FdReply` | 1 byte status (`0` = ok + 1 FD via `SCM_RIGHTS`, non-zero = errno/failure) |
| `0x7F` | `Pong` | Echo of `Ping` payload |

### Client -> Bridge (commands & outgoing data)

| Type | Name | Payload |
|---|---|---|
| `0x80` | `StartSession` | JSON UTF-8: `{"observe_only":false}` |
| `0x81` | `StopSession` | Empty; triggers role reset + ConfigFS restore |
| `0x82` | `Iap2Tx` | Raw iAP2 link bytes to write to the car USB Bulk OUT endpoint |
| `0x90` | `OpenTcpFd` | JSON UTF-8: `{"host":"fe80::...%usb0","port":7000,"timeout_ms":5000}` -> replies with `FdReply` (`SCM_RIGHTS`) |
| `0x91` | `OpenUdpFd` | JSON UTF-8: `{"host":"fe80::...%usb0","port":0}` -> replies with `FdReply` (`SCM_RIGHTS`); `port=0` binds ephemeral socket on NCM interface |
| `0x92` | `BindTimingFd` | Empty + 1 FD via `SCM_RIGHTS` -> binds passed UDP FD via `SO_BINDTODEVICE` to NCM interface; replies with `FdReply` (no FD attached) |
| `0xFE` | `Ping` | Arbitrary bytes echoed in `Pong` |

This maps 1:1 onto HyperCar's existing interfaces:
- `Iap2LinkChannel` (`app/.../iap2/Iap2SenderSession.kt`) <-> `Iap2Rx` / `Iap2Tx`
- `RustCoreBridge.SocketProvider` (`app/.../core/RustCoreBridge.kt`) <-> `OpenTcpFd` / `OpenUdpFd` / `BindTimingFd`
