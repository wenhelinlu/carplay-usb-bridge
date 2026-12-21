//! `carplay-usbd` — Root bridge daemon for wired CarPlay bring-up.
//!
//! Subcommands:
//!   probe          Show current USB gadget/role/Type-C state, usbfs candidates, and NCM ifaces
//!   watch-gadget   Read EP0 JSON events from /dev/carplay_gadget (optionally auto-switch on 0x51)
//!   role-host      Switch DWC3 role to host without altering power_role
//!   iap2-detect    Send M3 iAP2 detect marker (FF 55 02 00 EE 10) over usbfs and print reply hex
//!   restore        Restore default USB role + ConfigFS g1 + sys.usb.config=adb
//!   daemon         Run Unix domain socket IPC server (`docs/PROTOCOL-IPC.md`)

mod configfs;
mod daemon;
mod ipc;
mod net;
mod usbfs;

use std::env;
use std::io::{BufRead, BufReader};

fn print_usage() {
    eprintln!(
        "carplay-usbd v{}\n\
         Usage:\n\
           carplay-usbd probe\n\
           carplay-usbd watch-gadget [--auto-switch]\n\
           carplay-usbd role-host\n\
           carplay-usbd iap2-detect\n\
           carplay-usbd restore [config] [udc]\n\
           carplay-usbd daemon [socket_path]",
        env!("CARGO_PKG_VERSION")
    );
}

fn cmd_probe() {
    let snap = configfs::UsbSnapshot::capture();
    println!("=== USB Snapshot ===");
    println!("sys.usb.config = {}", snap.sys_usb_config);
    println!("g1/UDC         = {}", snap.g1_udc);
    println!("ssusb role     = {}", snap.ssusb_role);
    println!("ssusb mode     = {}", snap.ssusb_mode);
    println!("data_role      = {}", snap.data_role);
    println!("power_role     = {}", snap.power_role);

    println!("=== usbfs CarPlay Candidates ===");
    let cands = usbfs::scan_usbfs();
    if cands.is_empty() {
        println!("(none)");
    } else {
        for c in cands {
            println!(
                "{} {:04x}:{:04x} iap2={} ncm={}",
                c.path,
                c.vid,
                c.pid,
                c.iap2.is_some(),
                c.has_ncm
            );
            if let Some(i) = c.iap2 {
                println!(
                    "  iap2 intf={} int_in={:?} bulk_in={:?} bulk_out={:?}",
                    i.number,
                    i.interrupt_in(),
                    i.bulk_in(),
                    i.bulk_out()
                );
            }
        }
    }

    println!("=== USB Network Interfaces ===");
    let ifaces = net::list_usb_ifaces();
    if ifaces.is_empty() {
        println!("(none)");
    } else {
        for iface in ifaces {
            println!(
                "{} state={} v6={:?}",
                iface.name, iface.operstate, iface.ipv6_link_local
            );
        }
    }
}

fn cmd_watch_gadget(auto_switch: bool) -> std::io::Result<()> {
    let path = "/dev/carplay_gadget";
    let file = std::fs::File::open(path)?;
    let reader = BufReader::new(file);
    eprintln!("watching {path} (auto_switch={auto_switch})...");
    for line in reader.lines() {
        let line = line?;
        println!("{line}");
        if auto_switch && line.contains("\"event\":\"role_switch_req\"") {
            eprintln!("detected EP0 0x51 role_switch_req -> switching DWC3 role to host");
            match configfs::switch_role_host() {
                Ok(node) => eprintln!("role switch written via {node}"),
                Err(e) => eprintln!("role switch failed: {e}"),
            }
        }
    }
    Ok(())
}

fn cmd_iap2_detect() -> std::io::Result<()> {
    let cand = usbfs::scan_usbfs()
        .into_iter()
        .find(|c| c.iap2.is_some())
        .ok_or_else(|| {
            std::io::Error::new(
                std::io::ErrorKind::NotFound,
                "no USB device exposing iAP2 (0xFF/0xF0/0x00) found",
            )
        })?;
    eprintln!(
        "opening {} ({:04x}:{:04x})...",
        cand.path, cand.vid, cand.pid
    );
    let dev = usbfs::UsbfsIap2::open(&cand)?;
    let written = dev.write_bulk(&usbfs::IAP2_DETECT_MARKER, 2000)?;
    println!(
        "TX ({written}B): {}",
        usbfs::format_hex(&usbfs::IAP2_DETECT_MARKER)
    );
    let mut buf = [0u8; 512];
    let n = dev.read_bulk(&mut buf, 3000)?;
    println!("RX ({n}B): {}", usbfs::format_hex(&buf[..n]));
    Ok(())
}

fn main() {
    let args: Vec<String> = env::args().collect();
    let Some(cmd) = args.get(1).map(String::as_str) else {
        print_usage();
        return;
    };

    let result = match cmd {
        "probe" => {
            cmd_probe();
            Ok(())
        }
        "watch-gadget" => {
            let auto_switch = args.iter().any(|a| a == "--auto-switch");
            cmd_watch_gadget(auto_switch)
        }
        "role-host" => match configfs::switch_role_host() {
            Ok(node) => {
                println!("switched to host via {node}");
                Ok(())
            }
            Err(e) => Err(e),
        },
        "iap2-detect" => cmd_iap2_detect(),
        "restore" => {
            let cfg = args.get(2).map(String::as_str).unwrap_or("adb");
            let udc = args
                .get(3)
                .map(String::as_str)
                .unwrap_or(configfs::DEFAULT_UDC);
            configfs::restore_default_usb(cfg, udc)
        }
        "daemon" => {
            let sock = args
                .get(2)
                .map(String::as_str)
                .unwrap_or("/dev/socket/carplay_usb.sock");
            daemon::run_server(sock)
        }
        "-h" | "--help" | "help" => {
            print_usage();
            Ok(())
        }
        _ => {
            eprintln!("unknown command: {cmd}");
            print_usage();
            std::process::exit(2);
        }
    };

    if let Err(err) = result {
        eprintln!("ERROR: {err}");
        std::process::exit(1);
    }
}
