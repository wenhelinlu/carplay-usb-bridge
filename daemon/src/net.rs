//! CDC NCM network interface discovery and `SO_BINDTODEVICE` socket helpers.

use std::io;
use std::net::IpAddr;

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

/// Splits an IP literal with optional `%scope` suffix (e.g. `fe80::1%usb0`).
pub fn split_scoped_host(raw: &str) -> io::Result<(IpAddr, Option<String>)> {
    let (ip_str, scope) = match raw.split_once('%') {
        Some((h, s)) => (h, Some(s.to_string())),
        None => (raw, None),
    };
    let ip: IpAddr = ip_str.parse().map_err(|_| {
        io::Error::new(
            io::ErrorKind::InvalidInput,
            format!("invalid IP address: {raw}"),
        )
    })?;
    Ok((ip, scope))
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

#[cfg(any(target_os = "linux", target_os = "android"))]
fn iface_index(ifname: &str) -> io::Result<u32> {
    let c_name = std::ffi::CString::new(ifname)
        .map_err(|_| io::Error::new(io::ErrorKind::InvalidInput, "invalid ifname"))?;
    let idx = unsafe { libc::if_nametoindex(c_name.as_ptr()) };
    if idx == 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(idx)
}

#[cfg(any(target_os = "linux", target_os = "android"))]
fn build_sockaddr(
    ip: IpAddr,
    port: u16,
    scope_ifname: Option<&str>,
) -> io::Result<(libc::sockaddr_storage, libc::socklen_t, i32)> {
    use std::mem;
    let mut storage: libc::sockaddr_storage = unsafe { mem::zeroed() };
    match ip {
        IpAddr::V6(v6) => {
            let scope_id = match scope_ifname {
                Some(name) if !name.is_empty() => iface_index(name)?,
                _ => 0,
            };
            let sa = libc::sockaddr_in6 {
                sin6_family: libc::AF_INET6 as _,
                sin6_port: port.to_be(),
                sin6_flowinfo: 0,
                sin6_addr: libc::in6_addr {
                    s6_addr: v6.octets(),
                },
                sin6_scope_id: scope_id,
            };
            unsafe {
                std::ptr::write(&mut storage as *mut _ as *mut libc::sockaddr_in6, sa);
            }
            Ok((
                storage,
                mem::size_of::<libc::sockaddr_in6>() as libc::socklen_t,
                libc::AF_INET6,
            ))
        }
        IpAddr::V4(v4) => {
            let sa = libc::sockaddr_in {
                sin_family: libc::AF_INET as _,
                sin_port: port.to_be(),
                sin_addr: libc::in_addr {
                    s_addr: u32::from_ne_bytes(v4.octets()),
                },
                sin_zero: [0; 8],
            };
            unsafe {
                std::ptr::write(&mut storage as *mut _ as *mut libc::sockaddr_in, sa);
            }
            Ok((
                storage,
                mem::size_of::<libc::sockaddr_in>() as libc::socklen_t,
                libc::AF_INET,
            ))
        }
    }
}

/// Opens a connected TCP FD bound to `ifname` via `SO_BINDTODEVICE` with a connect timeout.
#[cfg(any(target_os = "linux", target_os = "android"))]
pub fn open_tcp_bound(host: &str, port: u16, ifname: &str, timeout_ms: u32) -> io::Result<i32> {
    let (ip, scope) = split_scoped_host(host)?;
    let bind_if = if !ifname.is_empty() {
        ifname
    } else {
        scope.as_deref().unwrap_or("")
    };
    let (addr, addrlen, family) = build_sockaddr(ip, port, if bind_if.is_empty() { None } else { Some(bind_if) })?;

    let fd = unsafe {
        libc::socket(
            family,
            libc::SOCK_STREAM | libc::SOCK_NONBLOCK | libc::SOCK_CLOEXEC,
            0,
        )
    };
    if fd < 0 {
        return Err(io::Error::last_os_error());
    }

    if !bind_if.is_empty() {
        if let Err(e) = bind_socket_to_device(fd, bind_if) {
            unsafe { libc::close(fd) };
            return Err(e);
        }
    }

    let rc = unsafe { libc::connect(fd, &addr as *const _ as *const libc::sockaddr, addrlen) };
    if rc < 0 {
        let err = io::Error::last_os_error();
        if err.raw_os_error() != Some(libc::EINPROGRESS) {
            unsafe { libc::close(fd) };
            return Err(err);
        }
        let mut pfd = libc::pollfd {
            fd,
            events: libc::POLLOUT,
            revents: 0,
        };
        let pr = unsafe { libc::poll(&mut pfd, 1, timeout_ms.min(i32::MAX as u32) as i32) };
        if pr == 0 {
            unsafe { libc::close(fd) };
            return Err(io::Error::new(io::ErrorKind::TimedOut, "TCP connect timeout"));
        }
        if pr < 0 {
            let e = io::Error::last_os_error();
            unsafe { libc::close(fd) };
            return Err(e);
        }
        let mut so_err: libc::c_int = 0;
        let mut len = std::mem::size_of::<libc::c_int>() as libc::socklen_t;
        let gr = unsafe {
            libc::getsockopt(
                fd,
                libc::SOL_SOCKET,
                libc::SO_ERROR,
                &mut so_err as *mut _ as *mut libc::c_void,
                &mut len,
            )
        };
        if gr < 0 {
            let e = io::Error::last_os_error();
            unsafe { libc::close(fd) };
            return Err(e);
        }
        if so_err != 0 {
            unsafe { libc::close(fd) };
            return Err(io::Error::from_raw_os_error(so_err));
        }
    }

    // Switch back to blocking mode for callers expecting standard socket behavior.
    let flags = unsafe { libc::fcntl(fd, libc::F_GETFL) };
    if flags >= 0 {
        unsafe { libc::fcntl(fd, libc::F_SETFL, flags & !libc::O_NONBLOCK) };
    }
    Ok(fd)
}

#[cfg(not(any(target_os = "linux", target_os = "android")))]
pub fn open_tcp_bound(_host: &str, _port: u16, _ifname: &str, _timeout_ms: u32) -> io::Result<i32> {
    Err(io::Error::new(
        io::ErrorKind::Unsupported,
        "open_tcp_bound only supported on Linux/Android",
    ))
}

/// Opens a UDP FD bound to `ifname` via `SO_BINDTODEVICE`.
/// When `port == 0`, binds an ephemeral local port on the target family; otherwise connects to `host:port`.
#[cfg(any(target_os = "linux", target_os = "android"))]
pub fn open_udp_bound(host: &str, port: u16, ifname: &str) -> io::Result<i32> {
    let (ip, scope) = split_scoped_host(host)?;
    let bind_if = if !ifname.is_empty() {
        ifname
    } else {
        scope.as_deref().unwrap_or("")
    };
    let family = match ip {
        IpAddr::V6(_) => libc::AF_INET6,
        IpAddr::V4(_) => libc::AF_INET,
    };

    let fd = unsafe { libc::socket(family, libc::SOCK_DGRAM | libc::SOCK_CLOEXEC, 0) };
    if fd < 0 {
        return Err(io::Error::last_os_error());
    }

    if !bind_if.is_empty() {
        if let Err(e) = bind_socket_to_device(fd, bind_if) {
            unsafe { libc::close(fd) };
            return Err(e);
        }
    }

    let (addr, addrlen, _) = if port == 0 {
        let any_ip = match ip {
            IpAddr::V6(_) => IpAddr::V6(std::net::Ipv6Addr::UNSPECIFIED),
            IpAddr::V4(_) => IpAddr::V4(std::net::Ipv4Addr::UNSPECIFIED),
        };
        build_sockaddr(any_ip, 0, None)?
    } else {
        build_sockaddr(ip, port, if bind_if.is_empty() { None } else { Some(bind_if) })?
    };

    let rc = if port == 0 {
        unsafe { libc::bind(fd, &addr as *const _ as *const libc::sockaddr, addrlen) }
    } else {
        unsafe { libc::connect(fd, &addr as *const _ as *const libc::sockaddr, addrlen) }
    };
    if rc < 0 {
        let e = io::Error::last_os_error();
        unsafe { libc::close(fd) };
        return Err(e);
    }
    Ok(fd)
}

#[cfg(not(any(target_os = "linux", target_os = "android")))]
pub fn open_udp_bound(_host: &str, _port: u16, _ifname: &str) -> io::Result<i32> {
    Err(io::Error::new(
        io::ErrorKind::Unsupported,
        "open_udp_bound only supported on Linux/Android",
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

    #[test]
    fn splits_scoped_ipv6_host() {
        let (ip, scope) = split_scoped_host("fe80::1%usb0").unwrap();
        assert!(ip.is_ipv6());
        assert_eq!(scope.as_deref(), Some("usb0"));
    }
}
