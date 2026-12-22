//! ConfigFS gadget snapshot/unbind/restore & DWC3 role-switch helpers.
//! Tuned for Qualcomm SM8850 (`myron` / `a600000.dwc3`).

use std::fs;
use std::io;
use std::path::Path;

pub const DEFAULT_UDC: &str = "a600000.dwc3";
pub const GADGET_G1_UDC: &str = "/config/usb_gadget/g1/UDC";
pub const SSUSB_ROLE_PATH: &str = "/sys/class/usb_role/a600000.ssusb-role-switch/role";
pub const SSUSB_MODE_PATH: &str = "/sys/devices/platform/soc/a600000.ssusb/mode";
pub const TYPEC_DATA_ROLE_PATH: &str = "/sys/class/typec/port0/data_role";
pub const TYPEC_POWER_ROLE_PATH: &str = "/sys/class/typec/port0/power_role";

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct UsbSnapshot {
    pub sys_usb_config: String,
    pub g1_udc: String,
    pub ssusb_role: String,
    pub ssusb_mode: String,
    pub data_role: String,
    pub power_role: String,
}

impl UsbSnapshot {
    pub fn capture() -> Self {
        Self {
            sys_usb_config: getprop("sys.usb.config").unwrap_or_default(),
            g1_udc: read_trimmed(GADGET_G1_UDC).unwrap_or_default(),
            ssusb_role: read_trimmed(SSUSB_ROLE_PATH).unwrap_or_default(),
            ssusb_mode: read_trimmed(SSUSB_MODE_PATH).unwrap_or_default(),
            data_role: read_trimmed(TYPEC_DATA_ROLE_PATH).unwrap_or_default(),
            power_role: read_trimmed(TYPEC_POWER_ROLE_PATH).unwrap_or_default(),
        }
    }
}

pub fn read_trimmed(path: impl AsRef<Path>) -> io::Result<String> {
    Ok(fs::read_to_string(path)?.trim().to_string())
}

pub fn write_node(path: impl AsRef<Path>, value: &str) -> io::Result<()> {
    fs::write(path, value)
}

#[cfg(any(target_os = "linux", target_os = "android"))]
fn getprop(key: &str) -> Option<String> {
    let out = std::process::Command::new("getprop").arg(key).output().ok()?;
    if !out.status.success() {
        return None;
    }
    Some(String::from_utf8_lossy(&out.stdout).trim().to_string())
}

#[cfg(not(any(target_os = "linux", target_os = "android")))]
fn getprop(_key: &str) -> Option<String> {
    None
}

#[cfg(any(target_os = "linux", target_os = "android"))]
pub fn setprop(key: &str, val: &str) -> io::Result<()> {
    let status = std::process::Command::new("setprop").args([key, val]).status()?;
    if !status.success() {
        return Err(io::Error::new(
            io::ErrorKind::Other,
            format!("setprop {key} {val} exited with {status}"),
        ));
    }
    Ok(())
}

#[cfg(not(any(target_os = "linux", target_os = "android")))]
pub fn setprop(key: &str, val: &str) -> io::Result<()> {
    Err(io::Error::new(
        io::ErrorKind::Unsupported,
        format!("setprop {key}={val} only supported on Android"),
    ))
}

/// Detaches Android's default ConfigFS gadget (`g1`) so `carplay_gadget.ko` can bind `a600000.dwc3`.
pub fn unbind_default_gadget() -> io::Result<()> {
    let _ = setprop("sys.usb.config", "none");
    if Path::new(GADGET_G1_UDC).exists() {
        // On myron/Android 17 configfs, writing "none" reliably unbinds ("" is a no-op).
        write_node(GADGET_G1_UDC, "none")?;
    }
    Ok(())
}

/// Switches the DWC3 data role WITHOUT touching `power_role` (keep VBUS sink when car supplies 5V).
pub fn switch_role_host() -> io::Result<&'static str> {
    if Path::new(SSUSB_ROLE_PATH).exists() {
        write_node(SSUSB_ROLE_PATH, "host")?;
        return Ok(SSUSB_ROLE_PATH);
    }
    if Path::new(SSUSB_MODE_PATH).exists() {
        write_node(SSUSB_MODE_PATH, "host")?;
        return Ok(SSUSB_MODE_PATH);
    }
    Err(io::Error::new(
        io::ErrorKind::NotFound,
        "no writable DWC3 role/mode sysfs node found",
    ))
}

/// Unloads `carplay_gadget.ko` if present so `dwc3_msm`'s `entry_dwc3_gadget_pullup`
/// kretprobe cannot dereference a stale state pointer during `HOST -> NONE` transitions.
/// Returns `true` when `/sys/module/carplay_gadget` is absent after cleanup.
pub fn unload_gadget_module() -> bool {
    if !Path::new("/sys/module/carplay_gadget").exists() {
        return true;
    }
    for _ in 0..15 {
        let _ = std::process::Command::new("rmmod")
            .arg("carplay_gadget")
            .status();
        if !Path::new("/sys/module/carplay_gadget").exists() {
            return true;
        }
        std::thread::sleep(std::time::Duration::from_millis(100));
    }
    !Path::new("/sys/module/carplay_gadget").exists()
}

/// Restores USB role and Android's default USB config (e.g. `adb`).
/// Refuses to write `role=none` if `carplay_gadget` is still loaded, preventing a
/// `dwc3_msm_notify_event+0x7dc` NULL dereference panic.
pub fn restore_default_usb(prev_config: &str, udc: &str) -> io::Result<()> {
    if !unload_gadget_module() {
        return Err(io::Error::new(
            io::ErrorKind::WouldBlock,
            "refusing role=none while carplay_gadget is still loaded",
        ));
    }
    if Path::new(SSUSB_ROLE_PATH).exists() {
        let _ = write_node(SSUSB_ROLE_PATH, "none");
    }
    if Path::new(SSUSB_MODE_PATH).exists() {
        let _ = write_node(SSUSB_MODE_PATH, "none");
    }
    std::thread::sleep(std::time::Duration::from_millis(1000));
    if Path::new(GADGET_G1_UDC).exists() && !udc.is_empty() {
        let _ = write_node(GADGET_G1_UDC, udc);
    }
    let cfg = if prev_config.is_empty() || prev_config == "none" {
        "adb"
    } else {
        prev_config
    };
    setprop("sys.usb.config", cfg)
}
