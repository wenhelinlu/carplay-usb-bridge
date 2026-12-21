//! Pure-Rust USB descriptor parser and Linux/Android `usbfs` transport for CarPlay
//! interfaces after role reversal:
//!   - iAP2:    class=0xFF, subclass=0xF0, protocol=0x00 (Interrupt IN + Bulk IN + Bulk OUT)
//!   - CDC NCM: class=0x02, subclass=0x0D

use std::io;

pub const IAP2_DETECT_MARKER: [u8; 6] = [0xFF, 0x55, 0x02, 0x00, 0xEE, 0x10];

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct EndpointInfo {
    pub address: u8,
    pub attributes: u8,
    pub max_packet_size: u16,
}

impl EndpointInfo {
    pub fn is_in(&self) -> bool {
        (self.address & 0x80) != 0
    }
    pub fn is_bulk(&self) -> bool {
        (self.attributes & 0x03) == 0x02
    }
    pub fn is_interrupt(&self) -> bool {
        (self.attributes & 0x03) == 0x03
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct InterfaceInfo {
    pub number: u8,
    pub alt_setting: u8,
    pub class: u8,
    pub subclass: u8,
    pub protocol: u8,
    pub endpoints: Vec<EndpointInfo>,
}

impl InterfaceInfo {
    pub fn is_iap2(&self) -> bool {
        self.class == 0xFF && self.subclass == 0xF0 && self.protocol == 0x00
    }

    pub fn is_cdc_ncm(&self) -> bool {
        self.class == 0x02 && self.subclass == 0x0D
    }

    pub fn bulk_in(&self) -> Option<u8> {
        self.endpoints
            .iter()
            .find(|ep| ep.is_in() && ep.is_bulk())
            .map(|ep| ep.address)
    }

    pub fn bulk_out(&self) -> Option<u8> {
        self.endpoints
            .iter()
            .find(|ep| !ep.is_in() && ep.is_bulk())
            .map(|ep| ep.address)
    }

    pub fn interrupt_in(&self) -> Option<u8> {
        self.endpoints
            .iter()
            .find(|ep| ep.is_in() && ep.is_interrupt())
            .map(|ep| ep.address)
    }
}

/// Parses raw USB descriptors (concatenated device/config/interface/endpoint descriptors,
/// as returned by `/dev/bus/usb/BBB/DDD` on Linux).
pub fn parse_interfaces(raw: &[u8]) -> Vec<InterfaceInfo> {
    let mut out = Vec::new();
    let mut current: Option<InterfaceInfo> = None;
    let mut pos = 0usize;

    while pos + 2 <= raw.len() {
        let len = raw[pos] as usize;
        if len < 2 || pos + len > raw.len() {
            break;
        }
        let desc_type = raw[pos + 1];
        let body = &raw[pos..pos + len];

        match desc_type {
            0x04 if len >= 9 => {
                if let Some(prev) = current.take() {
                    out.push(prev);
                }
                current = Some(InterfaceInfo {
                    number: body[2],
                    alt_setting: body[3],
                    class: body[5],
                    subclass: body[6],
                    protocol: body[7],
                    endpoints: Vec::new(),
                });
            }
            0x05 if len >= 7 => {
                if let Some(intf) = current.as_mut() {
                    intf.endpoints.push(EndpointInfo {
                        address: body[2],
                        attributes: body[3],
                        max_packet_size: u16::from_le_bytes([body[4], body[5]]),
                    });
                }
            }
            _ => {}
        }

        pos += len;
    }

    if let Some(last) = current {
        out.push(last);
    }
    out
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct UsbCandidate {
    pub path: String,
    pub vid: u16,
    pub pid: u16,
    pub iap2: Option<InterfaceInfo>,
    pub has_ncm: bool,
}

/// Scans `/dev/bus/usb` for any enumerated device exposing CarPlay iAP2 and/or CDC NCM.
#[cfg(any(target_os = "linux", target_os = "android"))]
pub fn scan_usbfs() -> Vec<UsbCandidate> {
    use std::fs;
    let mut results = Vec::new();
    let Ok(buses) = fs::read_dir("/dev/bus/usb") else {
        return results;
    };
    for bus in buses.flatten() {
        let Ok(devs) = fs::read_dir(bus.path()) else {
            continue;
        };
        for dev in devs.flatten() {
            let path = dev.path();
            let Ok(raw) = fs::read(&path) else {
                continue;
            };
            if raw.len() < 18 || raw[1] != 0x01 {
                continue;
            }
            let vid = u16::from_le_bytes([raw[8], raw[9]]);
            let pid = u16::from_le_bytes([raw[10], raw[11]]);
            let intfs = parse_interfaces(&raw[18..]);
            let iap2 = intfs.iter().find(|i| i.is_iap2()).cloned();
            let has_ncm = intfs.iter().any(|i| i.is_cdc_ncm());
            if iap2.is_some() || has_ncm {
                results.push(UsbCandidate {
                    path: path.to_string_lossy().to_string(),
                    vid,
                    pid,
                    iap2,
                    has_ncm,
                });
            }
        }
    }
    results
}

#[cfg(not(any(target_os = "linux", target_os = "android")))]
pub fn scan_usbfs() -> Vec<UsbCandidate> {
    Vec::new()
}

// Linux/Android usbfs ioctl definitions (<linux/usbdevice_fs.h>)
#[cfg(any(target_os = "linux", target_os = "android"))]
mod ioctl_defs {
    use std::mem;

    const IOC_WRITE: u32 = 1;
    const IOC_READ: u32 = 2;

    const fn ioc(dir: u32, ty: u8, nr: u8, size: usize) -> u32 {
        (dir << 30) | ((size as u32) << 16) | ((ty as u32) << 8) | (nr as u32)
    }

    #[repr(C)]
    pub struct UsbdevfsBulkTransfer {
        pub ep: libc::c_uint,
        pub len: libc::c_uint,
        pub timeout: libc::c_uint,
        pub data: *mut libc::c_void,
    }

    #[repr(C)]
    pub struct UsbdevfsDisconnectClaim {
        pub interface: libc::c_uint,
        pub flags: libc::c_uint,
        pub driver: [libc::c_char; 256],
    }

    pub const USBDEVFS_BULK: u32 =
        ioc(IOC_READ | IOC_WRITE, b'U', 2, mem::size_of::<UsbdevfsBulkTransfer>());
    pub const USBDEVFS_CLAIMINTERFACE: u32 =
        ioc(IOC_READ, b'U', 15, mem::size_of::<libc::c_uint>());
    pub const USBDEVFS_RELEASEINTERFACE: u32 =
        ioc(IOC_READ, b'U', 16, mem::size_of::<libc::c_uint>());
    pub const USBDEVFS_DISCONNECT_CLAIM: u32 =
        ioc(IOC_READ, b'U', 27, mem::size_of::<UsbdevfsDisconnectClaim>());
}

/// Open handle to a claimed CarPlay iAP2 USB interface via `/dev/bus/usb/BBB/DDD`.
#[cfg(any(target_os = "linux", target_os = "android"))]
pub struct UsbfsIap2 {
    fd: i32,
    intf_num: u32,
    bulk_in: u8,
    bulk_out: u8,
    #[allow(dead_code)]
    int_in: Option<u8>,
}

#[cfg(any(target_os = "linux", target_os = "android"))]
unsafe impl Send for UsbfsIap2 {}
#[cfg(any(target_os = "linux", target_os = "android"))]
unsafe impl Sync for UsbfsIap2 {}

#[cfg(any(target_os = "linux", target_os = "android"))]
impl UsbfsIap2 {
    pub fn open(candidate: &UsbCandidate) -> io::Result<Self> {
        use std::ffi::CString;

        let intf = candidate.iap2.as_ref().ok_or_else(|| {
            io::Error::new(io::ErrorKind::NotFound, "candidate has no iAP2 interface")
        })?;
        let bulk_in = intf.bulk_in().ok_or_else(|| {
            io::Error::new(io::ErrorKind::NotFound, "iAP2 interface missing bulk IN endpoint")
        })?;
        let bulk_out = intf.bulk_out().ok_or_else(|| {
            io::Error::new(io::ErrorKind::NotFound, "iAP2 interface missing bulk OUT endpoint")
        })?;
        let c_path = CString::new(candidate.path.as_str())
            .map_err(|_| io::Error::new(io::ErrorKind::InvalidInput, "invalid usbfs path"))?;
        let fd = unsafe { libc::open(c_path.as_ptr(), libc::O_RDWR | libc::O_CLOEXEC) };
        if fd < 0 {
            return Err(io::Error::last_os_error());
        }

        let intf_num = intf.number as libc::c_uint;
        let claim = ioctl_defs::UsbdevfsDisconnectClaim {
            interface: intf_num,
            flags: 0,
            driver: [0; 256],
        };
        let rc = unsafe { libc::ioctl(fd, ioctl_defs::USBDEVFS_DISCONNECT_CLAIM as _, &claim) };
        if rc < 0 {
            let rc2 = unsafe { libc::ioctl(fd, ioctl_defs::USBDEVFS_CLAIMINTERFACE as _, &intf_num) };
            if rc2 < 0 {
                let err = io::Error::last_os_error();
                unsafe { libc::close(fd) };
                return Err(err);
            }
        }

        Ok(Self {
            fd,
            intf_num,
            bulk_in,
            bulk_out,
            int_in: intf.interrupt_in(),
        })
    }

    pub fn read_bulk(&self, buf: &mut [u8], timeout_ms: u32) -> io::Result<usize> {
        let mut xfer = ioctl_defs::UsbdevfsBulkTransfer {
            ep: self.bulk_in as libc::c_uint,
            len: buf.len() as libc::c_uint,
            timeout: timeout_ms,
            data: buf.as_mut_ptr() as *mut libc::c_void,
        };
        let n = unsafe { libc::ioctl(self.fd, ioctl_defs::USBDEVFS_BULK as _, &mut xfer) };
        if n < 0 {
            return Err(io::Error::last_os_error());
        }
        Ok(n as usize)
    }

    pub fn write_bulk(&self, data: &[u8], timeout_ms: u32) -> io::Result<usize> {
        let mut xfer = ioctl_defs::UsbdevfsBulkTransfer {
            ep: self.bulk_out as libc::c_uint,
            len: data.len() as libc::c_uint,
            timeout: timeout_ms,
            data: data.as_ptr() as *mut libc::c_void,
        };
        let n = unsafe { libc::ioctl(self.fd, ioctl_defs::USBDEVFS_BULK as _, &mut xfer) };
        if n < 0 {
            return Err(io::Error::last_os_error());
        }
        Ok(n as usize)
    }

    #[allow(dead_code)]
    pub fn bulk_in_ep(&self) -> u8 {
        self.bulk_in
    }

    #[allow(dead_code)]
    pub fn bulk_out_ep(&self) -> u8 {
        self.bulk_out
    }

    #[allow(dead_code)]
    pub fn int_in_ep(&self) -> Option<u8> {
        self.int_in
    }
}

#[cfg(any(target_os = "linux", target_os = "android"))]
impl Drop for UsbfsIap2 {
    fn drop(&mut self) {
        unsafe {
            let _ = libc::ioctl(
                self.fd,
                ioctl_defs::USBDEVFS_RELEASEINTERFACE as _,
                &self.intf_num,
            );
            libc::close(self.fd);
        }
    }
}

#[cfg(not(any(target_os = "linux", target_os = "android")))]
pub struct UsbfsIap2;

#[cfg(not(any(target_os = "linux", target_os = "android")))]
impl UsbfsIap2 {
    pub fn open(_candidate: &UsbCandidate) -> io::Result<Self> {
        Err(io::Error::new(
            io::ErrorKind::Unsupported,
            "usbfs only supported on Linux/Android",
        ))
    }

    pub fn read_bulk(&self, _buf: &mut [u8], _timeout_ms: u32) -> io::Result<usize> {
        Err(io::Error::new(
            io::ErrorKind::Unsupported,
            "usbfs only supported on Linux/Android",
        ))
    }

    pub fn write_bulk(&self, _data: &[u8], _timeout_ms: u32) -> io::Result<usize> {
        Err(io::Error::new(
            io::ErrorKind::Unsupported,
            "usbfs only supported on Linux/Android",
        ))
    }
}

pub fn format_hex(bytes: &[u8]) -> String {
    bytes
        .iter()
        .map(|b| format!("{b:02x}"))
        .collect::<Vec<_>>()
        .join(" ")
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn detects_iap2_and_ncm_interfaces() {
        let raw: Vec<u8> = vec![
            // Config desc (9 bytes)
            9, 0x02, 48, 0, 2, 1, 0, 0xC0, 250,
            // iAP2 interface (class FF, subclass F0, proto 00)
            9, 0x04, 0, 0, 3, 0xFF, 0xF0, 0x00, 0,
            // Interrupt IN 0x81
            7, 0x05, 0x81, 0x03, 64, 0, 4,
            // Bulk IN 0x82
            7, 0x05, 0x82, 0x02, 0, 2, 0,
            // Bulk OUT 0x03
            7, 0x05, 0x03, 0x02, 0, 2, 0,
            // CDC NCM interface (class 02, subclass 0D)
            9, 0x04, 1, 0, 0, 0x02, 0x0D, 0x00, 0,
        ];

        let intfs = parse_interfaces(&raw);
        assert_eq!(intfs.len(), 2);
        assert!(intfs[0].is_iap2());
        assert_eq!(intfs[0].interrupt_in(), Some(0x81));
        assert_eq!(intfs[0].bulk_in(), Some(0x82));
        assert_eq!(intfs[0].bulk_out(), Some(0x03));
        assert!(intfs[1].is_cdc_ncm());
    }

    #[test]
    fn formats_iap2_detect_marker() {
        assert_eq!(format_hex(&IAP2_DETECT_MARKER), "ff 55 02 00 ee 10");
    }
}
