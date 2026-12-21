//! IPC framing protocol shared between `carplay-usbd` and `hypercar-wired`.
//! Wire format: `type: u8 | len: u32 LE | payload: [u8; len]`.

use std::io::{self, Read, Write};

pub const MAX_PAYLOAD_LEN: usize = 65_536;

pub mod msg {
    // Bridge -> Client
    pub const STATE_EVENT: u8 = 0x01;
    pub const IAP2_RX: u8 = 0x02;
    pub const EP0_VENDOR_EVENT: u8 = 0x03;
    pub const FD_REPLY: u8 = 0x11;
    pub const PONG: u8 = 0x7F;

    // Client -> Bridge
    pub const START_SESSION: u8 = 0x80;
    pub const STOP_SESSION: u8 = 0x81;
    pub const IAP2_TX: u8 = 0x82;
    pub const OPEN_TCP_FD: u8 = 0x90;
    pub const OPEN_UDP_FD: u8 = 0x91;
    pub const BIND_TIMING_FD: u8 = 0x92;
    pub const PING: u8 = 0xFE;
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Frame {
    pub msg_type: u8,
    pub payload: Vec<u8>,
}

impl Frame {
    pub fn new(msg_type: u8, payload: impl Into<Vec<u8>>) -> Self {
        Self {
            msg_type,
            payload: payload.into(),
        }
    }

    pub fn encode(&self) -> io::Result<Vec<u8>> {
        if self.payload.len() > MAX_PAYLOAD_LEN {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                "IPC payload exceeds MAX_PAYLOAD_LEN",
            ));
        }
        let mut out = Vec::with_capacity(5 + self.payload.len());
        out.push(self.msg_type);
        out.extend_from_slice(&(self.payload.len() as u32).to_le_bytes());
        out.extend_from_slice(&self.payload);
        Ok(out)
    }

    pub fn write_to<W: Write>(&self, writer: &mut W) -> io::Result<()> {
        let bytes = self.encode()?;
        writer.write_all(&bytes)
    }

    pub fn read_from<R: Read>(reader: &mut R) -> io::Result<Self> {
        let mut hdr = [0u8; 5];
        reader.read_exact(&mut hdr)?;
        let msg_type = hdr[0];
        let len = u32::from_le_bytes([hdr[1], hdr[2], hdr[3], hdr[4]]) as usize;
        if len > MAX_PAYLOAD_LEN {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                format!("IPC payload too large: {len}"),
            ));
        }
        let mut payload = vec![0u8; len];
        if len > 0 {
            reader.read_exact(&mut payload)?;
        }
        Ok(Self { msg_type, payload })
    }
}

/// Sends a single frame header+payload alongside an optional Unix FD via `SCM_RIGHTS`.
#[cfg(unix)]
pub fn send_frame_with_fd(sock_fd: i32, frame: &Frame, attach_fd: Option<i32>) -> io::Result<()> {
    use std::mem;
    use std::ptr;

    let bytes = frame.encode()?;
    let iov = libc::iovec {
        iov_base: bytes.as_ptr() as *mut libc::c_void,
        iov_len: bytes.len(),
    };

    let mut msg: libc::msghdr = unsafe { mem::zeroed() };
    msg.msg_iov = &iov as *const libc::iovec as *mut libc::iovec;
    msg.msg_iovlen = 1;

    let cmsg_space = unsafe { libc::CMSG_SPACE(mem::size_of::<libc::c_int>() as u32) } as usize;
    let mut cmsg_buf = vec![0u8; cmsg_space];

    if let Some(fd) = attach_fd {
        msg.msg_control = cmsg_buf.as_mut_ptr() as *mut libc::c_void;
        msg.msg_controllen = cmsg_space as _;
        unsafe {
            let cmsg = libc::CMSG_FIRSTHDR(&msg);
            (*cmsg).cmsg_level = libc::SOL_SOCKET;
            (*cmsg).cmsg_type = libc::SCM_RIGHTS;
            (*cmsg).cmsg_len = libc::CMSG_LEN(mem::size_of::<libc::c_int>() as u32) as _;
            ptr::copy_nonoverlapping(
                &fd as *const libc::c_int as *const u8,
                libc::CMSG_DATA(cmsg),
                mem::size_of::<libc::c_int>(),
            );
        }
    }

    let n = unsafe { libc::sendmsg(sock_fd, &msg, 0) };
    if n < 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Cursor;

    #[test]
    fn round_trip_frame() {
        let f = Frame::new(msg::IAP2_TX, vec![0xFF, 0x55, 0x02, 0x00, 0xEE, 0x10]);
        let encoded = f.encode().unwrap();
        assert_eq!(encoded.len(), 5 + 6);
        let decoded = Frame::read_from(&mut Cursor::new(encoded)).unwrap();
        assert_eq!(decoded, f);
    }

    #[test]
    fn rejects_oversized_frame() {
        let mut hdr = vec![msg::PING];
        hdr.extend_from_slice(&((MAX_PAYLOAD_LEN + 1) as u32).to_le_bytes());
        assert!(Frame::read_from(&mut Cursor::new(hdr)).is_err());
    }
}
