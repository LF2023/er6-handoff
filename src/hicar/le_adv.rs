//! Raw-HCI legacy LE advertising fallback.
//!
//! BlueZ 5.66 implements `LEAdvertisingManager1` through the kernel mgmt
//! "Add Advertising"/"Read Advertising Features" commands (Linux >= 4.12).
//! The ER6 kernel is 4.4, so `bluetoothd` never registers the
//! `LEAdvertisingManager1` D-Bus interface and HelloCar's `RegisterAdvertisement`
//! fails. This module drives the controller directly with the legacy
//! `HCI_LE_Set_Advertising_*` commands through a raw HCI socket.
//!
//! Wire format (Linux 4.4 `net/bluetooth/hci_sock.c`, BlueZ 5.66 `lib/hci.c`):
//! - Every packet written to an `HCI_CHANNEL_RAW` socket starts with a packet
//!   type byte: `0x01` (`HCI_COMMAND_PKT`) followed by the 3-byte command header
//!   (`opcode` LE16, `plen` u8) and the parameters (`hci_send_cmd`).
//! - Event packets read from the socket start with `0x04` (`HCI_EVENT_PKT`),
//!   then the event header (`evt`, `plen`) and parameters (`hci_send_req`).
//! - A socket filter (`SOL_HCI`/`HCI_FILTER`) is installed so only Command
//!   Complete (0x0e) and Command Status (0x0f) events are delivered.
//! - Command Complete:  `[04 0e plen][ncmd][opcode le16][status ...]` → status is
//!   the first return parameter (buf[6]).
//! - Command Status:    `[04 0f 04][status][ncmd][opcode le16]` → opcode is at
//!   buf[5..7] (NOT buf[4..6]); status 0 means "accepted, Command Complete
//!   follows" (BlueZ keeps waiting in that case), non-zero fails immediately.
//!
//! The advertising payload mirrors BlueZ `bt_ad_generate()` output for
//! HelloCar's advertisement (Type "peripheral", Discoverable true):
//!   Service Data 16-bit UUID 0xFDEE + beacon payload
//!   Complete Local Name "HelloCar"
//!   Flags 0x06 (LE General Discoverable + BR/EDR Not Supported)
#![cfg(unix)]

use super::Result;
use std::io;
use std::mem;
use std::time::{Duration, Instant};

const AF_BLUETOOTH: i32 = 31;
const BTPROTO_HCI: i32 = 1;
const HCI_CHANNEL_RAW: u16 = 0;
const SOL_HCI: i32 = 274;
const HCI_FILTER: i32 = 2;
const HCI_COMMAND_PKT: u8 = 0x01;
const HCI_EVENT_PKT: u8 = 0x04;
const EVT_CMD_COMPLETE: u8 = 0x0e;
const EVT_CMD_STATUS: u8 = 0x0f;
const OGF_LE: u16 = 0x08;
const ADV_INTERVAL: u16 = 0x00a0; // 100 ms
const MAX_ADV_DATA: usize = 31;
/// Per-command budget for the advertising commands the radio worker issues during
/// pause/resume (and the initial fallback activation). The owner waits at most 2 s
/// for an advertising IPC reply; a start sequence is three commands, so
/// 3 x 500 ms plus overhead stays inside that wait and a healthy controller never
/// produces an owner-side IPC timeout (P1-4 timeout boundary).
pub const ADV_COMMAND_TIMEOUT: Duration = Duration::from_millis(500);
/// Overall budget for one start sequence (parameters + data + enable).
pub const ADV_START_BUDGET: Duration = Duration::from_millis(1500);

/// OCF values for the three legacy LE advertising commands.
pub const OCF_SET_ADV_PARAMS: u16 = 0x0006;
pub const OCF_SET_ADV_DATA: u16 = 0x0008;
pub const OCF_SET_ADV_ENABLE: u16 = 0x000a;

#[repr(C)]
struct SockaddrHci {
    hci_family: u16,
    hci_dev: u16,
    hci_channel: u16,
}

/// `struct hci_filter` from `include/net/bluetooth/hci_sock.h`.
#[repr(C)]
#[derive(Clone, Copy)]
struct HciFilter {
    type_mask: u32,
    event_mask: [u32; 2],
    opcode: u16,
}

/// Outcome of parsing one HCI event packet for a given command opcode.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum EventResult {
    /// Not an event for this opcode (other command, other event, malformed).
    Ignore,
    /// Command Status with status 0: accepted; a Command Complete follows.
    StatusOk,
    /// Command Status with a non-zero status: the command failed.
    StatusError(u8),
    /// Command Complete for this opcode, carrying the return status.
    Complete(u8),
}

/// Typed failure of an HCI command sequence. Pause/resume must tell a definite
/// controller rejection from a timeout whose outcome is unknown (P1-4).
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum HciFailure {
    /// Command Complete / Command Status answered with a non-zero status.
    Status { opcode: u16, status: u8 },
    /// No matching completion arrived before the command or budget deadline.
    Timeout { opcode: u16 },
    /// Local socket failure: the command was not accepted for certain.
    Local(String),
}
impl HciFailure {
    /// Command Disallowed (0x0C) on `LE Set Advertising Enable(0)` means the
    /// controller was not advertising (the disable is already satisfied).
    pub fn is_disallowed(&self) -> bool {
        matches!(self, Self::Status { status: 0x0c, .. })
    }
}
impl std::fmt::Display for HciFailure {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            Self::Status { opcode, status } => write!(f, "HCI command 0x{opcode:04x} failed: status 0x{status:02x}"),
            Self::Timeout { opcode } => write!(f, "HCI command 0x{opcode:04x} timeout"),
            Self::Local(message) => f.write_str(message),
        }
    }
}

/// HCI command packet for an `HCI_CHANNEL_RAW` socket:
/// `[0x01][opcode le16][plen][params...]`.
pub fn command_packet(opcode: u16, params: &[u8]) -> Result<Vec<u8>> {
    if params.len() > 255 {
        return Err("HCI command parameters exceed 255 bytes".into());
    }
    let mut pkt = Vec::with_capacity(4 + params.len());
    pkt.push(HCI_COMMAND_PKT);
    pkt.extend_from_slice(&opcode.to_le_bytes());
    pkt.push(params.len() as u8);
    pkt.extend_from_slice(params);
    Ok(pkt)
}

/// Parse one raw-channel HCI event packet (starts with `0x04`) and decide what it
/// means for `opcode`.
pub fn parse_event(buf: &[u8], opcode: u16) -> EventResult {
    if buf.len() < 3 || buf[0] != HCI_EVENT_PKT {
        return EventResult::Ignore;
    }
    let evt = buf[1];
    let plen = buf[2] as usize;
    if buf.len() < 3 + plen {
        return EventResult::Ignore;
    }
    match evt {
        EVT_CMD_COMPLETE => {
            // [04 0e plen][ncmd][opcode lo][opcode hi][status ...]
            if plen < 3 || buf.len() < 6 {
                return EventResult::Ignore;
            }
            if u16::from_le_bytes([buf[4], buf[5]]) != opcode {
                return EventResult::Ignore;
            }
            let status = if plen >= 4 { buf[6] } else { 0 };
            EventResult::Complete(status)
        }
        EVT_CMD_STATUS => {
            // [04 0f 04][status][ncmd][opcode lo][opcode hi]
            if plen < 4 || buf.len() < 7 {
                return EventResult::Ignore;
            }
            if u16::from_le_bytes([buf[5], buf[6]]) != opcode {
                return EventResult::Ignore;
            }
            if buf[3] != 0 {
                EventResult::StatusError(buf[3])
            } else {
                EventResult::StatusOk
            }
        }
        _ => EventResult::Ignore,
    }
}

fn open_hci(dev: u16) -> Result<i32> {
    let fd = unsafe { libc::socket(AF_BLUETOOTH, libc::SOCK_RAW | libc::SOCK_CLOEXEC, BTPROTO_HCI) };
    if fd < 0 {
        return Err(format!("cannot open HCI socket: {}", io::Error::last_os_error()));
    }
    let sa = SockaddrHci { hci_family: AF_BLUETOOTH as u16, hci_dev: dev, hci_channel: HCI_CHANNEL_RAW };
    if unsafe {
        libc::bind(
            fd,
            &sa as *const SockaddrHci as *const libc::sockaddr,
            mem::size_of::<SockaddrHci>() as libc::socklen_t,
        )
    } != 0
    {
        let e = io::Error::last_os_error();
        unsafe { libc::close(fd) };
        return Err(format!("cannot bind HCI device {dev}: {e}"));
    }
    // Receive only Command Complete / Command Status events (as BlueZ does in
    // hci_send_req). Userspace still filters by opcode; a failing setsockopt is
    // not fatal.
    let filter = HciFilter {
        type_mask: 1u32 << HCI_EVENT_PKT,
        event_mask: [(1u32 << EVT_CMD_COMPLETE) | (1u32 << EVT_CMD_STATUS), 0],
        opcode: 0,
    };
    let rc = unsafe {
        libc::setsockopt(
            fd,
            SOL_HCI,
            HCI_FILTER,
            &filter as *const HciFilter as *const libc::c_void,
            mem::size_of::<HciFilter>() as libc::socklen_t,
        )
    };
    if rc != 0 {
        let e = io::Error::last_os_error();
        unsafe { libc::close(fd) };
        return Err(format!("cannot set HCI event filter: {e}"));
    }
    Ok(fd)
}

/// Wait for the completion of `opcode` on `fd`, ignoring unrelated events.
/// A Command Status with status 0 is treated as "accepted" and the wait
/// continues for the Command Complete that carries the real status.
pub fn wait_command(fd: i32, opcode: u16, timeout: Duration) -> Result<()> {
    wait_command_within(fd, opcode, timeout).map_err(|e| e.to_string())
}

fn wait_command_within(fd: i32, opcode: u16, timeout: Duration) -> std::result::Result<(), HciFailure> {
    let deadline = Instant::now() + timeout;
    let mut buf = [0u8; 260];
    loop {
        let left = deadline.saturating_duration_since(Instant::now());
        if left.is_zero() {
            return Err(HciFailure::Timeout { opcode });
        }
        let mut pfd = libc::pollfd { fd, events: libc::POLLIN, revents: 0 };
        let r = unsafe { libc::poll(&mut pfd, 1, left.as_millis().min(i32::MAX as u128) as i32) };
        if r < 0 {
            let e = io::Error::last_os_error();
            if e.kind() == io::ErrorKind::Interrupted {
                continue;
            }
            return Err(HciFailure::Local(format!("HCI command 0x{opcode:04x} poll failed: {e}")));
        }
        if r == 0 {
            continue;
        }
        let n = unsafe { libc::recv(fd, buf.as_mut_ptr() as *mut libc::c_void, buf.len(), 0) };
        if n < 0 {
            let e = io::Error::last_os_error();
            if e.kind() == io::ErrorKind::Interrupted {
                continue;
            }
            return Err(HciFailure::Local(format!("HCI command 0x{opcode:04x} read failed: {e}")));
        }
        match parse_event(&buf[..n as usize], opcode) {
            EventResult::Ignore => {}
            EventResult::StatusOk => {} // accepted; wait for Command Complete
            EventResult::StatusError(status) => return Err(HciFailure::Status { opcode, status }),
            EventResult::Complete(0) => return Ok(()),
            EventResult::Complete(status) => return Err(HciFailure::Status { opcode, status }),
        }
    }
}

/// Send one command and wait for its completion, never past `deadline`.
fn send_cmd_until(fd: i32, ocf: u16, params: &[u8], deadline: Instant) -> std::result::Result<(), HciFailure> {
    let opcode = (OGF_LE << 10) | (ocf & 0x03ff);
    if Instant::now() >= deadline {
        return Err(HciFailure::Timeout { opcode });
    }
    let pkt = command_packet(opcode, params).map_err(HciFailure::Local)?;
    let mut sent = 0usize;
    while sent < pkt.len() {
        let n = unsafe {
            libc::send(fd, pkt[sent..].as_ptr() as *const libc::c_void, pkt.len() - sent, 0)
        };
        if n < 0 {
            let e = io::Error::last_os_error();
            if e.kind() == io::ErrorKind::Interrupted {
                continue;
            }
            return Err(HciFailure::Local(format!("HCI command 0x{opcode:04x} send failed: {e}")));
        }
        if n == 0 {
            return Err(HciFailure::Local(format!("HCI command 0x{opcode:04x} send failed: zero write")));
        }
        sent += n as usize;
    }
    let left = deadline.saturating_duration_since(Instant::now());
    if left.is_zero() {
        return Err(HciFailure::Timeout { opcode });
    }
    wait_command_within(fd, opcode, left)
}

/// Run the three-command enable sequence over an already-open channel. Split out
/// so tests can drive the exact bytes over a socketpair (no adapter needed).
fn start_sequence(fd: i32, adv_data: &[u8], command_timeout: Duration, budget: Duration) -> std::result::Result<(), HciFailure> {
    if adv_data.len() > MAX_ADV_DATA {
        return Err(HciFailure::Local("advertising data exceeds 31 bytes".into()));
    }
    let total = Instant::now() + budget;
    for (ocf, params) in [
        (OCF_SET_ADV_PARAMS, adv_params().to_vec()),
        (OCF_SET_ADV_DATA, adv_data_params(adv_data)),
        (OCF_SET_ADV_ENABLE, vec![0x01u8]),
    ] {
        let per_command = Instant::now() + command_timeout;
        let deadline = if per_command < total { per_command } else { total };
        send_cmd_until(fd, ocf, &params, deadline)?;
    }
    Ok(())
}

/// Run the disable command over an already-open channel.
fn stop_sequence(fd: i32, command_timeout: Duration) -> std::result::Result<(), HciFailure> {
    send_cmd_until(fd, OCF_SET_ADV_ENABLE, &[0x00], Instant::now() + command_timeout)
}

/// Legacy advertising data matching BlueZ's `bt_ad_generate()` for HelloCar:
/// service data (0xFDEE + payload), complete local name, flags 0x06.
pub fn build_adv_data(local_name: &str, service_data: &[u8]) -> Vec<u8> {
    let mut out = Vec::new();
    // Service Data - 16-bit UUID (0xFDEE little-endian)
    let sd_len = 2 + service_data.len();
    if sd_len + 1 <= MAX_ADV_DATA && sd_len < 0xff {
        out.push((sd_len + 1) as u8);
        out.push(0x16);
        out.push(0xee);
        out.push(0xfd);
        out.extend_from_slice(service_data);
    }
    // Complete Local Name
    let name = local_name.as_bytes();
    if !name.is_empty() && out.len() + 2 + name.len() <= MAX_ADV_DATA && name.len() < 0xff {
        out.push((name.len() + 1) as u8);
        out.push(0x09);
        out.extend_from_slice(name);
    }
    // Flags: LE General Discoverable (0x02) + BR/EDR Not Supported (0x04)
    if out.len() + 3 <= MAX_ADV_DATA {
        out.push(0x02);
        out.push(0x01);
        out.push(0x06);
    }
    out.truncate(MAX_ADV_DATA);
    out
}

/// Parameter block of `HCI_LE_Set_Advertising_Parameters` (15 bytes):
/// interval min/max, ADV_IND connectable undirected, public own address,
/// public direct address type + zero direct address, all three channels,
/// filter policy 0.
pub fn adv_params() -> [u8; 15] {
    let mut p = [0u8; 15];
    p[0..2].copy_from_slice(&ADV_INTERVAL.to_le_bytes());
    p[2..4].copy_from_slice(&ADV_INTERVAL.to_le_bytes());
    // p[4] = 0x00 ADV_IND, p[5] = 0x00 own public, p[6] = 0x00 direct type
    // p[7..13] = direct address (zero), p[13] = 0x07 channel map
    p[13] = 0x07;
    p
}

/// Parameter block of `HCI_LE_Set_Advertising_Data` (32 bytes): length + 31 bytes.
pub fn adv_data_params(adv_data: &[u8]) -> Vec<u8> {
    let mut d = vec![0u8; MAX_ADV_DATA + 1];
    let n = adv_data.len().min(MAX_ADV_DATA);
    d[0] = n as u8;
    d[1..1 + n].copy_from_slice(&adv_data[..n]);
    d
}

/// Enable legacy connectable advertising (ADV_IND, public address) on `dev`
/// with the given ADV data (<= 31 bytes), each command bounded by
/// `command_timeout` and the sequence by `budget`. A typed failure tells a
/// definite controller rejection from a timeout whose outcome is unknown.
pub fn start_advertising_within(dev: u16, adv_data: &[u8], command_timeout: Duration, budget: Duration) -> std::result::Result<(), HciFailure> {
    if adv_data.len() > MAX_ADV_DATA {
        return Err(HciFailure::Local("advertising data exceeds 31 bytes".into()));
    }
    let fd = open_hci(dev).map_err(HciFailure::Local)?;
    let res = start_sequence(fd, adv_data, command_timeout, budget);
    unsafe { libc::close(fd) };
    res
}

/// Disable advertising on `dev` with a bounded wait (one command).
pub fn stop_advertising_within(dev: u16, command_timeout: Duration) -> std::result::Result<(), HciFailure> {
    let fd = open_hci(dev).map_err(HciFailure::Local)?;
    let res = stop_sequence(fd, command_timeout);
    unsafe { libc::close(fd) };
    res
}

/// Legacy entry point (initial fallback activation): same bounded budgets.
pub fn start_advertising(dev: u16, adv_data: &[u8]) -> Result<()> {
    start_advertising_within(dev, adv_data, ADV_COMMAND_TIMEOUT, ADV_START_BUDGET).map_err(|e| e.to_string())
}

/// Legacy entry point (cleanup): same bounded budget.
pub fn stop_advertising(dev: u16) -> Result<()> {
    stop_advertising_within(dev, ADV_COMMAND_TIMEOUT).map_err(|e| e.to_string())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn cmd_complete(opcode: u16, status: u8) -> Vec<u8> {
        // [04 0e 04][01][opcode lo][opcode hi][status]
        let [lo, hi] = opcode.to_le_bytes();
        vec![0x04, 0x0e, 0x04, 0x01, lo, hi, status]
    }

    fn cmd_status(opcode: u16, status: u8) -> Vec<u8> {
        // [04 0f 04][status][ncmd][opcode lo][opcode hi]
        let [lo, hi] = opcode.to_le_bytes();
        vec![0x04, 0x0f, 0x04, status, 0x01, lo, hi]
    }

    #[test]
    fn adv_data_matches_bluez_layout() {
        let payload = [1u8, 1, 1, 3, 0xaa, 0xbb, 0xcc, 4, 0xdd, 16, 7];
        let d = build_adv_data("HelloCar", &payload);
        assert_eq!(d[0], 0x0e);
        assert_eq!(d[1], 0x16);
        assert_eq!(&d[2..4], &[0xee, 0xfd]);
        assert_eq!(&d[4..15], &payload);
        assert_eq!(d[15], 0x09);
        assert_eq!(d[16], 0x09);
        assert_eq!(&d[17..25], b"HelloCar");
        assert_eq!(&d[25..28], &[0x02, 0x01, 0x06]);
        assert_eq!(d.len(), 28);
    }

    #[test]
    fn adv_data_never_exceeds_31() {
        let big = vec![0x55u8; 40];
        let d = build_adv_data(&"N".repeat(40), &big);
        assert!(d.len() <= MAX_ADV_DATA);
        let d2 = build_adv_data("HelloCar", &[]);
        assert_eq!(d2[0], 0x03);
        assert!(d2.len() <= MAX_ADV_DATA);
    }

    #[test]
    fn command_packet_layout_matches_bluez_hci_send_cmd() {
        // HCI_COMMAND_PKT (0x01) | opcode LE16 | plen | params
        let pkt = command_packet(0x2006, &adv_params()).unwrap();
        assert_eq!(pkt.len(), 1 + 3 + 15);
        assert_eq!(pkt[0], 0x01, "packet type byte HCI_COMMAND_PKT must lead");
        assert_eq!(&pkt[1..3], &[0x06, 0x20], "OCF 0x0006 OGF 0x08 -> opcode 0x2006 LE");
        assert_eq!(pkt[3], 15);
        assert_eq!(pkt[4], 0xa0);
        assert_eq!(pkt[5], 0x00);
        assert_eq!(pkt[16], 0x00);
        assert_eq!(pkt[17], 0x07);
        // LE Set Advertising Enable
        let pkt = command_packet((OGF_LE << 10) | OCF_SET_ADV_ENABLE, &[1]).unwrap();
        assert_eq!(pkt, vec![0x01, 0x0a, 0x20, 0x01, 0x01]);
        // Too many parameters is rejected.
        assert!(command_packet(0x2006, &[0u8; 256]).is_err());
        // adv params: 100 ms interval min/max, ADV_IND, public, all channels
        let p = adv_params();
        assert_eq!(u16::from_le_bytes([p[0], p[1]]), 0x00a0);
        assert_eq!(u16::from_le_bytes([p[2], p[3]]), 0x00a0);
        assert_eq!((p[4], p[5], p[13], p[14]), (0x00, 0x00, 0x07, 0x00));
        // adv data params: length prefix + 31 bytes zero padded
        let d = adv_data_params(&[1, 2, 3]);
        assert_eq!(d.len(), 32);
        assert_eq!(&d[..4], &[3, 1, 2, 3]);
        assert!(adv_data_params(&[0u8; 40])[0] == 31);
    }

    #[test]
    fn parse_event_command_complete_and_status_layout() {
        let op = (OGF_LE << 10) | OCF_SET_ADV_PARAMS;
        assert_eq!(parse_event(&cmd_complete(op, 0), op), EventResult::Complete(0));
        assert_eq!(parse_event(&cmd_complete(op, 0x0c), op), EventResult::Complete(0x0c));
        // Command Status: status@3, ncmd@4, opcode@5..7.
        assert_eq!(parse_event(&cmd_status(op, 0), op), EventResult::StatusOk);
        assert_eq!(parse_event(&cmd_status(op, 0x01), op), EventResult::StatusError(0x01));
        // A Command Status for another opcode must not be matched via its ncmd byte.
        let other = op ^ 0x0200;
        assert_eq!(parse_event(&cmd_status(other, 0), op), EventResult::Ignore);
        // A Command Status whose bytes would alias the old (wrong) buf[4..6] offset:
        // [04 0f 04 status ncmd lo hi] — old code read opcode at buf[4..6]=[ncmd,lo].
        let tricky = vec![0x04, 0x0f, 0x04, 0x00, op as u8, (op >> 8) as u8, 0x00];
        assert_eq!(parse_event(&tricky, op), EventResult::Ignore);
        // Wrong packet type / unrelated events / truncated.
        let mut no_type = cmd_complete(op, 0);
        no_type.remove(0);
        assert_eq!(parse_event(&no_type, op), EventResult::Ignore);
        assert_eq!(parse_event(&[0x04, 0x3e, 0x02, 0x01, 0x00], op), EventResult::Ignore);
        assert_eq!(parse_event(&[0x04, 0x0e, 0x04, 0x01], op), EventResult::Ignore);
        assert_eq!(parse_event(&[], op), EventResult::Ignore);
    }

    fn pair() -> (i32, i32) {
        let mut fds = [-1i32; 2];
        let rc = unsafe { libc::socketpair(libc::AF_UNIX, libc::SOCK_SEQPACKET | libc::SOCK_CLOEXEC, 0, fds.as_mut_ptr()) };
        assert_eq!(rc, 0);
        (fds[0], fds[1])
    }

    #[test]
    fn wait_command_accepts_status_then_complete_and_skips_unrelated() {
        let (rx, tx) = pair();
        let op = (OGF_LE << 10) | OCF_SET_ADV_DATA;
        let other = (OGF_LE << 10) | OCF_SET_ADV_ENABLE;
        let sender = std::thread::spawn(move || {
            let send = |v: Vec<u8>| unsafe { libc::send(tx, v.as_ptr() as *const _, v.len(), 0) };
            // Unrelated events first: other command complete, LE meta event.
            send(cmd_complete(other, 0x0c));
            send(vec![0x04, 0x3e, 0x02, 0x01, 0x00]);
            // Command Status ok -> must keep waiting for Command Complete.
            send(cmd_status(op, 0));
            std::thread::sleep(Duration::from_millis(30));
            send(cmd_complete(op, 0));
            unsafe { libc::close(tx) };
        });
        let r = wait_command(rx, op, Duration::from_secs(2));
        sender.join().unwrap();
        unsafe { libc::close(rx) };
        assert!(r.is_ok(), "expected success, got {r:?}");
    }

    #[test]
    fn wait_command_reports_failure_status() {
        // Command Complete with non-zero status.
        let (rx, tx) = pair();
        let op = (OGF_LE << 10) | OCF_SET_ADV_PARAMS;
        let sender = std::thread::spawn(move || {
            let v = cmd_complete(op, 0x12);
            unsafe { libc::send(tx, v.as_ptr() as *const _, v.len(), 0); libc::close(tx); }
        });
        let r = wait_command(rx, op, Duration::from_secs(1));
        sender.join().unwrap();
        unsafe { libc::close(rx) };
        assert!(r.unwrap_err().contains("status 0x12"));

        // Command Status with non-zero status fails immediately.
        let (rx, tx) = pair();
        let sender = std::thread::spawn(move || {
            let v = cmd_status(op, 0x0c);
            unsafe { libc::send(tx, v.as_ptr() as *const _, v.len(), 0); libc::close(tx); }
        });
        let r = wait_command(rx, op, Duration::from_secs(1));
        sender.join().unwrap();
        unsafe { libc::close(rx) };
        assert!(r.unwrap_err().contains("status 0x0c"));
    }

    #[test]
    fn wait_command_times_out_without_matching_event() {
        let (rx, tx) = pair();
        let op = (OGF_LE << 10) | OCF_SET_ADV_ENABLE;
        let other = cmd_complete((OGF_LE << 10) | OCF_SET_ADV_PARAMS, 0);
        let sender = std::thread::spawn(move || {
            unsafe { libc::send(tx, other.as_ptr() as *const _, other.len(), 0); }
            std::thread::sleep(Duration::from_millis(300));
            unsafe { libc::close(tx) };
        });
        let start = Instant::now();
        let r = wait_command(rx, op, Duration::from_millis(120));
        let elapsed = start.elapsed();
        sender.join().unwrap();
        unsafe { libc::close(rx) };
        assert!(r.unwrap_err().contains("timeout"));
        assert!(elapsed >= Duration::from_millis(100) && elapsed < Duration::from_secs(2));
    }

    #[test]
    fn hci_filter_layout_is_kernel_struct_hci_filter() {
        // u32 type_mask, u32 event_mask[2], u16 opcode (padded to 16).
        assert_eq!(mem::size_of::<HciFilter>(), 16);
        let f = HciFilter { type_mask: 1 << 4, event_mask: [(1 << 0x0e) | (1 << 0x0f), 0], opcode: 0 };
        assert_eq!(f.type_mask, 0x10);
        assert_eq!(f.event_mask[0], 0xc000);
    }

    fn opcode_of(pkt: &[u8]) -> u16 { u16::from_le_bytes([pkt[1], pkt[2]]) }

    #[test]
    fn start_sequence_sends_params_data_enable_in_order_and_reports_rejection() {
        let (rx, tx) = pair();
        let adv = build_adv_data("HelloCar", &[1, 1, 1, 3, 0, 4, 10, 4, 0, 16, 7]);
        let seen = std::sync::Arc::new(std::sync::Mutex::new(Vec::new()));
        let seen_peer = seen.clone();
        let peer = std::thread::spawn(move || {
            for _ in 0..3 {
                let mut buf = [0u8; 300];
                let n = unsafe { libc::recv(tx, buf.as_mut_ptr() as *mut libc::c_void, buf.len(), 0) };
                assert!(n > 4);
                let pkt = buf[..n as usize].to_vec();
                seen_peer.lock().unwrap().push(pkt.clone());
                let v = cmd_complete(opcode_of(&pkt), 0);
                unsafe { libc::send(tx, v.as_ptr() as *const _, v.len(), 0); }
            }
            unsafe { libc::close(tx) };
        });
        let timeout = Duration::from_millis(300);
        start_sequence(rx, &adv, timeout, Duration::from_millis(900)).unwrap();
        peer.join().unwrap();
        unsafe { libc::close(rx) };
        let pkts = seen.lock().unwrap();
        assert_eq!(pkts.len(), 3);
        assert_eq!(opcode_of(&pkts[0]), (OGF_LE << 10) | OCF_SET_ADV_PARAMS);
        assert_eq!(opcode_of(&pkts[1]), (OGF_LE << 10) | OCF_SET_ADV_DATA);
        assert_eq!(opcode_of(&pkts[2]), (OGF_LE << 10) | OCF_SET_ADV_ENABLE);
        // HCI_COMMAND_PKT | opcode LE | plen | enable=1
        assert_eq!(pkts[2], vec![0x01, 0x0a, 0x20, 0x01, 0x01]);

        // Enable rejected with Command Disallowed: a definite typed failure.
        let (rx, tx) = pair();
        let peer = std::thread::spawn(move || {
            for i in 0..3 {
                let mut buf = [0u8; 300];
                let n = unsafe { libc::recv(tx, buf.as_mut_ptr() as *mut libc::c_void, buf.len(), 0) };
                let op = opcode_of(&buf[..n as usize]);
                let v = cmd_complete(op, if i == 2 { 0x0c } else { 0 });
                unsafe { libc::send(tx, v.as_ptr() as *const _, v.len(), 0); }
            }
            unsafe { libc::close(tx) };
        });
        let error = start_sequence(rx, &adv, timeout, Duration::from_millis(900)).unwrap_err();
        peer.join().unwrap();
        unsafe { libc::close(rx) };
        assert_eq!(error, HciFailure::Status { opcode: (OGF_LE << 10) | OCF_SET_ADV_ENABLE, status: 0x0c });
        assert!(error.is_disallowed());
    }

    #[test]
    fn start_sequence_timeout_and_budget_are_bounded_inside_the_owner_wait() {
        // Parameters and data succeed, enable never answers: the sequence fails
        // after the per-command timeout, not after the old 2 s per command.
        let (rx, tx) = pair();
        let adv = build_adv_data("HelloCar", &[0; 11]);
        let peer = std::thread::spawn(move || {
            for _ in 0..2 {
                let mut buf = [0u8; 300];
                let n = unsafe { libc::recv(tx, buf.as_mut_ptr() as *mut libc::c_void, buf.len(), 0) };
                let v = cmd_complete(opcode_of(&buf[..n as usize]), 0);
                unsafe { libc::send(tx, v.as_ptr() as *const _, v.len(), 0); }
            }
            std::thread::sleep(Duration::from_millis(500));
            unsafe { libc::close(tx) };
        });
        let start = Instant::now();
        let error = start_sequence(rx, &adv, Duration::from_millis(120), Duration::from_millis(360)).unwrap_err();
        let elapsed = start.elapsed();
        peer.join().unwrap();
        unsafe { libc::close(rx) };
        assert_eq!(error, HciFailure::Timeout { opcode: (OGF_LE << 10) | OCF_SET_ADV_ENABLE });
        assert!(elapsed >= Duration::from_millis(100) && elapsed < Duration::from_millis(400), "{elapsed:?}");

        // The overall budget caps the whole sequence even when the per-command
        // timeout is longer.
        let (rx, tx) = pair();
        let peer = std::thread::spawn(move || {
            let mut buf = [0u8; 300];
            let n = unsafe { libc::recv(tx, buf.as_mut_ptr() as *mut libc::c_void, buf.len(), 0) };
            let v = cmd_complete(opcode_of(&buf[..n as usize]), 0);
            unsafe { libc::send(tx, v.as_ptr() as *const _, v.len(), 0); }
            std::thread::sleep(Duration::from_millis(400));
            unsafe { libc::close(tx) };
        });
        let start = Instant::now();
        let error = start_sequence(rx, &adv, Duration::from_millis(250), Duration::from_millis(150)).unwrap_err();
        let elapsed = start.elapsed();
        peer.join().unwrap();
        unsafe { libc::close(rx) };
        assert!(matches!(error, HciFailure::Timeout { .. }), "{error:?}");
        assert!(elapsed >= Duration::from_millis(120) && elapsed < Duration::from_millis(300), "{elapsed:?}");
        // Production budgets: 3 x 500 ms <= 1500 ms, inside the owner's 2 s IPC wait.
        assert!(ADV_COMMAND_TIMEOUT * 3 <= ADV_START_BUDGET);
        assert!(ADV_START_BUDGET < Duration::from_secs(2));
    }

    #[test]
    fn stop_sequence_sends_disable_and_classifies_disallowed() {
        let (rx, tx) = pair();
        let peer = std::thread::spawn(move || {
            let mut buf = [0u8; 64];
            let n = unsafe { libc::recv(tx, buf.as_mut_ptr() as *mut libc::c_void, buf.len(), 0) };
            let first = buf[..n as usize].to_vec();
            let op = opcode_of(&first);
            let v = cmd_complete(op, 0);
            unsafe { libc::send(tx, v.as_ptr() as *const _, v.len(), 0); }
            let n = unsafe { libc::recv(tx, buf.as_mut_ptr() as *mut libc::c_void, buf.len(), 0) };
            let second = buf[..n as usize].to_vec();
            let v = cmd_complete(op, 0x0c); // already disabled -> Command Disallowed
            unsafe { libc::send(tx, v.as_ptr() as *const _, v.len(), 0); }
            unsafe { libc::close(tx) };
            (first, second)
        });
        stop_sequence(rx, Duration::from_millis(200)).unwrap();
        let error = stop_sequence(rx, Duration::from_millis(200)).unwrap_err();
        let (first, second) = peer.join().unwrap();
        unsafe { libc::close(rx) };
        assert_eq!(first, vec![0x01, 0x0a, 0x20, 0x01, 0x00]);
        assert_eq!(second, first);
        assert!(error.is_disallowed(), "{error:?}");
    }
}
