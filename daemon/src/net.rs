//! CDC NCM network interface discovery and `SO_BINDTODEVICE` socket helpers.

use std::io;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct NetIface {
    pub name: String,
    pub operstate: String,
    pub ipv6_link_local: Vec<String>,
}

/// Lists non-loopback USB-like network interfaces (`usb*`, `ncm*`, `eth*`).
#[cfg(any(target_os = "linux", target_os = "android"))]
pub fn list_usb_ifaces() -> Vec<NetIface> {
    use std::fs;
    let mut out = Vec::new();
    let Ok(entries) = fs::read_dir("/sys/class/net") else {
        return out;
    };
    for entry in entries.flatten() {
        let name = entry.file_name().to_string_lossy().to_string();
        if !(name.starts_with("usb") || name.starts_with("ncm") || name.starts_with("eth")) {
            continue;
        }
        let operstate = fs::read_to_string(entry.path().join("operstate"))
            .unwrap_or_default()
            .trim()
            .to_string();
        let ipv6_link_local = read_link_local_v6(&name);
        out.push(NetIface {
            name,
            operstate,
            ipv6_link_local,
        });
    }
    out
}

#[cfg(not(any(target_os = "linux", target_os = "android")))]
pub fn list_usb_ifaces() -> Vec<NetIface> {
    Vec::new()
}

#[cfg(any(target_os = "linux", target_os = "android"))]
fn read_link_local_v6(ifname: &str) -> Vec<String> {
    let Ok(contents) = std::fs::read_to_string("/proc/net/if_inet6") else {
        return Vec::new();
    };
    parse_if_inet6(&contents, ifname)
}

pub fn parse_if_inet6(contents: &str, target_ifname: &str) -> Vec<String> {
    let mut addrs = Vec::new();
    for line in contents.lines() {
        let parts: Vec<&str> = line.split_whitespace().collect();
        if parts.len() < 6 || parts[5] != target_ifname {
            continue;
        }
        let hex = parts[0];
        if hex.len() != 32 || !hex.to_ascii_lowercase().starts_with("fe80") {
            continue;
        }
        let groups: Vec<&str> = (0..8).map(|i| &hex[i * 4..i * 4 + 4]).collect();
        addrs.push(format!("{}%{}", groups.join(":"), target_ifname));
    }
    addrs
}

/// Binds an open Linux/Android socket FD to a specific network interface via `SO_BINDTODEVICE`.
#[cfg(any(target_os = "linux", target_os = "android"))]
pub fn bind_socket_to_device(fd: i32, ifname: &str) -> io::Result<()> {
    let c_name = std::ffi::CString::new(ifname)
        .map_err(|_| io::Error::new(io::ErrorKind::InvalidInput, "invalid ifname"))?;
    let ret = unsafe {
        libc::setsockopt(
            fd,
            libc::SOL_SOCKET,
            libc::SO_BINDTODEVICE,
            c_name.as_ptr() as *const libc::c_void,
            (ifname.len() + 1) as libc::socklen_t,
        )
    };
    if ret < 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(())
}

#[cfg(not(any(target_os = "linux", target_os = "android")))]
pub fn bind_socket_to_device(_fd: i32, _ifname: &str) -> io::Result<()> {
    Err(io::Error::new(
        io::ErrorKind::Unsupported,
        "SO_BINDTODEVICE only supported on Linux/Android",
    ))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_fe80_from_proc_net_if_inet6() {
        let sample = "\
fe80000000000000021122fffe334455 07 40 20 80 usb0
00000000000000000000000000000001 01 80 10 80 lo
fe80000000000000aabbccfffe112233 08 40 20 80 eth0
";
        assert_eq!(
            parse_if_inet6(sample, "usb0"),
            vec!["fe80:0000:0000:0000:0211:22ff:fe33:4455%usb0"]
        );
    }
}
