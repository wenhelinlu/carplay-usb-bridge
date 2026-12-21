//! Pure-Rust USB descriptor parser for locating CarPlay interfaces on the car head unit
//! after role reversal:
//!   - iAP2:    class=0xFF, subclass=0xF0, protocol=0x00 (Interrupt IN + Bulk IN + Bulk OUT)
//!   - CDC NCM: class=0x02, subclass=0x0D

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
                // Interface descriptor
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
                // Endpoint descriptor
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

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn detects_iap2_and_ncm_interfaces() {
        // Minimal config + iAP2 interface (3 EPs) + CDC NCM interface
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
}
