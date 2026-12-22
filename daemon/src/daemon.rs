//! Unix domain socket IPC server implementing `docs/PROTOCOL-IPC.md`.

use std::io;
#[cfg(unix)]
use std::os::unix::io::AsRawFd;
#[cfg(unix)]
use std::os::unix::net::{UnixListener, UnixStream};
#[cfg(unix)]
use std::sync::atomic::{AtomicBool, Ordering};
#[cfg(unix)]
use std::sync::{Arc, Mutex};
#[cfg(unix)]
use std::thread;
#[cfg(unix)]
use std::time::Duration;

#[cfg(unix)]
use crate::configfs;
#[cfg(unix)]
use crate::ipc::{self, msg, Frame};
#[cfg(unix)]
use crate::net;
#[cfg(unix)]
use crate::usbfs::{self, UsbfsIap2};

/// Tiny zero-dependency JSON field extractors for the simple flat IPC control payloads.
pub fn json_get_str(json: &str, key: &str) -> Option<String> {
    let needle = format!("\"{key}\"");
    let start = json.find(&needle)? + needle.len();
    let rest = json[start..].trim_start();
    let rest = rest.strip_prefix(':')?.trim_start();
    let rest = rest.strip_prefix('"')?;
    let mut out = String::new();
    let mut chars = rest.chars();
    while let Some(c) = chars.next() {
        match c {
            '\\' => {
                if let Some(esc) = chars.next() {
                    out.push(esc);
                }
            }
            '"' => return Some(out),
            _ => out.push(c),
        }
    }
    None
}

pub fn json_get_u64(json: &str, key: &str) -> Option<u64> {
    let needle = format!("\"{key}\"");
    let start = json.find(&needle)? + needle.len();
    let rest = json[start..].trim_start();
    let rest = rest.strip_prefix(':')?.trim_start();
    let digits: String = rest.chars().take_while(|c| c.is_ascii_digit()).collect();
    digits.parse().ok()
}

pub fn json_get_bool(json: &str, key: &str) -> Option<bool> {
    let needle = format!("\"{key}\"");
    let start = json.find(&needle)? + needle.len();
    let rest = json[start..].trim_start();
    let rest = rest.strip_prefix(':')?.trim_start();
    if rest.starts_with("true") {
        Some(true)
    } else if rest.starts_with("false") {
        Some(false)
    } else {
        None
    }
}

pub fn json_escape(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    for c in s.chars() {
        match c {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            c => out.push(c),
        }
    }
    out
}

pub fn format_state_event(
    state: &str,
    detail: &str,
    ncm_ifname: &str,
    car_ipv6: &str,
    iap2_ready: bool,
) -> String {
    format!(
        "{{\"state\":\"{}\",\"detail\":\"{}\",\"ncm_ifname\":\"{}\",\"car_ipv6\":\"{}\",\"iap2_ready\":{}}}",
        json_escape(state),
        json_escape(detail),
        json_escape(ncm_ifname),
        json_escape(car_ipv6),
        iap2_ready
    )
}

#[cfg(unix)]
struct SessionState {
    active: bool,
    observe_only: bool,
    stop: Arc<AtomicBool>,
    ncm_ifname: String,
    car_ipv6: String,
    iap2: Option<Arc<UsbfsIap2>>,
    prev_usb_config: String,
}

#[cfg(unix)]
impl Default for SessionState {
    fn default() -> Self {
        Self {
            active: false,
            observe_only: false,
            stop: Arc::new(AtomicBool::new(false)),
            ncm_ifname: String::new(),
            car_ipv6: String::new(),
            iap2: None,
            prev_usb_config: "adb".to_string(),
        }
    }
}

#[cfg(unix)]
fn send_state(client: &UnixStream, send_lock: &Mutex<()>, state: &str, detail: &str, sess: &SessionState) {
    let body = format_state_event(
        state,
        detail,
        &sess.ncm_ifname,
        &sess.car_ipv6,
        sess.iap2.is_some(),
    );
    let _g = send_lock.lock().unwrap();
    let _ = ipc::send_frame_with_fd(client.as_raw_fd(), &Frame::new(msg::STATE_EVENT, body), None);
}

#[cfg(unix)]
fn send_fd_reply(client: &UnixStream, send_lock: &Mutex<()>, status: u8, attach_fd: Option<i32>) {
    let _g = send_lock.lock().unwrap();
    let _ = ipc::send_frame_with_fd(
        client.as_raw_fd(),
        &Frame::new(msg::FD_REPLY, vec![status]),
        attach_fd,
    );
}

#[cfg(unix)]
fn spawn_session_workers(
    client: Arc<UnixStream>,
    send_lock: Arc<Mutex<()>>,
    session: Arc<Mutex<SessionState>>,
    stop: Arc<AtomicBool>,
    observe_only: bool,
) {
    // 1. Gadget EP0 event relay thread (best-effort if /dev/carplay_gadget exists).
    {
        let stop = Arc::clone(&stop);
        let send_lock = Arc::clone(&send_lock);
        let session = Arc::clone(&session);
        let client = Arc::clone(&client);
        thread::spawn(move || {
            let Ok(file) = std::fs::File::open("/dev/carplay_gadget") else {
                return;
            };
            let fd = file.as_raw_fd();
            let mut pending = String::new();
            let mut chunk = [0u8; 512];
            let mut switched_to_host = false;

            while !stop.load(Ordering::Relaxed) && !switched_to_host {
                let mut pfd = libc::pollfd {
                    fd,
                    events: libc::POLLIN,
                    revents: 0,
                };
                let pr = unsafe { libc::poll(&mut pfd, 1, 100) };
                if pr <= 0 {
                    continue;
                }
                let n = unsafe {
                    libc::read(fd, chunk.as_mut_ptr() as *mut libc::c_void, chunk.len())
                };
                if n <= 0 {
                    break;
                }
                pending.push_str(&String::from_utf8_lossy(&chunk[..n as usize]));
                while let Some(pos) = pending.find('\n') {
                    let line: String = pending.drain(..=pos).collect();
                    let line = line.trim_end_matches(&['\r', '\n'][..]);
                    if line.is_empty() {
                        continue;
                    }
                    {
                        let _g = send_lock.lock().unwrap();
                        if ipc::send_frame_with_fd(
                            client.as_raw_fd(),
                            &Frame::new(msg::EP0_VENDOR_EVENT, line.as_bytes()),
                            None,
                        )
                        .is_err()
                        {
                            return;
                        }
                    }
                    if !observe_only && line.contains("\"event\":\"role_switch_req\"") {
                        switched_to_host = true;
                        break;
                    }
                }
            }

            // CRITICAL: close /dev/carplay_gadget FD BEFORE rmmod / HOST->NONE.
            drop(file);

            if switched_to_host {
                // Let the car finish the EP0 0x51 status stage before pulling D+ down.
                thread::sleep(Duration::from_millis(200));
                let detail = match configfs::switch_role_host() {
                    Ok(node) => {
                        // Unload carplay_gadget right after entering HOST so a later
                        // HOST->NONE or cable yank cannot panic in dwc3_msm_notify_event.
                        thread::sleep(Duration::from_millis(150));
                        let unloaded = configfs::unload_gadget_module();
                        eprintln!("role=host via {node}; carplay_gadget unloaded={unloaded}");
                        format!("switched role=host via {node} (gadget unloaded={unloaded})")
                    }
                    Err(e) => format!("role switch failed: {e}"),
                };
                let sess = session.lock().unwrap();
                send_state(&client, &send_lock, "role_switching", &detail, &sess);
            }
        });
    }

    // 2. Host enumeration watcher (iAP2 usbfs + CDC NCM interface discovery).
    thread::spawn(move || {
        let mut iap2_started = false;
        while !stop.load(Ordering::Relaxed) {
            // Track CDC NCM network interface, policy route, and car peer fe80:: address
            let ifaces = net::list_usb_ifaces();
            if let Some(iface) = ifaces.first() {
                net::ensure_ipv6_policy_route(&iface.name);
                let peer_v6 = net::find_peer_ipv6(&iface.name).unwrap_or_default();
                let mut sess = session.lock().unwrap();
                if sess.ncm_ifname != iface.name || sess.car_ipv6 != peer_v6 {
                    sess.ncm_ifname = iface.name.clone();
                    sess.car_ipv6 = peer_v6;
                    let st = if sess.iap2.is_some() {
                        "connected"
                    } else {
                        "role_switching"
                    };
                    send_state(&client, &send_lock, st, "ncm interface updated", &sess);
                }
            }

            // Attach iAP2 bulk endpoints once the car enumerates
            if !iap2_started && !observe_only {
                let cands = usbfs::scan_usbfs();
                if let Some(cand) = cands.into_iter().find(|c| c.iap2.is_some()) {
                    match UsbfsIap2::open(&cand) {
                        Ok(dev) => {
                            let dev = Arc::new(dev);
                            {
                                let mut sess = session.lock().unwrap();
                                sess.iap2 = Some(Arc::clone(&dev));
                                send_state(
                                    &client,
                                    &send_lock,
                                    "connected",
                                    &format!("opened iAP2 on {}", cand.path),
                                    &sess,
                                );
                            }
                            iap2_started = true;
                            let stop_rx = Arc::clone(&stop);
                            let send_lock_rx = Arc::clone(&send_lock);
                            let client_rx = Arc::clone(&client);
                            thread::spawn(move || {
                                let mut buf = vec![0u8; 4096];
                                while !stop_rx.load(Ordering::Relaxed) {
                                    match dev.read_bulk(&mut buf, 500) {
                                        Ok(n) if n > 0 => {
                                            let preview: Vec<String> = buf[..n.min(32)]
                                                .iter()
                                                .map(|b| format!("{b:02x}"))
                                                .collect();
                                            eprintln!("iAP2 RX ({n}B): {}", preview.join(" "));
                                            let _g = send_lock_rx.lock().unwrap();
                                            if ipc::send_frame_with_fd(
                                                client_rx.as_raw_fd(),
                                                &Frame::new(msg::IAP2_RX, buf[..n].to_vec()),
                                                None,
                                            )
                                            .is_err()
                                            {
                                                break;
                                            }
                                        }
                                        Ok(_) => {}
                                        Err(e)
                                            if e.raw_os_error() == Some(libc::ETIMEDOUT)
                                                || e.kind() == io::ErrorKind::TimedOut => {}
                                        Err(e) => {
                                            eprintln!("iAP2 bulk IN error: {e}");
                                            break;
                                        }
                                    }
                                }
                            });
                        }
                        Err(e) => {
                            let sess = session.lock().unwrap();
                            send_state(
                                &client,
                                &send_lock,
                                "error",
                                &format!("open iAP2 failed: {e}"),
                                &sess,
                            );
                        }
                    }
                }
            }

            thread::sleep(Duration::from_millis(500));
        }
    });
}

#[cfg(unix)]
fn handle_client(stream: UnixStream) {
    let client = Arc::new(stream);
    let send_lock = Arc::new(Mutex::new(()));
    let session = Arc::new(Mutex::new(SessionState::default()));

    {
        let sess = session.lock().unwrap();
        send_state(&client, &send_lock, "idle", "client connected", &sess);
    }

    loop {
        let Ok(Some((frame, passed_fd))) = ipc::recv_frame_with_fd(client.as_raw_fd()) else {
            break;
        };

        match frame.msg_type {
            msg::PING => {
                let _g = send_lock.lock().unwrap();
                let _ = ipc::send_frame_with_fd(
                    client.as_raw_fd(),
                    &Frame::new(msg::PONG, frame.payload),
                    None,
                );
            }
            msg::START_SESSION => {
                let payload = String::from_utf8_lossy(&frame.payload);
                let observe_only = json_get_bool(&payload, "observe_only").unwrap_or(false);
                let prev = configfs::UsbSnapshot::capture().sys_usb_config;
                let stop = Arc::new(AtomicBool::new(false));
                {
                    let mut sess = session.lock().unwrap();
                    sess.stop.store(true, Ordering::Relaxed);
                    sess.active = true;
                    sess.observe_only = observe_only;
                    sess.stop = Arc::clone(&stop);
                    sess.prev_usb_config = if prev.is_empty() || prev == "none" {
                        "adb".to_string()
                    } else {
                        prev
                    };
                    send_state(
                        &client,
                        &send_lock,
                        "spoofing",
                        if observe_only {
                            "session started (observe_only=true)"
                        } else {
                            "session started"
                        },
                        &sess,
                    );
                }
                spawn_session_workers(
                    Arc::clone(&client),
                    Arc::clone(&send_lock),
                    Arc::clone(&session),
                    stop,
                    observe_only,
                );
            }
            msg::STOP_SESSION => {
                let prev = {
                    let mut sess = session.lock().unwrap();
                    sess.stop.store(true, Ordering::Relaxed);
                    sess.active = false;
                    sess.iap2 = None;
                    sess.ncm_ifname.clear();
                    sess.car_ipv6.clear();
                    sess.prev_usb_config.clone()
                };
                let _ = configfs::restore_default_usb(&prev, configfs::DEFAULT_UDC);
                let sess = session.lock().unwrap();
                send_state(&client, &send_lock, "idle", "session stopped", &sess);
            }
            msg::IAP2_TX => {
                let dev = session.lock().unwrap().iap2.clone();
                if let Some(dev) = dev {
                    let preview: Vec<String> = frame.payload[..frame.payload.len().min(32)]
                        .iter()
                        .map(|b| format!("{b:02x}"))
                        .collect();
                    eprintln!("iAP2 TX ({}B): {}", frame.payload.len(), preview.join(" "));
                    if let Err(e) = dev.write_bulk(&frame.payload, 1000) {
                        let sess = session.lock().unwrap();
                        send_state(
                            &client,
                            &send_lock,
                            "error",
                            &format!("iAP2 bulk OUT failed: {e}"),
                            &sess,
                        );
                    }
                } else {
                    let sess = session.lock().unwrap();
                    send_state(
                        &client,
                        &send_lock,
                        "error",
                        "IAP2_TX dropped: iAP2 interface not ready",
                        &sess,
                    );
                }
            }
            msg::OPEN_TCP_FD => {
                let payload = String::from_utf8_lossy(&frame.payload);
                let host = json_get_str(&payload, "host").unwrap_or_default();
                let port = json_get_u64(&payload, "port").unwrap_or(0) as u16;
                let timeout_ms = json_get_u64(&payload, "timeout_ms").unwrap_or(5000) as u32;
                let ifname = session.lock().unwrap().ncm_ifname.clone();
                match net::open_tcp_bound(&host, port, &ifname, timeout_ms) {
                    Ok(fd) => {
                        send_fd_reply(&client, &send_lock, 0, Some(fd));
                        unsafe { libc::close(fd) };
                    }
                    Err(e) => {
                        let code = e.raw_os_error().unwrap_or(1).clamp(1, 255) as u8;
                        send_fd_reply(&client, &send_lock, code, None);
                    }
                }
            }
            msg::OPEN_UDP_FD => {
                let payload = String::from_utf8_lossy(&frame.payload);
                let host = json_get_str(&payload, "host").unwrap_or_default();
                let port = json_get_u64(&payload, "port").unwrap_or(0) as u16;
                let ifname = session.lock().unwrap().ncm_ifname.clone();
                match net::open_udp_bound(&host, port, &ifname) {
                    Ok(fd) => {
                        send_fd_reply(&client, &send_lock, 0, Some(fd));
                        unsafe { libc::close(fd) };
                    }
                    Err(e) => {
                        let code = e.raw_os_error().unwrap_or(1).clamp(1, 255) as u8;
                        send_fd_reply(&client, &send_lock, code, None);
                    }
                }
            }
            msg::BIND_TIMING_FD => {
                let ifname = session.lock().unwrap().ncm_ifname.clone();
                if let Some(fd) = passed_fd {
                    let res = if ifname.is_empty() {
                        Err(io::Error::new(
                            io::ErrorKind::NotConnected,
                            "no active NCM interface",
                        ))
                    } else {
                        net::bind_socket_to_device(fd, &ifname)
                    };
                    unsafe { libc::close(fd) };
                    match res {
                        Ok(()) => send_fd_reply(&client, &send_lock, 0, None),
                        Err(e) => {
                            let code = e.raw_os_error().unwrap_or(1).clamp(1, 255) as u8;
                            send_fd_reply(&client, &send_lock, code, None);
                        }
                    }
                } else {
                    send_fd_reply(&client, &send_lock, libc::EINVAL as u8, None);
                }
            }
            _ => {}
        }

        if let Some(fd) = passed_fd {
            if frame.msg_type != msg::BIND_TIMING_FD {
                unsafe { libc::close(fd) };
            }
        }
    }

    let mut sess = session.lock().unwrap();
    sess.stop.store(true, Ordering::Relaxed);
    sess.active = false;
    sess.iap2 = None;
}

#[cfg(unix)]
pub fn run_server(socket_path: &str) -> io::Result<()> {
    let _ = std::fs::remove_file(socket_path);
    let listener = UnixListener::bind(socket_path)?;
    // Allow hypercar-wired app process to connect during bring-up.
    let c_path = std::ffi::CString::new(socket_path)
        .map_err(|_| io::Error::new(io::ErrorKind::InvalidInput, "invalid socket path"))?;
    unsafe {
        libc::chmod(c_path.as_ptr(), 0o666);
    }
    eprintln!("carplay-usbd IPC server listening on {socket_path}");

    for incoming in listener.incoming() {
        match incoming {
            Ok(stream) => {
                thread::spawn(move || handle_client(stream));
            }
            Err(e) => eprintln!("accept error: {e}"),
        }
    }
    Ok(())
}

#[cfg(not(unix))]
pub fn run_server(socket_path: &str) -> io::Result<()> {
    Err(io::Error::new(
        io::ErrorKind::Unsupported,
        format!("Unix domain socket IPC server ({socket_path}) only supported on Linux/Android"),
    ))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_ipc_json_payloads() {
        assert_eq!(
            json_get_bool(r#"{"observe_only":true}"#, "observe_only"),
            Some(true)
        );
        assert_eq!(
            json_get_str(r#"{"host":"fe80::1%usb0","port":7000}"#, "host").as_deref(),
            Some("fe80::1%usb0")
        );
        assert_eq!(
            json_get_u64(r#"{"host":"fe80::1%usb0","port":7000,"timeout_ms":5000}"#, "port"),
            Some(7000)
        );
        assert_eq!(
            json_get_u64(r#"{"host":"fe80::1%usb0","port":7000,"timeout_ms":5000}"#, "timeout_ms"),
            Some(5000)
        );
    }

    #[test]
    fn formats_state_event_json() {
        let ev = format_state_event("connected", "ok \"iap2\"", "usb0", "fe80::1%usb0", true);
        assert_eq!(
            ev,
            r#"{"state":"connected","detail":"ok \"iap2\"","ncm_ifname":"usb0","car_ipv6":"fe80::1%usb0","iap2_ready":true}"#
        );
    }
}
