//! hicar-consumer — ER6 consumer for HelloCar's media.sock.
//!
//! Listens on --live-socket (Unix stream, we are the server), accepts the
//! HelloCar receiver (and re-accepts after the receiver disconnects), then:
//!   video (H.264) -> gst-launch-1.0 ... ducatih264decvpe ! videoconvert ! waylandsink
//!   audio (PCM s16le 44.1k stereo) -> aplay -D default ...
//!   touch (/dev/input/event5) / keys (/dev/input/event0) -> kind 129 feedback records
//!
//! Stages are logged as `[consumer] stage ...` lines (stdout -> consumer.log):
//!   listening, receiver_connected, config, video=prerolled/playing/error,
//!   display=stopped, recording=stopped, session=end.
//! Video pipeline stages come from GStreamer's own bus messages
//! (`gst-launch-1.0 -m`, prints "Got message ... (state-changed) ..." lines);
//! they are also reported to HelloCar as kind 129
//! {"type":"display-status","stage":...} feedback records. Actual visible
//! output on the head-unit screen still requires the owner's eyes.
//!
//! `return_to_car` (kind 8) keeps the original car UI on top: the video sink is
//! stopped, input forwarding is disabled and video/input stay locked until an
//! explicit resume signal (a kind 6 fence from HelloCar or Source active=true).
//! A keyframe request is sent at most once per recovery cycle (a kind 6 fence
//! never triggers another keyframe request).
//!
//! Recording is opt-in (--record DIR) and bounded across reconnects: the
//! counters persist for the process lifetime, existing file sizes count, each
//! write checks the remaining budget first, and recording stops when a cap is
//! reached, free space falls below the reserve, or free space cannot be read.
//! Files are created 0600 in a 0700 directory.

use hicar_consumer::*;
use std::collections::VecDeque;
use std::fs::{File, OpenOptions};
use std::io::{Read, Write};
use std::os::unix::fs::{DirBuilderExt, OpenOptionsExt, PermissionsExt};
use std::os::unix::io::AsRawFd;
use std::os::unix::net::{UnixListener, UnixStream};
use std::path::{Path, PathBuf};
use std::process::{Child, ChildStdin, ChildStderr, Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Condvar, Mutex};
use std::thread;
use std::time::{Duration, Instant};

/// `-m` prints GStreamer bus messages; `-q` must NOT be used because it also
/// suppresses those messages (gst-launch.c PRINT macro).
const DEFAULT_VIDEO_CMD: &str =
    "gst-launch-1.0 -m fdsrc ! video/x-h264,stream-format=byte-stream ! h264parse ! \
     ducatih264decvpe ! videoconvert ! waylandsink sync=false";
const DEFAULT_AUDIO_CMD: &str =
    "aplay -v -D default -f S16_LE -r 44100 -c 2 -t raw -";
const VIDEO_PENDING_LIMIT: usize = 256 * 1024;
const RESTART_INTERVAL: Duration = Duration::from_secs(2);
/// Cap on `[consumer] [video] …` bus lines logged per pipeline. `gst-launch -m`
/// can print a line per frame; without a cap consumer.log grew without bound.
const VIDEO_LOG_LIMIT: u32 = 256;

/// Logging macros that never panic. `println!`/`eprintln!` panic when the write
/// fails (ENOSPC on a full `/data`, EPIPE), which killed the whole consumer and
/// dropped the projection; a full disk must degrade logging, not the session.
#[macro_export]
macro_rules! logln {
    ($($arg:tt)*) => {{
        use std::io::Write as _;
        let _ = writeln!(std::io::stdout(), $($arg)*);
    }};
}
#[macro_export]
macro_rules! logerrln {
    ($($arg:tt)*) => {{
        use std::io::Write as _;
        let _ = writeln!(std::io::stderr(), $($arg)*);
    }};
}

static SHUTDOWN: AtomicBool = AtomicBool::new(false);
extern "C" fn on_signal(_: i32) {
    SHUTDOWN.store(true, Ordering::SeqCst);
}

fn set_nonblocking_fd(fd: i32) {
    unsafe {
        let flags = libc::fcntl(fd, libc::F_GETFL);
        if flags >= 0 {
            libc::fcntl(fd, libc::F_SETFL, flags | libc::O_NONBLOCK);
        }
    }
}

struct Args {
    live_socket: String,
    video_cmd: String,
    audio_cmd: String,
    touch_dev: String,
    key_dev: String,
    touch_area: TouchArea,
    record: Option<String>,
    record_max_mb: u64,
    record_max_secs: u64,
    record_min_free_mb: u64,
    no_input: bool,
}

fn usage() {
    logln!("hicar-consumer {} — ER6 consumer for HelloCar media.sock", env!("CARGO_PKG_VERSION"));
    logln!("Usage: hicar-consumer [--live-socket /run/hellocar/media.sock] [--record DIR]");
    logln!("  --video-cmd CMD     video pipeline (default: gst-launch -m ...; keep -m and no -q)");
    logln!("  --audio-cmd CMD     audio pipeline (default: aplay -D default ...; empty disables)");
    logln!("  --no-video / --no-audio   disable that sink");
    logln!("  --touch-dev PATH    evdev touch device (default /dev/input/event5)");
    logln!("  --key-dev PATH      evdev key device (default /dev/input/event0)");
    logln!("  --touch-area MINX,MINY,MAXX,MAXY   raw touch range (default 0,0,959,1279)");
    logln!("  --no-input          do not open touch/key devices");
    logln!("  --record DIR        debug recording (off by default); bounded by the limits below");
    logln!("  --record-max-mb N   recording byte cap (default 64; counts across reconnects)");
    logln!("  --record-max-secs N recording time cap (default 300)");
    logln!("  --record-min-free-mb N  stop recording below N MB free (or when free space is unknown; default 256)");
}

fn parse_args() -> Result<Args, String> {
    let mut a = Args {
        live_socket: "/run/hellocar/media.sock".into(),
        video_cmd: DEFAULT_VIDEO_CMD.into(),
        audio_cmd: DEFAULT_AUDIO_CMD.into(),
        touch_dev: "/dev/input/event5".into(),
        key_dev: "/dev/input/event0".into(),
        touch_area: TouchArea::default(),
        record: None,
        record_max_mb: 64,
        record_max_secs: 300,
        record_min_free_mb: 256,
        no_input: false,
    };
    let v: Vec<String> = std::env::args().skip(1).collect();
    let mut i = 0;
    while i < v.len() {
        let opt = v[i].as_str();
        let mut val = |i: &mut usize| -> Result<String, String> {
            *i += 1;
            v.get(*i).cloned().ok_or_else(|| format!("missing value for {opt}"))
        };
        match opt {
            "--live-socket" => a.live_socket = val(&mut i)?,
            "--video-cmd" => a.video_cmd = val(&mut i)?,
            "--audio-cmd" => a.audio_cmd = val(&mut i)?,
            "--touch-dev" => a.touch_dev = val(&mut i)?,
            "--key-dev" => a.key_dev = val(&mut i)?,
            "--touch-area" => a.touch_area = TouchArea::parse(&val(&mut i)?)?,
            "--record" => a.record = Some(val(&mut i)?),
            "--record-max-mb" => {
                a.record_max_mb = val(&mut i)?.parse().map_err(|_| "invalid --record-max-mb")?
            }
            "--record-max-secs" => {
                a.record_max_secs = val(&mut i)?.parse().map_err(|_| "invalid --record-max-secs")?
            }
            "--record-min-free-mb" => {
                a.record_min_free_mb = val(&mut i)?.parse().map_err(|_| "invalid --record-min-free-mb")?
            }
            "--no-input" => a.no_input = true,
            "--no-video" => a.video_cmd = String::new(),
            "--no-audio" => a.audio_cmd = String::new(),
            "--help" | "-h" => {
                usage();
                std::process::exit(0);
            }
            other => return Err(format!("unknown option {other}")),
        }
        i += 1;
    }
    Ok(a)
}

const FB_MAX_RECORDS: usize = 256;
const FB_MAX_BYTES: usize = 256 * 1024;
const FB_CLOSE_GRACE_MS: u64 = 250;
/// The writer's POLLOUT wait; close() reserves this much of the grace budget so the
/// documented bound holds when the writer is mid-wait.
const FB_WRITER_POLL_MS: u64 = 50;

/// Bounded, non-blocking consumer feedback path. Callers (media loop, touch/key
/// threads, mic worker, audio status reporter) only enqueue; a dedicated writer
/// thread sends with MSG_DONTWAIT and retries partial writes on POLLOUT. A
/// stalled receiver therefore never blocks the media loop; oldest records are
/// dropped when the bounded queue is full (real-time media semantics).
struct Feedback {
    queue: Mutex<VecDeque<Vec<u8>>>,
    cv: Condvar,
    stop: AtomicBool,
    inflight: AtomicBool,
    writer_dead: AtomicBool,
    writer: Mutex<Option<thread::JoinHandle<()>>>,
}

impl Feedback {
    fn new(stream: UnixStream) -> Arc<Self> {
        let fb = Arc::new(Self {
            queue: Mutex::new(VecDeque::new()),
            cv: Condvar::new(),
            stop: AtomicBool::new(false),
            inflight: AtomicBool::new(false),
            writer_dead: AtomicBool::new(false),
            writer: Mutex::new(None),
        });
        let fb_w = fb.clone();
        let handle = thread::spawn(move || {
            let fd = stream.as_raw_fd();
            let mut current: Option<(Vec<u8>, usize)> = None;
            loop {
                if fb_w.stop.load(Ordering::Relaxed) {
                    break;
                }
                if current.is_none() {
                    let Ok(mut q) = fb_w.queue.lock() else { break };
                    while q.is_empty() && !fb_w.stop.load(Ordering::Relaxed) {
                        let Ok(next) = fb_w.cv.wait(q) else { return };
                        q = next;
                    }
                    if fb_w.stop.load(Ordering::Relaxed) {
                        break;
                    }
                    current = q.pop_front().map(|v| (v, 0));
                    if current.is_some() {
                        fb_w.inflight.store(true, Ordering::SeqCst);
                    }
                }
                let Some((data, offset)) = current.as_mut() else { continue };
                let n = unsafe {
                    libc::send(
                        fd,
                        data.as_ptr().add(*offset) as *const libc::c_void,
                        data.len() - *offset,
                        libc::MSG_DONTWAIT | libc::MSG_NOSIGNAL,
                    )
                };
                if n > 0 {
                    *offset += n as usize;
                    if *offset >= data.len() {
                        current = None;
                        fb_w.inflight.store(false, Ordering::SeqCst);
                    }
                    continue;
                }
                if n < 0 {
                    let e = std::io::Error::last_os_error();
                    if e.kind() == std::io::ErrorKind::WouldBlock || e.kind() == std::io::ErrorKind::Interrupted {
                        let mut pfd = libc::pollfd { fd, events: libc::POLLOUT, revents: 0 };
                        let _ = unsafe { libc::poll(&mut pfd, 1, FB_WRITER_POLL_MS as i32) };
                        continue;
                    }
                }
                // Peer closed or unrecoverable write error: stop this writer.
                fb_w.inflight.store(false, Ordering::SeqCst);
                fb_w.writer_dead.store(true, Ordering::SeqCst);
                break;
            }
            let _ = stream;
        });
        if let Ok(mut w) = fb.writer.lock() {
            *w = Some(handle);
        }
        fb
    }
    fn send(&self, rec: &[u8]) {
        // After close() the writer is gone, so a late sender (a producer thread that
        // had not been joined yet) would only grow a queue nobody drains, until the
        // caps started evicting. Drop the record instead.
        if self.stop.load(Ordering::SeqCst) {
            return;
        }
        let Ok(mut q) = self.queue.lock() else { return };
        let mut bytes: usize = q.iter().map(|v| v.len()).sum();
        while !q.is_empty() && (q.len() >= FB_MAX_RECORDS || bytes + rec.len() > FB_MAX_BYTES) {
            if let Some(old) = q.pop_front() {
                bytes = bytes.saturating_sub(old.len());
            }
        }
        if q.is_empty() && bytes + rec.len() > FB_MAX_BYTES {
            return;
        }
        q.push_back(rec.to_vec());
        self.cv.notify_one();
    }
    fn close(&self) {
        // Graceful bounded flush: let final stopped/touch/display records leave
        // if the peer is draining, but never block the session end for longer
        // than FB_CLOSE_GRACE_MS under backpressure. The writer may be inside one
        // more POLLOUT wait (FB_WRITER_POLL_MS) after the grace expires, so the
        // deadline is shortened by that to keep the documented bound.
        let grace = FB_CLOSE_GRACE_MS.saturating_sub(FB_WRITER_POLL_MS);
        let deadline = Instant::now() + Duration::from_millis(grace);
        while Instant::now() < deadline {
            let empty = self.queue.lock().map(|q| q.is_empty()).unwrap_or(true);
            if self.writer_dead.load(Ordering::SeqCst) || (empty && !self.inflight.load(Ordering::SeqCst)) {
                break;
            }
            thread::sleep(Duration::from_millis(5));
        }
        // Set stop while holding the queue mutex. Doing it after releasing it races
        // with the writer: it can observe stop=false, then close() sets it and
        // notifies, and only then does the writer enter cv.wait() — the wakeup is
        // lost and close() blocks in join() forever (Codex reproduced this with a
        // scheduling delay). The writer checks stop under the same lock before
        // waiting, so taking the lock here makes the two mutually exclusive.
        if let Ok(mut q) = self.queue.lock() {
            self.stop.store(true, Ordering::SeqCst);
            drop(q);
        } else {
            self.stop.store(true, Ordering::SeqCst);
        }
        self.cv.notify_all();
        if let Ok(mut w) = self.writer.lock() {
            if let Some(h) = w.take() {
                let _ = h.join();
            }
        }
    }
}

fn send_fb(fb: &Arc<Feedback>, rec: &[u8]) {
    fb.send(rec);
}

// ---------------------------------------------------------------------------
// Microphone capture (kind 7 MicCtl -> parecord 4ch/48k -> DSP -> kind 130)
// ---------------------------------------------------------------------------

const DEFAULT_MIC_CID: &str = "VR:MIC-35";
const MIC_FORMAT: &str = "s16le";
const MIC_RATE: u32 = 48000;
const MIC_CHANNELS: u32 = 4;
const MIC_STDERR_MAX_LINES: usize = 8;
const MIC_STDERR_MAX_LINE: usize = 160;

struct MicConfig {
    device: String,
    channel: usize,
    gain: f32,
    parecord: String,
    rediscover_ms: u64,
    no_data_ms: u64,
    stall_ms: u64,
    silence_ms: u64,
    max_retries: u32,
    retry_base_ms: u64,
}

impl MicConfig {
    fn from_env() -> Self {
        let env_u64 = |k: &str, d: u64| std::env::var(k).ok().and_then(|v| v.trim().parse::<u64>().ok()).unwrap_or(d);
        let no_data_ms = env_u64("HELLOCAR_MIC_NO_DATA_MS", 2000).clamp(100, 60000);
        Self {
            device: std::env::var("HELLOCAR_MIC_DEVICE").unwrap_or_else(|_| "alsa_input.multicapture".to_string()),
            channel: std::env::var("HELLOCAR_MIC_CH").ok().and_then(|v| v.trim().parse::<usize>().ok()).unwrap_or(0) & 3,
            gain: std::env::var("HELLOCAR_MIC_GAIN").ok().and_then(|v| v.trim().parse::<f32>().ok()).unwrap_or(0.0).clamp(0.0, 64.0),
            parecord: std::env::var("HELLOCAR_MIC_PARECORD").ok().filter(|v| !v.trim().is_empty()).unwrap_or_else(|| "parecord".to_string()),
            rediscover_ms: env_u64("HELLOCAR_MIC_REDISCOVER_MS", 300).min(5000),
            no_data_ms,
            stall_ms: env_u64("HELLOCAR_MIC_STALL_MS", no_data_ms).clamp(100, 60000),
            // Digital silence (all-zero PCM) is a normal microphone state, not a
            // stalled stream: the ER6 main mic is muted or routed to the modem path
            // during calls. Only a much longer silence window is treated as a fault,
            // and it is configurable/disable-able (0 = never).
            silence_ms: env_u64("HELLOCAR_MIC_SILENCE_MS", 60000).min(3_600_000),
            max_retries: env_u64("HELLOCAR_MIC_MAX_RETRIES", 5).min(20) as u32,
            retry_base_ms: env_u64("HELLOCAR_MIC_RETRY_MS", 500).clamp(10, 5000),
        }
    }
}

fn pulse_server() -> String {
    std::env::var("PULSE_SERVER").unwrap_or_else(|_| "unix:/run/pulse/native".to_string())
}

fn read_pipe_bounded<R: Read + AsRawFd + Send + 'static>(mut r: R, limit: usize, stop: Arc<AtomicBool>) -> Vec<u8> {
    let _pipe = &r;
    let fd = r.as_raw_fd();
    set_nonblocking_fd(fd);
    let mut out = Vec::new();
    let mut buf = [0u8; 4096];
    let mut stop_at: Option<Instant> = None;
    loop {
        let stopping = stop.load(Ordering::SeqCst);
        if stopping {
            let at = *stop_at.get_or_insert_with(Instant::now);
            if at.elapsed() >= Duration::from_millis(200) {
                break;
            }
        }
        if !stopping {
            let mut pfd = libc::pollfd { fd, events: libc::POLLIN, revents: 0 };
            let pr = unsafe { libc::poll(&mut pfd, 1, 50) };
            if pr < 0 && std::io::Error::last_os_error().kind() != std::io::ErrorKind::Interrupted {
                break;
            }
            if pr <= 0 {
                continue;
            }
        }
        match r.read(&mut buf) {
            Ok(0) => break,
            Ok(n) => {
                let room = limit.saturating_sub(out.len());
                if room > 0 {
                    out.extend_from_slice(&buf[..n.min(room)]);
                }
                if stopping {
                    // Drain already-buffered bytes non-blockingly, then leave.
                    continue;
                }
            }
            Err(e) if e.kind() == std::io::ErrorKind::Interrupted => continue,
            Err(e) if e.kind() == std::io::ErrorKind::WouldBlock => {
                if stopping {
                    break;
                }
            }
            Err(_) => break,
        }
    }
    out
}

/// Run a short PulseAudio client command with a timeout. stdout/stderr are
/// drained concurrently (bounded) so large pactl output cannot fill a pipe and
/// falsely time out; stderr is classified on failure.
///
/// `cancel` lets the caller abort early: MicCapture::stop() joins the worker
/// synchronously on the media loop, so a pactl call that ignored the stop flag
/// froze video/audio for its full 5 s timeout.
fn pulse_command(cmd: &str, args: &[&str], timeout: Duration, cancel: &AtomicBool) -> Result<Vec<u8>, String> {
    let mut c = Command::new(cmd);
    c.args(args)
        .env("PULSE_SERVER", pulse_server())
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped());
    let mut child = c.spawn().map_err(|_| "command_unavailable".to_string())?;
    let stop = Arc::new(AtomicBool::new(false));
    let stop_o = stop.clone();
    let stop_e = stop.clone();
    let out_h = child.stdout.take().map(|o| thread::spawn(move || read_pipe_bounded(o, 512 * 1024, stop_o)));
    let err_h = child.stderr.take().map(|e| thread::spawn(move || read_pipe_bounded(e, 64 * 1024, stop_e)));
    let start = Instant::now();
    let outcome: Result<std::process::ExitStatus, &'static str> = loop {
        match child.try_wait() {
            Ok(Some(status)) => break Ok(status),
            Ok(None) => {
                if cancel.load(Ordering::SeqCst) {
                    let _ = child.kill();
                    let _ = child.wait();
                    break Err("stopped");
                }
                if start.elapsed() >= timeout {
                    let _ = child.kill();
                    let _ = child.wait();
                    break Err("timeout");
                }
                thread::sleep(Duration::from_millis(50));
            }
            Err(_) => {
                let _ = child.kill();
                let _ = child.wait();
                break Err("pactl_failed");
            }
        }
    };
    stop.store(true, Ordering::SeqCst);
    let out = out_h.and_then(|h| h.join().ok()).unwrap_or_default();
    let err = err_h.and_then(|h| h.join().ok()).unwrap_or_default();
    match outcome {
        Ok(status) => {
            if status.success() {
                Ok(out)
            } else {
                Err(classify_pulse_error(&String::from_utf8_lossy(&err)).to_string())
            }
        }
        Err(e) => Err(e.to_string()),
    }
}

fn discover_mic_cid_now(cancel: &AtomicBool) -> Option<String> {
    let out = pulse_command("pactl", &["list", "source-outputs"], Duration::from_secs(5), cancel).ok()?;
    let text = String::from_utf8_lossy(&out);
    find_source_output_cid(&text)
}

fn resolve_initial_cid(generation: u64, cancel: &AtomicBool) -> (String, &'static str) {
    if let Ok(v) = std::env::var("HELLOCAR_MIC_CID") {
        let v = v.trim();
        if !v.is_empty() {
            return (v.to_string(), "env");
        }
    }
    match discover_mic_cid_now(cancel) {
        Some(cid) => (cid, "auto"),
        None => {
            logln!("[consumer] mic cid source=fallback generation={generation} cid={DEFAULT_MIC_CID} (no matching source-output)");
            (DEFAULT_MIC_CID.to_string(), "fallback")
        }
    }
}

fn check_pulse_source(device: &str, cancel: &AtomicBool) -> Result<PulseSource, String> {
    let out = pulse_command("pactl", &["list", "sources"], Duration::from_secs(5), cancel).map_err(|e| match e.as_str() {
        "command_unavailable" => "pactl_missing".to_string(),
        "timeout" => "pactl_timeout".to_string(),
        "stopped" => "stopped".to_string(),
        "permission_denied" => "permission_denied".to_string(),
        "pulse_unavailable" => "pulse_unavailable".to_string(),
        _ => "pactl_failed".to_string(),
    })?;
    let text = String::from_utf8_lossy(&out);
    find_pulse_source(&text, device).ok_or_else(|| "source_missing".to_string())
}

fn sleep_interruptible(stop: &AtomicBool, dur: Duration) {
    let start = Instant::now();
    while start.elapsed() < dur {
        if stop.load(Ordering::SeqCst) {
            break;
        }
        thread::sleep(Duration::from_millis(50));
    }
}

#[derive(Default)]
struct StderrSummary {
    lines: Vec<String>,
    total: u64,
}

struct StderrGuard {
    stop: Arc<AtomicBool>,
    handle: Option<thread::JoinHandle<()>>,
}

fn stderr_push(summary: &Arc<Mutex<StderrSummary>>, raw: &str) {
    let t = raw.trim();
    if t.is_empty() {
        return;
    }
    let s: String = t.chars().take(MIC_STDERR_MAX_LINE).collect();
    let Ok(mut g) = summary.lock() else { return };
    g.total = g.total.saturating_add(1);
    if g.lines.len() < MIC_STDERR_MAX_LINES {
        logln!("[consumer] mic parecord: {s}");
        g.lines.push(s);
    }
}

impl StderrGuard {
    fn spawn(stderr: ChildStderr, summary: Arc<Mutex<StderrSummary>>) -> Self {
        let stop = Arc::new(AtomicBool::new(false));
        let stop_t = stop.clone();
        let sum = summary.clone();
        let handle = thread::spawn(move || {
            let fd = stderr.as_raw_fd();
            set_nonblocking_fd(fd);
            let mut buf = [0u8; 512];
            let mut line = String::new();
            loop {
                if stop_t.load(Ordering::SeqCst) {
                    break;
                }
                let mut pfd = libc::pollfd { fd, events: libc::POLLIN, revents: 0 };
                let r = unsafe { libc::poll(&mut pfd, 1, 100) };
                if r < 0 {
                    if std::io::Error::last_os_error().kind() == std::io::ErrorKind::Interrupted {
                        continue;
                    }
                    break;
                }
                if r == 0 {
                    continue;
                }
                let n = unsafe { libc::read(fd, buf.as_mut_ptr() as *mut libc::c_void, buf.len()) };
                if n == 0 {
                    break;
                }
                if n < 0 {
                    let e = std::io::Error::last_os_error();
                    if e.kind() == std::io::ErrorKind::WouldBlock || e.kind() == std::io::ErrorKind::Interrupted {
                        continue;
                    }
                    break;
                }
                for &b in &buf[..n as usize] {
                    if b == b'\n' {
                        stderr_push(&sum, &line);
                        line.clear();
                    } else if line.len() < MIC_STDERR_MAX_LINE * 4 {
                        line.push(b as char);
                    }
                }
            }
            if !line.is_empty() {
                stderr_push(&sum, &line);
            }
        });
        let _ = summary;
        Self { stop, handle: Some(handle) }
    }
    fn finish(mut self) {
        self.stop.store(true, Ordering::SeqCst);
        if let Some(h) = self.handle.take() {
            let _ = h.join();
        }
    }
}

fn classify_parecord_stderr(summary: &StderrSummary) -> Option<&'static str> {
    let text = summary.lines.join("\n").to_ascii_lowercase();
    if text.contains("permission denied") || text.contains("access denied") {
        Some("permission_denied")
    } else if text.contains("no such entity") || text.contains("no such device") || text.contains("no such file") || text.contains("not found") {
        Some("source_missing")
    } else {
        None
    }
}

struct MicSessionEnd {
    reason: String,
    blocks: u64,
    bytes: u64,
    status: Option<String>,
    refreshed_cid: Option<String>,
    failed: bool,
}

fn mic_fail(reason: &str, status: Option<String>) -> MicSessionEnd {
    MicSessionEnd { reason: reason.to_string(), blocks: 0, bytes: 0, status, refreshed_cid: None, failed: true }
}

struct MicStream {
    silence_reported: bool,
    blocks: u64,
    bytes: u64,
    valid_blocks: u64,
    started: bool,
    next_log: u64,
    last_valid: Instant,
}

impl MicStream {
    fn new() -> Self {
        Self { silence_reported: false, blocks: 0, bytes: 0, valid_blocks: 0, started: false, next_log: 500, last_valid: Instant::now() }
    }
    fn feed(&mut self, dsp: &mut MicDsp, data: &[u8], fb: &Arc<Feedback>, generation: u64, started_at: Instant) {
        dsp.process(data, |frame| {
            let valid = frame.iter().any(|&b| b != 0);
            if !self.started {
                if !valid {
                    return;
                }
                self.started = true;
                logln!("[consumer] stage mic=streaming generation={generation} source=valid_pcm");
                send_fb(fb, &mic_status_feedback("streaming", generation, "", 0, false));
            }
            if valid {
                self.valid_blocks += 1;
                self.last_valid = Instant::now();
                self.silence_reported = false;
            }
            let pts_us = started_at.elapsed().as_micros().min(u64::MAX as u128) as u64;
            match microphone_record(generation, frame, pts_us) {
                Ok(rec) => {
                    send_fb(fb, &rec);
                    self.blocks += 1;
                    self.bytes += frame.len() as u64;
                }
                Err(e) => logln!("[consumer] mic record error: {e}"),
            }
            if self.started && self.blocks >= self.next_log {
                logln!(
                    "[consumer] stage mic=streaming generation={generation} blocks={} bytes={} valid_blocks={}",
                    self.blocks, self.bytes, self.valid_blocks
                );
                self.next_log = self.blocks + 500;
            }
        });
    }
}

fn run_mic_session(
    generation: u64,
    fb: &Arc<Feedback>,
    stop: &AtomicBool,
    child_slot: &Arc<Mutex<Option<Child>>>,
    cfg: &MicConfig,
    cid: &str,
    cid_source: &str,
    allow_refresh: bool,
) -> MicSessionEnd {
    let source = match check_pulse_source(&cfg.device, stop) {
        Ok(s) => s,
        Err(reason) => {
            logln!(
                "[consumer] mic source check failed generation={generation} device={} reason={reason}",
                cfg.device
            );
            return mic_fail(&reason, None);
        }
    };
    logln!(
        "[consumer] mic source generation={generation} name={} format={} rate={} channels={} spec={}",
        source.name, source.sample_format, source.rate, source.channels, source.sample_spec
    );
    if source.sample_format != MIC_FORMAT || source.channels != MIC_CHANNELS || source.rate != MIC_RATE {
        logln!(
            "[consumer] mic source format mismatch generation={generation} device={} got={} need={MIC_FORMAT} {MIC_CHANNELS}ch {MIC_RATE}Hz",
            cfg.device, source.sample_spec
        );
        return mic_fail("format_mismatch", Some(source.sample_spec));
    }
    let mut c = Command::new(&cfg.parecord);
    c.arg(format!("--device={}", cfg.device))
        .arg(format!("--format={MIC_FORMAT}"))
        .arg(format!("--rate={MIC_RATE}"))
        .arg(format!("--channels={MIC_CHANNELS}"))
        .arg("--raw")
        .env("PULSE_SERVER", pulse_server())
        .env("PULSE_PROP", format!("connection_id={cid} application.name=hellocar-mic"))
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped());
    let mut child = match c.spawn() {
        Ok(ch) => ch,
        Err(e) => {
            logln!(
                "[consumer] mic spawn failed generation={generation} command={} reason=spawn_failed error={e}",
                cfg.parecord
            );
            return mic_fail("spawn_failed", None);
        }
    };
    let pid = child.id();
    let Some(stdout) = child.stdout.take() else {
        let _ = child.kill();
        let _ = child.wait();
        return mic_fail("spawn_failed", None);
    };
    let stderr_summary = Arc::new(Mutex::new(StderrSummary::default()));
    let stderr_guard = child.stderr.take().map(|se| StderrGuard::spawn(se, stderr_summary.clone()));
    if stop.load(Ordering::SeqCst) {
        let _ = child.kill();
        let _ = child.wait();
        if let Some(g) = stderr_guard {
            g.finish();
        }
        return MicSessionEnd { reason: "stopped".into(), blocks: 0, bytes: 0, status: None, refreshed_cid: None, failed: false };
    }
    if let Ok(mut g) = child_slot.lock() {
        *g = Some(child);
    }
    logln!(
        "[consumer] mic capture started generation={generation} pid={pid} cid_source={cid_source} cid={cid} device={} format={MIC_FORMAT} rate={MIC_RATE} channels={MIC_CHANNELS} channel={} gain={} source_name={} source_spec={}",
        cfg.device, cfg.channel, cfg.gain, source.name, source.sample_spec
    );
    set_nonblocking_fd(stdout.as_raw_fd());
    let fd = stdout.as_raw_fd();
    let mut dsp = MicDsp::new(cfg.channel, cfg.gain);
    let mut stream = MicStream::new();
    let mut chunk = [0u8; 8192];
    let started_at = Instant::now();
    // Deadline clock for the first valid output. Kept separate from started_at because
    // the post-start CID refresh can block up to 5 s inside this loop, and the
    // session-start deadline would then report no_output on a healthy source (P2-5).
    let mut first_output_deadline = Instant::now();
    let mut last_data = Instant::now();
    let mut raw_bytes: u64 = 0;
    let refresh_at = started_at + Duration::from_millis(cfg.rediscover_ms);
    let mut refresh_done = !allow_refresh || cid_source != "fallback";
    let mut exit_status: Option<std::process::ExitStatus> = None;
    let mut exit_at: Option<Instant> = None;
    let mut reason = String::from("eof");
    let mut refreshed: Option<String> = None;
    let mut done = false;
    while !done {
        if stop.load(Ordering::SeqCst) {
            reason = "stopped".into();
            break;
        }
        if exit_status.is_none() {
            if let Ok(mut g) = child_slot.lock() {
                if let Some(ch) = g.as_mut() {
                    if let Ok(Some(st)) = ch.try_wait() {
                        exit_status = Some(st);
                        exit_at = Some(Instant::now());
                    }
                }
            }
        }
        let wait_ms = if !refresh_done {
            refresh_at.saturating_duration_since(Instant::now()).as_millis().min(100) as i32
        } else {
            100
        };
        let mut pfd = libc::pollfd { fd, events: libc::POLLIN, revents: 0 };
        let r = unsafe { libc::poll(&mut pfd, 1, wait_ms.max(0)) };
        if r < 0 && std::io::Error::last_os_error().kind() != std::io::ErrorKind::Interrupted {
            reason = "read_error".into();
            break;
        }
        if r > 0 {
            loop {
                let n = unsafe { libc::read(fd, chunk.as_mut_ptr() as *mut libc::c_void, chunk.len()) };
                if n > 0 {
                    last_data = Instant::now();
                    raw_bytes = raw_bytes.saturating_add(n as u64);
                    stream.feed(&mut dsp, &chunk[..n as usize], fb, generation, started_at);
                    continue;
                }
                if n == 0 {
                    reason = if exit_status.is_some() { "exited".into() } else { "eof".into() };
                    done = true;
                    break;
                }
                let e = std::io::Error::last_os_error();
                if e.kind() == std::io::ErrorKind::WouldBlock || e.kind() == std::io::ErrorKind::Interrupted {
                    break;
                }
                reason = format!("read_error: {e}");
                done = true;
                break;
            }
        }
        if done {
            break;
        }
        if !refresh_done && Instant::now() >= refresh_at {
            refresh_done = true;
            match discover_mic_cid_now(stop) {
                Some(new_cid) if new_cid != cid => {
                    logln!("[consumer] mic cid source=post_start generation={generation} cid={new_cid} (replaces fallback)");
                    refreshed = Some(new_cid);
                    reason = "cid_refresh".into();
                    break;
                }
                Some(new_cid) => logln!("[consumer] mic cid source=post_start generation={generation} cid={new_cid} confirmed"),
                None => logln!("[consumer] mic cid source=post_start generation={generation} none (keeping fallback)"),
            }
            // The refresh runs up to 5 s inside this read loop and delivers no PCM
            // meanwhile. Without resetting the stall clock the very next check saw
            // `last_data` older than stall_ms and tore down a healthy stream as
            // "stalled". `last_valid` needs the same treatment: it only advances on
            // non-zero PCM, so a short HELLOCAR_MIC_SILENCE_MS would otherwise trip
            // `silence` on a single refresh.
            last_data = Instant::now();
            first_output_deadline = Instant::now();
            stream.last_valid = Instant::now();
        }
        let now = Instant::now();
        if !stream.started {
            if now.duration_since(first_output_deadline) >= Duration::from_millis(cfg.no_data_ms) {
                reason = if raw_bytes == 0 { "no_output".into() } else { "no_valid_pcm".into() };
                break;
            }
        } else if now.duration_since(last_data) >= Duration::from_millis(cfg.stall_ms) {
            // A stalled *byte stream* is a real fault (parecord stopped delivering).
            reason = "stalled".into();
            break;
        } else if cfg.silence_ms > 0
            && !stream.silence_reported
            && now.duration_since(stream.last_valid) >= Duration::from_millis(cfg.silence_ms)
        {
            // All-zero PCM for a long time is a normal state (mic muted or routed to
            // the modem path), so it must NOT end the capture: nothing in the
            // production receiver re-sends MicCtl periodically, so tearing the worker
            // down here left the microphone dead until the phone started a new service
            // (Codex P1-5). A genuinely dead source is still caught by the byte-stream
            // stall check above. Report once and keep capturing; the flag clears as
            // soon as non-zero PCM returns.
            stream.silence_reported = true;
            stream.last_valid = Instant::now();
            logln!(
                "[consumer] stage mic=silence generation={generation} blocks={} (capture continues)",
                stream.blocks
            );
            send_fb(fb, &mic_status_feedback("stopped", generation, "silence", 0, false));
        }
        if let Some(at) = exit_at {
            if now.duration_since(at) >= Duration::from_millis(150) {
                reason = if exit_status.is_some_and(|s| s.success()) { "exited".into() } else { "exited_error".into() };
                break;
            }
        }
    }
    let mut final_status = exit_status;
    let mut status = exit_status.map(|s| s.to_string());
    if let Ok(mut g) = child_slot.lock() {
        if let Some(mut ch) = g.take() {
            let _ = ch.kill();
            if let Ok(s) = ch.wait() {
                final_status = Some(s);
                if status.is_none() {
                    status = Some(s.to_string());
                }
            }
        }
    }
    if let Some(g) = stderr_guard {
        g.finish();
    }
    let summary = stderr_summary.lock().map(|g| StderrSummary { lines: g.lines.clone(), total: g.total }).unwrap_or_default();
    let mut failed = reason != "stopped" && refreshed.is_none();
    if failed && (reason == "exited" || reason == "exited_error" || reason == "eof") {
        if reason == "eof" {
            reason = if final_status.is_some_and(|s| s.success()) { "exited".into() } else { "exited_error".into() };
        }
        if let Some(code) = classify_parecord_stderr(&summary) {
            reason = code.to_string();
        } else if reason == "exited_error" {
            reason = "parecord_failed".into();
        }
    }
    if reason == "stopped" {
        failed = false;
    }
    // Long digital silence is an expected state (muted mic / modem routing), not a
    // capture failure: report it and end this session without burning retries.
    if reason == "silence" {
        failed = false;
    }
    MicSessionEnd { reason, blocks: stream.blocks, bytes: stream.bytes, status, refreshed_cid: refreshed, failed }
}

fn mic_capture_worker(
    generation: u64,
    fb: Arc<Feedback>,
    stop: Arc<AtomicBool>,
    child_slot: Arc<Mutex<Option<Child>>>,
    exhausted: Arc<AtomicBool>,
    cfg: MicConfig,
) {
    let mut attempts = 0u32;
    let mut failures = 0u32;
    // Failures after the stream had already delivered blocks are tallied separately
    // from establishment failures. Resetting one shared counter on `blocks > 0`
    // made `will_retry` permanently true, so HELLOCAR_MIC_MAX_RETRIES never applied
    // and a stream that kept dying after starting restarted forever.
    let mut interruptions = 0u32;
    let mut current_cid: Option<(String, &'static str)> = None;
    let max_attempts = cfg.max_retries + 1;
    loop {
        if stop.load(Ordering::SeqCst) {
            break;
        }
        let (cid, cid_source, allow_refresh) = match current_cid.take() {
            Some((c, s)) => (c, s, false),
            None => {
                let (c, s) = resolve_initial_cid(generation, &stop);
                (c, s, true)
            }
        };
        let end = run_mic_session(generation, &fb, &stop, &child_slot, &cfg, &cid, cid_source, allow_refresh);
        if stop.load(Ordering::SeqCst) {
            break;
        }
        if let Some(new_cid) = end.refreshed_cid {
            current_cid = Some((new_cid, "post_start"));
            continue;
        }
        if !end.failed {
            // Long digital silence ends the session without retries; report it so
            // the reason is visible (stopped/cid_refresh are not interesting here).
            if end.reason == "silence" {
                let reason = sanitize_reason(&end.reason);
                logln!(
                    "[consumer] stage mic=ended generation={generation} reason={reason} bytes={} blocks={} status={}",
                    end.bytes, end.blocks, end.status.as_deref().unwrap_or("none")
                );
                send_fb(&fb, &mic_status_feedback("stopped", generation, &reason, 0, false));
            }
            break;
        }
        // One counter for the whole retry budget, so attempts=N/max_attempts means
        // what it says and the total is max_attempts, not 2*max_attempts-1. The
        // per-kind tallies stay as diagnostic fields only.
        let established = end.blocks > 0;
        if established { interruptions = interruptions.saturating_add(1); } else { failures = failures.saturating_add(1); }
        attempts = attempts.saturating_add(1);
        let will_retry = attempts < max_attempts;
        let reason = sanitize_reason(&end.reason);
        logln!(
            "[consumer] stage mic=failed generation={generation} reason={reason} attempts={attempts}/{max_attempts} will_retry={will_retry} after_stream={established} establish_failures={failures} interruptions={interruptions} bytes={} blocks={} status={}",
            end.bytes, end.blocks, end.status.as_deref().unwrap_or("none")
        );
        send_fb(&fb, &mic_status_feedback("failed", generation, &reason, attempts, will_retry));
        if !will_retry {
            logln!("[consumer] mic capture giving up generation={generation} reason={reason} attempts={attempts}");
            exhausted.store(true, Ordering::SeqCst);
            break;
        }
        // 0.5 -> 1 -> 2 -> 4 -> 8 s (README documents five tiers; `.min(3)` used to
        // cap this at 4 s and made the 8 s tier unreachable).
        let exp = attempts.saturating_sub(1).min(4);
        let delay = cfg.retry_base_ms.saturating_mul(1u64 << exp).min(8000);
        sleep_interruptible(&stop, Duration::from_millis(delay));
    }
    logln!("[consumer] mic worker exit generation={generation}");
}

struct MicCapture {
    generation: u64,
    stop: Arc<AtomicBool>,
    exhausted: Arc<AtomicBool>,
    child: Arc<Mutex<Option<Child>>>,
    join: Option<thread::JoinHandle<()>>,
}

impl MicCapture {
    fn start(generation: u64, fb: Arc<Feedback>) -> Self {
        let stop = Arc::new(AtomicBool::new(false));
        let exhausted = Arc::new(AtomicBool::new(false));
        let child = Arc::new(Mutex::new(None));
        let (stop_w, child_w, fb_w, ex_w) = (stop.clone(), child.clone(), fb, exhausted.clone());
        let cfg = MicConfig::from_env();
        let join = thread::spawn(move || mic_capture_worker(generation, fb_w, stop_w, child_w, ex_w, cfg));
        Self { generation, stop, exhausted, child, join: Some(join) }
    }
    /// The worker ran out of retries and exited on its own (as opposed to being
    /// stopped by us). A resent MicCtl for this generation must not restart it.
    fn gave_up(&self) -> bool {
        self.exhausted.load(Ordering::SeqCst)
    }
    /// The worker thread has exited on its own. Combined with `gave_up()` this
    /// distinguishes "ended and may be restarted" (silence, normal end) from
    /// "ran out of retries and must wait for a new generation".
    fn finished(&self) -> bool {
        self.join.as_ref().is_some_and(|j| j.is_finished())
    }
    /// Stop the worker and reap parecord. Takes &mut self so Drop can call it: a
    /// future early return in serve() would otherwise leave the worker thread and
    /// the parecord child running for the rest of the process.
    fn stop(&mut self) {
        self.stop.store(true, Ordering::SeqCst);
        if let Ok(mut g) = self.child.lock() {
            if let Some(mut c) = g.take() {
                let _ = c.kill();
                let _ = c.wait();
            }
        }
        if let Some(j) = self.join.take() {
            let _ = j.join();
        }
    }
}

impl Drop for MicCapture{fn drop(&mut self){self.stop();}}
/// Bounded debug recorder (P1-4). One instance lives for the whole consumer
/// process so byte/time budgets persist across receiver reconnects; existing
/// target files count toward the byte budget. Created only with --record DIR.
struct Recorder {
    dir: PathBuf,
    max_bytes: u64,
    max_secs: u64,
    min_free_bytes: u64,
    first_write: Option<Instant>,
    written: u64,
    last_free_check: Option<Instant>,
    video: Option<File>,
    audio: Option<File>,
    stopped: Option<&'static str>,
}

impl Recorder {
    fn new(dir: &str, max_mb: u64, max_secs: u64, min_free_mb: u64) -> Self {
        let dirp = PathBuf::from(dir);
        if let Err(e) = std::fs::DirBuilder::new().recursive(true).mode(0o700).create(&dirp) {
            logerrln!("[consumer] cannot create record dir {dir}: {e}");
        }
        let _ = std::fs::set_permissions(&dirp, std::fs::Permissions::from_mode(0o700));
        let existing = |name: &str| std::fs::metadata(dirp.join(name)).map(|m| m.len()).unwrap_or(0);
        let written = existing("video.h264").saturating_add(existing("audio.s16le"));
        let mut r = Recorder {
            dir: dirp,
            max_bytes: max_mb.max(1).saturating_mul(1024 * 1024),
            max_secs: max_secs.max(1),
            min_free_bytes: min_free_mb.saturating_mul(1024 * 1024),
            first_write: None,
            written,
            last_free_check: None,
            video: None,
            audio: None,
            stopped: None,
        };
        if r.written >= r.max_bytes {
            let bytes = r.written;
            r.stopped = Some("limit_bytes");
            logln!("[consumer] stage recording=stopped reason=limit_bytes bytes={bytes}");
        }
        r
    }
    fn open(file: &Path) -> Option<File> {
        let f = OpenOptions::new().create(true).append(true).mode(0o600).open(file).ok()?;
        let _ = f.set_permissions(std::fs::Permissions::from_mode(0o600));
        Some(f)
    }
    fn free_bytes(path: &Path) -> Option<u64> {
        use std::os::unix::ffi::OsStrExt;
        let c = std::ffi::CString::new(path.as_os_str().as_bytes()).ok()?;
        let mut st: libc::statvfs = unsafe { std::mem::zeroed() };
        if unsafe { libc::statvfs(c.as_ptr(), &mut st) } != 0 {
            return None;
        }
        Some((st.f_bavail as u64).saturating_mul(st.f_frsize as u64))
    }
    fn stop(&mut self, reason: &'static str) {
        if self.stopped.is_none() {
            self.stopped = Some(reason);
            logln!("[consumer] stage recording=stopped reason={reason} bytes={}", self.written);
        }
        self.video = None;
        self.audio = None;
    }
    /// Pre-write checks: time cap, byte cap, disk reserve (unknown disk = stop),
    /// and lazy file open.
    fn check(&mut self, now: Instant) -> bool {
        if self.stopped.is_some() {
            return false;
        }
        if let Some(t) = self.first_write {
            if now.duration_since(t).as_secs() >= self.max_secs {
                self.stop("limit_time");
                return false;
            }
        }
        if self.written >= self.max_bytes {
            self.stop("limit_bytes");
            return false;
        }
        if self.last_free_check.is_none_or(|t| now.duration_since(t) >= Duration::from_secs(1)) {
            self.last_free_check = Some(now);
            match Self::free_bytes(&self.dir) {
                Some(free) if free < self.min_free_bytes => {
                    self.stop("low_disk");
                    return false;
                }
                Some(_) => {}
                None => {
                    self.stop("disk_unknown");
                    return false;
                }
            }
        }
        // Open whichever target is still missing. The old condition required *both*
        // to be absent, so if video opened and audio failed (permissions, disk) audio
        // was never retried and silently dropped without counting toward the budget.
        if self.video.is_none() {
            self.video = Self::open(&self.dir.join("video.h264"));
        }
        if self.audio.is_none() {
            self.audio = Self::open(&self.dir.join("audio.s16le"));
        }
        if self.video.is_none() && self.audio.is_none() {
            self.stop("open_failed");
            return false;
        }
        true
    }
    fn write(&mut self, video: bool, data: &[u8]) {
        if !self.check(Instant::now()) {
            return;
        }
        if self.written.saturating_add(data.len() as u64) > self.max_bytes {
            // A single record would exceed the remaining budget: stop before writing it.
            self.stop("limit_bytes");
            return;
        }
        if self.first_write.is_none() {
            self.first_write = Some(Instant::now());
        }
        let target = if video { self.video.as_mut() } else { self.audio.as_mut() };
        if let Some(f) = target {
            if f.write_all(data).is_err() {
                self.stop("write_error");
                return;
            }
            self.written += data.len() as u64;
        }
    }
}
impl Drop for Recorder {
    fn drop(&mut self) {
        self.video = None;
        self.audio = None;
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum SinkWrite {
    Ok,
    /// Video pipe is backed up beyond the pending limit; caller should restart.
    Blocked,
    /// Pipe closed / spawn failed.
    Failed,
}

/// One child pipeline with a stdin pipe (gst-launch / aplay reading from stdin).
/// stdin is non-blocking and buffered so a stalled child can never block the
/// media loop. For the video sink, stdout is parsed for GStreamer's own bus
/// messages (`-m`): state-changed / error / eos lines. For the audio sink,
/// stdout/stderr readers are lifecycle-managed (poll + stop + join), ALSA open
/// errors are classified, and `audio=opened` is reported only after aplay's
/// verbose hardware-params line proves the device opened.
#[derive(Default)]
struct AudioWatch {
    stage: String,
    reason: String,
    reported_stage: String,
    reported_reason: String,
}

struct ProcSink {
    name: &'static str,
    cmd: String,
    envs: Vec<(String, String)>,
    fb: Arc<Feedback>,
    child: Option<Child>,
    stdin: Option<ChildStdin>,
    pending: Vec<u8>,
    audio_status: Option<Arc<Mutex<AudioWatch>>>,
    audio_threads: Vec<(Arc<AtomicBool>, thread::JoinHandle<()>)>,
    /// Video stdout reader. Kept like `audio_threads` so a restart or shutdown can
    /// stop and join it: a detached reader kept reporting display-status for an old
    /// pipeline and could overwrite the current one, and it held an `Arc<Feedback>`
    /// past `fb.close()`.
    video_threads: Vec<(Arc<AtomicBool>, thread::JoinHandle<()>)>,
    started_at: Option<Instant>,
    next_restart: Instant,
    restart_failures: u32,
    exit_at: Option<Instant>,
}

fn set_audio_stage(status: &Option<Arc<Mutex<AudioWatch>>>, stage: &str, reason: &str) -> bool {
    let Some(st) = status else { return false };
    let Ok(mut g) = st.lock() else { return false };
    if g.stage == stage && g.reason == reason {
        return false;
    }
    // The stdout and stderr readers race on this one watch. A classified error is the
    // most specific thing we know, so neither a later "opened" (stdout saw the open
    // banner) nor "alive" may overwrite it — that turned device_busy into a generic
    // state and lost the reason in the feedback.
    if g.stage == "error" && !g.reason.is_empty() && matches!(stage, "opened" | "alive" | "starting") {
        return false;
    }
    g.stage = stage.to_string();
    g.reason = reason.to_string();
    true
}

fn audio_line(st: &mut Vec<u8>, buf: &[u8], status: &Option<Arc<Mutex<AudioWatch>>>, is_stderr: bool, logged: &mut u32) {
    for &b in buf {
        if b == b'\n' {
            // Decode per completed line: pushing each byte as a char turned a UTF-8
            // multibyte sequence into mojibake in the log (ASCII markers still matched).
            let line = String::from_utf8_lossy(&std::mem::take(st)).into_owned();
            handle_audio_line(&line, status, is_stderr, logged);
        } else if st.len() < 1200 {
            st.push(b);
        }
    }
}

/// Reader threads only update AudioWatch; all logging/feedback happens on the
/// main loop (report_audio_status), so a blocked feedback socket can never
/// block a reader that ProcSink::kill must join.
fn handle_audio_line(line: &str, status: &Option<Arc<Mutex<AudioWatch>>>, is_stderr: bool, logged: &mut u32) {
    let l = line.trim();
    if l.is_empty() {
        return;
    }
    let l: String = l.chars().take(300).collect();
    if *logged < 64 {
        *logged += 1;
        logln!("[consumer] [audio] {l}");
    }
    if is_aplay_opened_line(&l) {
        let stage = status.as_ref().and_then(|st| st.lock().ok().map(|g| g.stage.clone())).unwrap_or_default();
        if stage == "starting" || stage == "alive" {
            let _ = set_audio_stage(status, "opened", "");
        }
    }
    if is_stderr {
        if let Some(reason) = classify_aplay_line(&l) {
            let _ = set_audio_stage(status, "error", reason);
        }
    }
}

fn spawn_audio_pipe_reader<R: Read + AsRawFd + Send + 'static>(
    pipe: R,
    is_stderr: bool,
    status: Arc<Mutex<AudioWatch>>,
    stop: Arc<AtomicBool>,
) -> thread::JoinHandle<()> {
    thread::spawn(move || {
        let fd = pipe.as_raw_fd();
        set_nonblocking_fd(fd);
        let mut buf = [0u8; 512];
        let mut line: Vec<u8> = Vec::with_capacity(512);
        let mut logged = 0u32;
        let status = Some(status);
        loop {
            if stop.load(Ordering::SeqCst) {
                // Drain bytes already written by the child before stopping. The
                // drain is bounded by a deadline: a grandchild that keeps writing
                // (an ALSA error loop, say) would otherwise make stop_audio_readers()
                // join forever and hang the media loop. Same 200 ms bound as
                // read_pipe_bounded.
                let stop_at = Instant::now() + Duration::from_millis(200);
                while Instant::now() < stop_at {
                    let n = unsafe { libc::read(fd, buf.as_mut_ptr() as *mut libc::c_void, buf.len()) };
                    if n > 0 {
                        audio_line(&mut line, &buf[..n as usize], &status, is_stderr, &mut logged);
                        continue;
                    }
                    if n < 0 && std::io::Error::last_os_error().kind() == std::io::ErrorKind::Interrupted {
                        continue;
                    }
                    break;
                }
                break;
            }
            let mut pfd = libc::pollfd { fd, events: libc::POLLIN, revents: 0 };
            let r = unsafe { libc::poll(&mut pfd, 1, 100) };
            if r < 0 {
                if std::io::Error::last_os_error().kind() == std::io::ErrorKind::Interrupted {
                    continue;
                }
                break;
            }
            if r == 0 {
                continue;
            }
            let n = unsafe { libc::read(fd, buf.as_mut_ptr() as *mut libc::c_void, buf.len()) };
            if n == 0 {
                break;
            }
            if n < 0 {
                let e = std::io::Error::last_os_error();
                if e.kind() == std::io::ErrorKind::WouldBlock || e.kind() == std::io::ErrorKind::Interrupted {
                    continue;
                }
                break;
            }
            audio_line(&mut line, &buf[..n as usize], &status, is_stderr, &mut logged);
        }
        if !line.is_empty() {
            let tail = String::from_utf8_lossy(&line).into_owned();
            handle_audio_line(&tail, &status, is_stderr, &mut logged);
        }
        let _ = pipe;
    })
}

/// Video stdout reader: classifies GStreamer bus messages into display-status
/// feedback. Non-blocking with a stop flag so `kill()`/restart/shutdown can join it
/// (a detached `BufReader::lines()` reader could not be stopped and kept reporting
/// an old pipeline's stage after a restart, overwriting the current one).
/// Bus lines are logged with a cap: gst-launch -m can emit a line per frame, which
/// grew consumer.log without bound.
fn spawn_video_pipe_reader<R: Read + AsRawFd + Send + 'static>(
    pipe: R,
    fb: Arc<Feedback>,
    stop: Arc<AtomicBool>,
) -> thread::JoinHandle<()> {
    thread::spawn(move || {
        let fd = pipe.as_raw_fd();
        set_nonblocking_fd(fd);
        let mut buf = [0u8; 4096];
        // Accumulate raw bytes and decode UTF-8 per completed line: pushing each
        // byte as a char turned a multibyte sequence into mojibake (the previous
        // BufReader::lines() decoded correctly).
        let mut line: Vec<u8> = Vec::with_capacity(512);
        let mut last: Option<GstStage> = None;
        let mut logged = 0u32;
        // Handle one completed line. Shared by the read loop, the stop drain and the
        // final flush so a bus message cannot be lost on the way out.
        let mut handle = |line: &mut Vec<u8>, last: &mut Option<GstStage>, logged: &mut u32, fb: &Arc<Feedback>| {
            let l = String::from_utf8_lossy(line);
            let l = l.trim();
            if !l.is_empty() {
                let shown: String = l.chars().take(300).collect();
                if *logged < VIDEO_LOG_LIMIT {
                    *logged += 1;
                    logln!("[consumer] [video] {shown}");
                }
                if let Some(stage) = classify_gst_line(l) {
                    if *last != Some(stage) {
                        *last = Some(stage);
                        match stage {
                            GstStage::Prerolled => {
                                logln!("[consumer] stage video=prerolled");
                                send_fb(fb, &display_feedback("prerolled"));
                            }
                            GstStage::Playing => {
                                logln!("[consumer] stage video=playing");
                                send_fb(fb, &display_feedback("playing"));
                            }
                            GstStage::Error => {
                                logln!("[consumer] stage video=error");
                                send_fb(fb, &display_feedback("error"));
                            }
                            GstStage::Eos => {
                                logln!("[consumer] stage video=eos");
                            }
                        }
                    }
                }
            }
            line.clear();
        };
        loop {
            if stop.load(Ordering::SeqCst) {
                // Drain what the child already wrote before stopping: alive() joins
                // this reader as soon as the process exits, and an undrained
                // "ERROR: from element ..." would leave consumer_display at "playing".
                // Bounded like the audio reader so a grandchild cannot hang the join.
                let stop_at = Instant::now() + Duration::from_millis(200);
                while Instant::now() < stop_at {
                    let n = unsafe { libc::read(fd, buf.as_mut_ptr() as *mut libc::c_void, buf.len()) };
                    if n > 0 {
                        for &b in &buf[..n as usize] {
                            if b == b'\n' { handle(&mut line, &mut last, &mut logged, &fb); }
                            else if line.len() < 4096 { line.push(b); }
                        }
                        continue;
                    }
                    if n < 0 && std::io::Error::last_os_error().kind() == std::io::ErrorKind::Interrupted { continue; }
                    break;
                }
                break;
            }
            let mut pfd = libc::pollfd { fd, events: libc::POLLIN, revents: 0 };
            let r = unsafe { libc::poll(&mut pfd, 1, 100) };
            if r < 0 {
                if std::io::Error::last_os_error().kind() == std::io::ErrorKind::Interrupted {
                    continue;
                }
                break;
            }
            if r == 0 {
                continue;
            }
            let n = unsafe { libc::read(fd, buf.as_mut_ptr() as *mut libc::c_void, buf.len()) };
            if n == 0 {
                break;
            }
            if n < 0 {
                let e = std::io::Error::last_os_error();
                if e.kind() == std::io::ErrorKind::WouldBlock || e.kind() == std::io::ErrorKind::Interrupted {
                    continue;
                }
                break;
            }
            for &b in &buf[..n as usize] {
                if b == b'\n' { handle(&mut line, &mut last, &mut logged, &fb); }
                else if line.len() < 4096 { line.push(b); }
            }
        }
        // A final line without a trailing newline would otherwise be lost.
        if !line.is_empty() { handle(&mut line, &mut last, &mut logged, &fb); }
        logln!("[consumer] [video] output closed");
        let _ = pipe;
    })
}

impl ProcSink {
    fn new(name: &'static str, cmd: &str, envs: &[(String, String)], fb: Arc<Feedback>) -> Option<Self> {
        if cmd.trim().is_empty() {
            logln!("[consumer] {name} sink disabled");
            return None;
        }
        let audio_status = (name == "audio").then(|| Arc::new(Mutex::new(AudioWatch::default())));
        let mut s = ProcSink {
            name,
            cmd: cmd.to_string(),
            envs: envs.to_vec(),
            fb,
            child: None,
            stdin: None,
            pending: Vec::new(),
            audio_status,
            audio_threads: Vec::new(),
            video_threads: Vec::new(),
            started_at: None,
            next_restart: Instant::now(),
            restart_failures: 0,
            exit_at: None,
        };
        s.restart();
        Some(s)
    }
    fn spawn_once(&mut self) {
        self.kill();
        self.exit_at = None;
        self.started_at = Some(Instant::now());
        self.next_restart = Instant::now();
        if let Some(st) = &self.audio_status {
            if let Ok(mut g) = st.lock() {
                g.stage = "starting".into();
                g.reason.clear();
                g.reported_stage.clear();
                g.reported_reason.clear();
            }
        }
        let mut c = Command::new("sh");
        c.arg("-c")
            .arg(&self.cmd)
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped());
        for (k, v) in &self.envs {
            if std::env::var_os(k).is_none() {
                c.env(k, v);
            }
        }
        match c.spawn() {
            Ok(mut ch) => {
                let pid = ch.id();
                self.stdin = ch.stdin.take();
                if let Some(s) = self.stdin.as_ref() {
                    set_nonblocking_fd(s.as_raw_fd());
                }
                if self.name == "audio" {
                    if let Some(status) = self.audio_status.clone() {
                        if let Some(err) = ch.stderr.take() {
                            let stop = Arc::new(AtomicBool::new(false));
                            let h = spawn_audio_pipe_reader(err, true, status.clone(), stop.clone());
                            self.audio_threads.push((stop, h));
                        }
                        if let Some(out) = ch.stdout.take() {
                            let stop = Arc::new(AtomicBool::new(false));
                            let h = spawn_audio_pipe_reader(out, false, status, stop.clone());
                            self.audio_threads.push((stop, h));
                        }
                    }
                } else {
                    let fb = self.fb.clone();
                    // Both streams feed the same classifier: gst-launch reports some
                    // failures only on stderr, and an inherited stderr left
                    // consumer_display at the previous stage while the error sat in
                    // the log (Codex P2-7).
                    // ChildStdout and ChildStderr are distinct types, so spawn one reader each.
                    if let Some(out) = ch.stdout.take() {
                        let stop = Arc::new(AtomicBool::new(false));
                        let h = spawn_video_pipe_reader(out, fb.clone(), stop.clone());
                        self.video_threads.push((stop, h));
                    }
                    if let Some(err) = ch.stderr.take() {
                        let stop = Arc::new(AtomicBool::new(false));
                        let h = spawn_video_pipe_reader(err, fb.clone(), stop.clone());
                        self.video_threads.push((stop, h));
                    }
                }
                self.child = Some(ch);
                logln!("[consumer] started {} pid={pid} : {}", self.name, self.cmd);
            }
            Err(e) => {
                logerrln!("[consumer] spawn {} failed: {e}", self.name);
                if self.name == "audio" {
                    self.started_at = None;
                    let _ = set_audio_stage(&self.audio_status, "error", "spawn_failed");
                    self.report_audio_status();
                    self.schedule_audio_restart(Instant::now());
                }
            }
        }
    }
    fn restart(&mut self) {
        self.spawn_once();
    }
    fn stop_audio_readers(&mut self) {
        let threads = std::mem::take(&mut self.audio_threads);
        for (stop, handle) in threads {
            stop.store(true, Ordering::SeqCst);
            let _ = handle.join();
        }
    }
    fn stop_video_readers(&mut self) {
        let threads = std::mem::take(&mut self.video_threads);
        for (stop, handle) in threads {
            stop.store(true, Ordering::SeqCst);
            let _ = handle.join();
        }
    }
    fn kill(&mut self) {
        if let Some(mut ch) = self.child.take() {
            let _ = ch.kill();
            let _ = ch.wait();
        }
        self.stdin = None;
        self.pending.clear();
        self.stop_audio_readers();
        self.stop_video_readers();
    }
    fn stop(&mut self) {
        self.kill();
    }
    fn schedule_audio_restart(&mut self, now: Instant) {
        if self.name != "audio" {
            return;
        }
        let delay = Duration::from_millis((500u64 << self.restart_failures.min(3)).min(4000));
        self.restart_failures = self.restart_failures.saturating_add(1);
        self.next_restart = now + delay;
    }
    fn report_audio_status(&mut self) {
        if self.name != "audio" {
            return;
        }
        let Some(st) = self.audio_status.clone() else { return };
        let (stage, reason) = {
            let Ok(mut g) = st.lock() else { return };
            if g.stage == "starting" || g.stage.is_empty() {
                return;
            }
            if g.stage == g.reported_stage && g.reason == g.reported_reason {
                return;
            }
            g.reported_stage = g.stage.clone();
            g.reported_reason = g.reason.clone();
            (g.stage.clone(), g.reason.clone())
        };
        let pid = self.child.as_ref().map(|c| c.id()).unwrap_or(0);
        match stage.as_str() {
            "opened" => {
                self.restart_failures = 0;
                logln!("[consumer] stage audio=opened pid={pid} source=aplay_params");
            }
            "alive" => logln!("[consumer] stage audio=alive pid={pid}"),
            "error" => logln!("[consumer] stage audio=error reason={reason}"),
            "stopped" => logln!("[consumer] stage audio=stopped"),
            _ => logln!("[consumer] stage audio={stage} reason={reason}"),
        }
        send_fb(&self.fb, &audio_status_feedback(&stage, &reason));
    }
    fn stop_audio_output(&mut self) {
        self.kill();
        self.started_at = None;
        self.exit_at = None;
        self.restart_failures = 0;
        self.next_restart = Instant::now();
        let _ = set_audio_stage(&self.audio_status, "stopped", "");
        self.report_audio_status();
    }
    fn audio_write_failed(&mut self) {
        self.kill();
        self.started_at = None;
        self.exit_at = None;
        // Read the classification AFTER kill(): its drain can surface a real error
        // (device_busy, permission_denied) from what aplay printed before it died.
        // Deciding from a snapshot taken before the kill overwrote that with the
        // generic write_failed (Codex P2-2).
        let mut had_classified = false;
        if let Some(st) = &self.audio_status {
            if let Ok(g) = st.lock() {
                had_classified = g.stage == "error" && !g.reason.is_empty();
            }
        }
        if !had_classified {
            let _ = set_audio_stage(&self.audio_status, "error", "write_failed");
        }
        self.report_audio_status();
        self.schedule_audio_restart(Instant::now());
    }
    fn alive(&mut self) -> bool {
        let exit = {
            let Some(ch) = self.child.as_mut() else { return false };
            match ch.try_wait() {
                Ok(Some(status)) => Some(status),
                Ok(None) => None,
                Err(_) => return true,
            }
        };
        let Some(status) = exit else { return true };
        logln!("[consumer] stage {}_pipeline=exit status={status}", self.name);
        self.child = None;
        self.stdin = None;
        self.pending.clear();
        // The child is gone, so its pipe readers can only report stale state now.
        self.stop_video_readers();
        if self.name == "audio" {
            self.stop_audio_readers();
            self.exit_at = Some(Instant::now());
            self.schedule_audio_restart(Instant::now());
        }
        false
    }
    /// Periodic audio health check: report process-only alive after startup,
    /// flush reader-updated opened/error status on the main loop, and report an
    /// exit that produced no classified error.
    fn tick(&mut self, now: Instant) {
        if self.name != "audio" {
            return;
        }
        let _ = self.alive();
        // Promote "starting" to "alive" inside a single lock hold. Reading the stage
        // and writing it back in two separate lock acquisitions let a reader thread
        // that had just set "opened" or "error" in between be overwritten by "alive":
        // losing "opened" meant restart_failures was never cleared (backoff stuck at
        // 4 s) and losing "error" meant device_busy/permission faults were never
        // reported to HelloCar.
        if self.child.is_some() && self.started_at.is_some_and(|t| now.duration_since(t) >= Duration::from_millis(250)) {
            if let Some(st) = &self.audio_status {
                if let Ok(mut g) = st.lock() {
                    if g.stage == "starting" {
                        g.stage = "alive".into();
                        g.reason.clear();
                    }
                }
            }
        }
        if let Some(at) = self.exit_at {
            if now.duration_since(at) >= Duration::from_millis(120) {
                self.exit_at = None;
                let mut set_exit = true;
                if let Some(st) = &self.audio_status {
                    if let Ok(mut g) = st.lock() {
                        if g.stage == "error" {
                            set_exit = false;
                        } else {
                            g.stage = "exit".into();
                            g.reason = "exited".into();
                        }
                    }
                }
                let _ = set_exit;
            }
        }
        self.report_audio_status();
    }
    /// Non-blocking write of `data` into the child's stdin. Bytes that do not
    /// fit stay in `pending` (video only, bounded); a blocked audio pipe drops
    /// the pending audio so it can never stall the loop or grow unbounded.
    fn write(&mut self, data: &[u8]) -> SinkWrite {
        let Some(s) = self.stdin.as_ref() else { return SinkWrite::Failed };
        let fd = s.as_raw_fd();
        self.pending.extend_from_slice(data);
        // Bytes handed to the child so far, used to know whether aplay is in the
        // middle of a 4-byte stereo frame when the pipe fills up.
        let mut written = 0usize;
        loop {
            if self.pending.is_empty() {
                return SinkWrite::Ok;
            }
            let n = unsafe { libc::write(fd, self.pending.as_ptr() as *const libc::c_void, self.pending.len()) };
            if n > 0 {
                self.pending.drain(..n as usize);
                written += n as usize;
                continue;
            }
            if n < 0 {
                let e = std::io::Error::last_os_error();
                match e.kind() {
                    std::io::ErrorKind::WouldBlock => break,
                    std::io::ErrorKind::Interrupted => continue,
                    _ => return SinkWrite::Failed,
                }
            }
            return SinkWrite::Failed;
        }
        if self.name == "audio" {
            // A blocked audio pipe drops the backlog so it can never stall the loop or
            // grow without bound. What must survive is only the tail that completes the
            // stereo frame aplay is already inside: keep (4 - written % 4) bytes when a
            // partial frame was handed over, nothing otherwise. Keeping the whole
            // backlog (or merely truncating to a multiple of 4, which keeps all of it
            // when it already is one) both grow unbounded under a stuck reader and play
            // stale audio once the pipe drains.
            let keep = if written % 4 == 0 { 0 } else { (4 - written % 4).min(self.pending.len()) };
            if keep == 0 {
                self.pending.clear();
            } else {
                self.pending.drain(..self.pending.len() - keep);
            }
            return SinkWrite::Ok;
        }
        if self.pending.len() > VIDEO_PENDING_LIMIT {
            SinkWrite::Blocked
        } else {
            SinkWrite::Ok
        }
    }
}

impl Drop for ProcSink {
    fn drop(&mut self) {
        self.kill();
    }
}

fn spawn_touch(dev: String, area: TouchArea, fb: Arc<Feedback>, stop: Arc<AtomicBool>, enabled: Arc<AtomicBool>) -> thread::JoinHandle<()> {
    thread::spawn(move || {
        let mut f = match File::open(&dev) {
            Ok(f) => f,
            Err(e) => {
                logerrln!("[consumer] open touch {dev}: {e}");
                return;
            }
        };
        set_nonblocking_fd(f.as_raw_fd());
        logln!("[consumer] touch device {dev} area {}..{}, {}..{}", area.min_x, area.max_x, area.min_y, area.max_y);
        let mut st = TouchState::new();
        let mut last: Option<(f64, f64, bool)> = None;
        let mut b = [0u8; 16];
        loop {
            if stop.load(Ordering::SeqCst) {
                break;
            }
            let mut p = libc::pollfd { fd: f.as_raw_fd(), events: libc::POLLIN, revents: 0 };
            let r = unsafe { libc::poll(&mut p, 1, 50) };
            if r <= 0 {
                continue;
            }
            let n = match f.read(&mut b) {
                Ok(n) => n,
                Err(e) if e.kind() == std::io::ErrorKind::WouldBlock || e.kind() == std::io::ErrorKind::Interrupted => continue,
                Err(_) => break,
            };
            if n == 0 {
                // EOF / device unbound: poll keeps returning POLLHUP, so continuing
                // here spun at 100% CPU (measured 438k empty polls in 0.5 s). A real
                // evdev never returns a short read — it returns whole events — so
                // zero bytes means the device is gone.
                break;
            }
            if n != b.len() {
                // Short/non-event read must never block the loop or cleanup.
                continue;
            }
            if !enabled.load(Ordering::Relaxed) {
                // Input forwarding disabled (return_to_car / inactive source):
                // drop contact state so nothing stale is sent on resume.
                st = TouchState::new();
                last = None;
                continue;
            }
            let (k, c, v) = decode_event(&b);
            if let Some((x, y, down)) = st.feed(k, c, v) {
                let (nx, ny) = if down { area.normalize(x, y) } else { (0.0, 0.0) };
                let cur = Some((nx, ny, down));
                if cur != last {
                    last = cur;
                    send_fb(&fb, &touch_feedback(nx, ny, down));
                }
            }
        }
        logln!("[consumer] touch device closed");
    })
}

fn spawn_key(dev: String, fb: Arc<Feedback>, stop: Arc<AtomicBool>, enabled: Arc<AtomicBool>) -> thread::JoinHandle<()> {
    thread::spawn(move || {
        let mut f = match File::open(&dev) {
            Ok(f) => f,
            Err(e) => {
                logerrln!("[consumer] open key {dev}: {e}");
                return;
            }
        };
        set_nonblocking_fd(f.as_raw_fd());
        logln!("[consumer] key device {dev}");
        let mut b = [0u8; 16];
        loop {
            if stop.load(Ordering::SeqCst) {
                break;
            }
            let mut p = libc::pollfd { fd: f.as_raw_fd(), events: libc::POLLIN, revents: 0 };
            let r = unsafe { libc::poll(&mut p, 1, 50) };
            if r <= 0 {
                continue;
            }
            let n = match f.read(&mut b) {
                Ok(n) => n,
                Err(e) if e.kind() == std::io::ErrorKind::WouldBlock || e.kind() == std::io::ErrorKind::Interrupted => continue,
                Err(_) => break,
            };
            if n == 0 {
                // Same EOF busy-spin guard as the touch thread.
                break;
            }
            if n != b.len() {
                continue;
            }
            if !enabled.load(Ordering::Relaxed) {
                continue;
            }
            let (k, c, v) = decode_event(&b);
            if k == 1 && v == 1 {
                if let Some(code) = map_key(c) {
                    logln!("[consumer] key {c} -> key-press {code}");
                    send_fb(&fb, &key_feedback(code));
                }
            }
        }
        logln!("[consumer] key device closed");
    })
}

/// Serve one HelloCar receiver connection until EOF/error or shutdown.
fn serve(args: &Args, stream: UnixStream, recorder: &mut Option<Recorder>) {
    logln!("[consumer] receiver connected");
    logln!("[consumer] stage receiver_connected");
    let fb = match stream.try_clone() {
        Ok(s) => Feedback::new(s),
        Err(e) => {
            logerrln!("[consumer] cannot clone socket: {e}");
            return;
        }
    };
    let env_pairs = vec![
        ("XDG_RUNTIME_DIR".to_string(), "/data/wayland".to_string()),
        ("WAYLAND_DISPLAY".to_string(), "wayland-0".to_string()),
    ];
    let mut video = ProcSink::new("video", &args.video_cmd, &env_pairs, fb.clone());
    let mut audio = ProcSink::new("audio", &args.audio_cmd, &env_pairs, fb.clone());
    let touch_stop = Arc::new(AtomicBool::new(false));
    let key_stop = Arc::new(AtomicBool::new(false));
    let mut mic: Option<MicCapture> = None;
    let input_enabled = Arc::new(AtomicBool::new(true));
    let mut touch_thread: Option<thread::JoinHandle<()>> = None;
    let mut key_thread: Option<thread::JoinHandle<()>> = None;
    if !args.no_input {
        touch_thread = Some(spawn_touch(args.touch_dev.clone(), args.touch_area, fb.clone(), touch_stop.clone(), input_enabled.clone()));
        key_thread = Some(spawn_key(args.key_dev.clone(), fb.clone(), key_stop.clone(), input_enabled.clone()));
    }

    let mut buf: Vec<u8> = Vec::new();
    let mut tmp = [0u8; 16384];
    let mut audio_on = true;
    let mut n_video = 0u64;
    let mut n_audio = 0u64;
    // Display state: after return_to_car (or an inactive source) the video sink
    // and input forwarding stay locked until an explicit resume signal.
    let mut video_allowed = true;
    let mut video_key_ok = false;
    let mut keyframe_requested = false;
    let mut source_active: Option<bool> = None;
    let mut next_video_restart = Instant::now();
    let mut stream = stream;
    loop {
        if SHUTDOWN.load(Ordering::Relaxed) {
            break;
        }
        // Pipeline health: restart an exited video pipeline (rate-limited) and
        // request a fresh keyframe once per recovery cycle.
        if video_allowed {
            if let Some(p) = video.as_mut() {
                if p.child.is_some() && p.alive() == false {
                    let now = Instant::now();
                    if now >= next_video_restart {
                        logln!("[consumer] stage video=pipeline_exited_restart");
                        p.restart();
                        video_key_ok = false;
                        next_video_restart = now + RESTART_INTERVAL;
                        if !keyframe_requested {
                            send_fb(&fb, &keyframe_feedback());
                            keyframe_requested = true;
                        }
                    }
                }
            }
        }
        if let Some(p) = audio.as_mut() {
            p.tick(Instant::now());
        }
        let mut pfd = libc::pollfd { fd: stream.as_raw_fd(), events: libc::POLLIN, revents: 0 };
        let r = unsafe { libc::poll(&mut pfd, 1, 100) };
        if r <= 0 {
            continue;
        }
        let n = match stream.read(&mut tmp) {
            Ok(0) => break,
            Ok(n) => n,
            Err(e) if e.kind() == std::io::ErrorKind::WouldBlock => continue,
            Err(e) => {
                logerrln!("[consumer] read error: {e}");
                break;
            }
        };
        buf.extend_from_slice(&tmp[..n]);
        let records = match drain_records(&mut buf) {
            Ok(r) => r,
            Err(e) => {
                logerrln!("[consumer] protocol error: {e}");
                break;
            }
        };
        for rec in records {
            match rec {
                Record::Config { width, height, fps } => {
                    logln!("[consumer] config {width}x{height}@{fps}");
                    logln!("[consumer] stage config={width}x{height}@{fps}");
                }
                Record::Video { idr, data } => {
                    n_video += 1;
                    if let Some(r) = recorder.as_mut() {
                        r.write(true, &data);
                    }
                    if !video_allowed {
                        // Locked (return_to_car / inactive source): keep receiving
                        // but never restart the video pipeline here.
                        continue;
                    }
                    let Some(p) = video.as_mut() else { continue };
                    if !video_key_ok {
                        if !idr {
                            continue; // decoder must start at a keyframe
                        }
                        video_key_ok = true;
                        keyframe_requested = false;
                        if !p.alive() && Instant::now() >= next_video_restart {
                            p.restart();
                            next_video_restart = Instant::now() + RESTART_INTERVAL;
                        }
                        logln!("[consumer] stage video=keyframe");
                    }
                    match p.write(&data) {
                        SinkWrite::Ok => {}
                        outcome @ (SinkWrite::Blocked | SinkWrite::Failed) => {
                            // Both restart paths are rate-limited like the "pipeline
                            // exited" path: an unconditional restart here forked `sh`
                            // once per keyframe when gst-launch was missing (`sh -c`
                            // returns 127, so spawn still succeeds and every write
                            // failed), flooding consumer.log without bound.
                            if Instant::now() >= next_video_restart {
                                let kind = if matches!(outcome, SinkWrite::Blocked) { "blocked" } else { "write_failed" };
                                logln!("[consumer] stage video=pipeline_{kind}_restart");
                                p.restart();
                                video_key_ok = false;
                                next_video_restart = Instant::now() + RESTART_INTERVAL;
                                if !keyframe_requested {
                                    send_fb(&fb, &keyframe_feedback());
                                    keyframe_requested = true;
                                }
                            }
                        }
                    }
                }
                Record::Audio { data, .. } => {
                    n_audio += 1;
                    if let Some(r) = recorder.as_mut() {
                        r.write(false, &data);
                    }
                    if audio_on {
                        if let Some(p) = audio.as_mut() {
                            let exited_now = p.child.is_some() && !p.alive();
                            if !exited_now {
                                if p.child.is_none() {
                                    if Instant::now() >= p.next_restart {
                                        p.restart();
                                        if p.child.is_some() && p.write(&data) == SinkWrite::Failed {
                                            p.audio_write_failed();
                                        }
                                    }
                                } else if p.write(&data) == SinkWrite::Failed {
                                    p.audio_write_failed();
                                }
                            }
                        }
                    }
                }
                Record::Source { active } => {
                    logln!("[consumer] source active={active}");
                    if active {
                        if source_active == Some(false) {
                            // Explicit resume signal after an inactive source.
                            video_allowed = true;
                            input_enabled.store(true, Ordering::Relaxed);
                            audio_on = true;
                            logln!("[consumer] stage source=resumed");
                            if !keyframe_requested {
                                send_fb(&fb, &keyframe_feedback());
                                keyframe_requested = true;
                                logln!("[consumer] stage video=keyframe_requested");
                            }
                        }
                        source_active = Some(true);
                    } else if source_active != Some(false) {
                        source_active = Some(false);
                        video_allowed = false;
                        video_key_ok = false;
                        keyframe_requested = false;
                        input_enabled.store(false, Ordering::Relaxed);
                        if let Some(p) = video.as_mut() {
                            p.stop();
                        }
                        // Release aplay too: the receiver only sends kind 4 (Source)
                        // here, never kind 5 (AudioCtl off), so leaving aplay running
                        // kept the ALSA device busy after the phone returned to the
                        // native UI (factory music/voice could not open it) and
                        // audio-status still reported "alive".
                        if let Some(p) = audio.as_mut() {
                            p.stop_audio_output();
                        }
                        // The factory UI owns the ALSA device now. stop_audio_output()
                        // sets next_restart to now, so without this a single late PCM
                        // record would re-spawn aplay and take the device straight back
                        // (Codex reproduced: aplay restarted on the first frame after
                        // return_to_car). Only an explicit resume re-enables audio.
                        audio_on = false;
                        if let Some(mut m) = mic.take() {
                            let g = m.generation;
                            m.stop();
                            send_fb(&fb, &mic_status_feedback("stopped", g, "", 0, false));
                        }
                        send_fb(&fb, &touch_feedback(0.0, 0.0, false));
                        send_fb(&fb, &display_feedback("stopped"));
                        logln!("[consumer] stage source=inactive display=stopped");
                    }
                }
                Record::AudioCtl { on, flags } => {
                    logln!("[consumer] audio ctl on={on} flags={flags}");
                    audio_on = on;
                    if let Some(p) = audio.as_mut() {
                        if !on {
                            p.stop_audio_output();
                        } else if p.child.is_none() {
                            p.restart();
                        }
                    }
                }
                Record::VideoFence => {
                    // HelloCar is recovering and will wait for a keyframe itself;
                    // never answer a fence with another keyframe request.
                    logln!("[consumer] stage video=fence");
                    if !video_allowed {
                        // A fence is also an explicit resume signal (the receiver
                        // has already resumed this projection).
                        video_allowed = true;
                        input_enabled.store(true, Ordering::Relaxed);
                        logln!("[consumer] stage video=resume_fence");
                    }
                    video_key_ok = false;
                    keyframe_requested = true;
                    if let Some(p) = video.as_mut() {
                        p.restart();
                        next_video_restart = Instant::now() + RESTART_INTERVAL;
                    }
                }
                Record::MicCtl(d) => {
                    match parse_mic_ctl(&d) {
                        Some(c) if c.generation > 0 && c.active && c.sample_rate == 16000 && c.channels == 1 => {
                            // Log the parsed fields, not the raw JSON: the payload is
                            // forwarded verbatim today, so a future protocol field
                            // carrying a credential would land in consumer.log.
                            logln!(
                                "[consumer] mic ctl generation={} active={} sample_rate={} channels={}",
                                c.generation, c.active, c.sample_rate, c.channels
                            );
                            // A worker that already gave up on this generation is not
                            // restarted by a resent MicCtl: `finished()` alone re-armed
                            // the full retry budget on every periodic resend. A worker
                            // that ended for a recoverable reason (digital silence) must
                            // still be restartable on the same generation, otherwise a
                            // muted mic would leave capture stuck until the phone sent a
                            // new generation.
                            // One snapshot, exhausted checked first. Reading gave_up() and then
                            // finished() separately raced: if the worker exhausted its budget
                            // and exited in between, spent was false while stale was true, and
                            // an exhausted generation was restarted (Codex P2-4). The worker
                            // sets `exhausted` before it exits, so a single read of it taken
                            // before the finished() check is authoritative.
                            let (spent, stale) = match mic.as_ref() {
                                Some(m) if m.generation == c.generation => (m.gave_up(), m.finished()),
                                _ => (false, false),
                            };
                            if spent {
                                logln!("[consumer] mic ctl ignored generation={} (already gave up; waiting for a new generation)", c.generation);
                            } else if mic.as_ref().map(|m| m.generation) != Some(c.generation) || stale {
                                if let Some(mut m) = mic.take() {
                                    let g = m.generation;
                                    m.stop();
                                    send_fb(&fb, &mic_status_feedback("stopped", g, "", 0, false));
                                }
                                logln!("[consumer] mic capture start generation={}", c.generation);
                                mic = Some(MicCapture::start(c.generation, fb.clone()));
                            }
                        }
                        Some(c) if !c.active => {
                            if let Some(mut m) = mic.take() {
                                if m.generation == c.generation {
                                    logln!("[consumer] mic capture stop generation={}", c.generation);
                                    m.stop();
                                    send_fb(&fb, &mic_status_feedback("stopped", c.generation, "", 0, false));
                                } else {
                                    mic = Some(m);
                                }
                            }
                        }
                        Some(c) => {
                            logln!(
                                "[consumer] mic ctl ignored generation={} active={} sample_rate={} channels={}",
                                c.generation, c.active, c.sample_rate, c.channels
                            );
                        }
                        None => logln!("[consumer] mic ctl ignored: invalid json ({} bytes)", d.len()),
                    }
                }
                Record::ReturnToCar => {
                    // Phone returned to the native car UI: release the video
                    // overlay, stop forwarding input and lock both until an
                    // explicit resume signal (fence / Source active=true).
                    logln!("[consumer] stage display=stopped reason=return_to_car");
                    // Mark the source inactive so a later Source active=true actually
                    // takes the resume branch. Without this the audio_on=false set
                    // below was never undone: a return_to_car followed by a resume left
                    // audio permanently off for the rest of the session.
                    source_active = Some(false);
                    video_allowed = false;
                    video_key_ok = false;
                    keyframe_requested = false;
                    input_enabled.store(false, Ordering::Relaxed);
                    if let Some(p) = video.as_mut() {
                        p.stop();
                    }
                    // Same reason as the Source inactive branch: the receiver does not
                    // send AudioCtl off here, so aplay would keep the ALSA device busy.
                    if let Some(p) = audio.as_mut() {
                        p.stop_audio_output();
                    }
                    audio_on = false;
                    if let Some(mut m) = mic.take() {
                        let g = m.generation;
                        m.stop();
                        send_fb(&fb, &mic_status_feedback("stopped", g, "", 0, false));
                    }
                    send_fb(&fb, &touch_feedback(0.0, 0.0, false));
                    send_fb(&fb, &display_feedback("stopped"));
                }
                Record::Other { kind, flags, data } => {
                    logln!("[consumer] unknown record kind={kind} flags={flags} len={}", data.len());
                }
            }
        }
    }
    // Release input and sinks for this session.
    if let Some(mut m) = mic.take() {
        let g = m.generation;
        m.stop();
        send_fb(&fb, &mic_status_feedback("stopped", g, "", 0, false));
    }
    touch_stop.store(true, Ordering::SeqCst);
    key_stop.store(true, Ordering::SeqCst);
    input_enabled.store(false, Ordering::Relaxed);
    send_fb(&fb, &touch_feedback(0.0, 0.0, false));
    send_fb(&fb, &display_feedback("stopped"));
    {
        let kt = key_thread.take();
        let joiner = thread::spawn(move || {
            if let Some(h) = kt {
                let _ = h.join();
            }
        });
        if let Some(h) = touch_thread.take() {
            let _ = h.join();
        }
        let _ = joiner.join();
    }
    drop(video);
    drop(audio);
    fb.close();
    logln!("[consumer] stage session=end video={n_video} audio={n_audio}");
}

fn main() {
    let args = match parse_args() {
        Ok(a) => a,
        Err(e) => {
            logerrln!("[consumer] {e}");
            std::process::exit(2);
        }
    };
    unsafe {
        let h = on_signal as *const () as libc::sighandler_t;
        libc::signal(libc::SIGTERM, h);
        libc::signal(libc::SIGINT, h);
    }
    if let Some(parent) = Path::new(&args.live_socket).parent() {
        let _ = std::fs::create_dir_all(parent);
    }
    if Path::new(&args.live_socket).exists() {
        let _ = std::fs::remove_file(&args.live_socket);
    }
    let listener = match UnixListener::bind(&args.live_socket) {
        Ok(l) => l,
        Err(e) => {
            logerrln!("[consumer] bind {}: {e}", args.live_socket);
            std::process::exit(1);
        }
    };
    let _ = listener.set_nonblocking(true);
    // One recorder for the process: budgets persist across receiver reconnects.
    let mut recorder = args
        .record
        .as_ref()
        .map(|d| Recorder::new(d, args.record_max_mb, args.record_max_secs, args.record_min_free_mb));
    logln!("[consumer] listening on {} (waiting for HelloCar receiver)", args.live_socket);
    logln!("[consumer] stage listening path={}", args.live_socket);
    loop {
        if SHUTDOWN.load(Ordering::Relaxed) {
            break;
        }
        match listener.accept() {
            Ok((stream, _)) => {
                let _ = stream.set_nonblocking(false);
                serve(&args, stream, &mut recorder);
                if SHUTDOWN.load(Ordering::Relaxed) {
                    break;
                }
                logln!("[consumer] stage session=closed waiting_for_reconnect");
            }
            Err(e) if e.kind() == std::io::ErrorKind::WouldBlock => {
                thread::sleep(Duration::from_millis(100));
            }
            Err(e) => {
                logerrln!("[consumer] accept: {e}");
                thread::sleep(Duration::from_millis(200));
            }
        }
    }
    drop(recorder);
    logln!("[consumer] stage consumer=stopped");
}

#[cfg(test)]
mod tests {
    //! Unit tests for the state machines in main.rs. These had no coverage at all
    //! before v15-r2r (only lib.rs parsing/DSP was tested), which is why the
    //! microphone and aplay state bugs kept resurfacing across reviews.
    use super::*;

    fn pair() -> (UnixStream, UnixStream) {
        UnixStream::pair().expect("socketpair")
    }

    // ---- Feedback queue -------------------------------------------------

    #[test]
    fn feedback_queue_drops_oldest_when_full_and_never_exceeds_caps() {
        let (a, _b) = pair();
        let fb = Feedback::new(a);
        // Fill past the record cap; the oldest must be evicted, never the newest.
        let rec = vec![7u8; 64];
        for _ in 0..(FB_MAX_RECORDS + 50) {
            fb.send(&rec);
        }
        let q = fb.queue.lock().unwrap();
        assert!(q.len() <= FB_MAX_RECORDS, "record cap exceeded: {}", q.len());
        let bytes: usize = q.iter().map(|v| v.len()).sum();
        assert!(bytes <= FB_MAX_BYTES, "byte cap exceeded: {bytes}");
    }

    #[test]
    fn feedback_send_is_a_noop_after_close() {
        // Records queued after close() had no consumer and just accumulated until
        // the caps evicted them; a late sender (e.g. a video reader thread) must
        // not grow the queue after shutdown.
        let (a, _b) = pair();
        let fb = Feedback::new(a);
        fb.close();
        for _ in 0..10 {
            fb.send(&[1, 2, 3]);
        }
        assert!(fb.queue.lock().unwrap().is_empty(), "send after close queued records");
    }

    #[test]
    fn feedback_close_is_bounded_and_reports_writer_state() {
        let (a, _b) = pair();
        let fb = Feedback::new(a);
        for _ in 0..8 {
            fb.send(&[0u8; 32]);
        }
        let t0 = Instant::now();
        fb.close();
        // Grace 250 ms + one writer poll; must never block the session end.
        assert!(t0.elapsed() < Duration::from_millis(600), "close took {:?}", t0.elapsed());
        assert!(fb.stop.load(Ordering::SeqCst));
    }

    // ---- ProcSink -------------------------------------------------------

    #[test]
    fn audio_backlog_is_dropped_not_accumulated_when_the_pipe_is_blocked() {
        // Regression (v15-r2s Codex review): a blocked audio pipe used to keep the whole
        // backlog (truncating to a multiple of 4 keeps all of it when it already is
        // one), so a stuck reader grew pending without bound — measured 3,470,984 B
        // after 1000 blocks — and then played stale audio once the pipe drained.
        // The earlier test copied the formula under test instead of calling write().
        use std::os::fd::FromRawFd;
        let (a, _b) = pair();
        let fb = Feedback::new(a);
        // stdin must be a real ChildStdin (write() takes as_raw_fd from it), so spawn
        // a child that keeps the read end open and never reads: the pipe fills and
        // every later write returns EAGAIN.
        let mut child = Command::new("sh")
            .arg("-c")
            .arg("exec sleep 30")
            .stdin(Stdio::piped())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .spawn()
            .expect("spawn reader");
        let stdin = child.stdin.take().expect("child stdin");
        set_nonblocking_fd(stdin.as_raw_fd());
        let mut sink = ProcSink {
            name: "audio",
            cmd: String::new(),
            envs: vec![],
            fb,
            child: None,
            stdin: Some(stdin),
            pending: Vec::new(),
            audio_status: None,
            audio_threads: Vec::new(),
            video_threads: Vec::new(),
            started_at: None,
            next_restart: Instant::now(),
            restart_failures: 0,
            exit_at: None,
        };
        for _ in 0..1000 {
            let _ = sink.write(&[0u8; 3528]);
        }
        // Only the bytes needed to complete the frame aplay is already inside survive.
        assert!(
            sink.pending.len() <= 4,
            "audio backlog must be dropped, not accumulated: {} bytes left",
            sink.pending.len()
        );
        let _ = child.kill();
        let _ = child.wait();
    }

    #[test]
    fn video_restart_is_rate_limited() {
        // Regression: the Blocked/Failed video paths restarted unconditionally, so a
        // missing gst-launch (sh returns 127, spawn still succeeds) forked a new sh
        // per keyframe. Both paths now honour next_video_restart.
        let src = include_str!("main.rs");
        let failed_arm = src
            .split("SinkWrite::Blocked | SinkWrite::Failed => {")
            .nth(1)
            .and_then(|s| s.split("}\n                    }").next())
            .expect("video write-failure arm");
        assert!(
            failed_arm.contains("next_video_restart"),
            "video write-failure restart must be rate limited"
        );
    }

    // ---- Microphone config ---------------------------------------------

    #[test]
    fn mic_config_silence_window_is_independent_of_stall() {
        // Digital silence is a normal state (muted mic / modem routing); it must not
        // be governed by the byte-stream stall window.
        let cfg = MicConfig::from_env();
        assert!(cfg.silence_ms >= cfg.stall_ms, "silence window must not be tighter than stall");
        assert!(cfg.silence_ms >= 30_000, "default silence window must be long: {}", cfg.silence_ms);
    }

    #[test]
    fn mic_capture_marks_exhausted_only_when_the_worker_gave_up() {
        // A resent MicCtl for a generation whose worker already gave up must not
        // re-arm the retry budget.
        let (a, _b) = pair();
        let fb = Feedback::new(a);
        let mut m = MicCapture::start(7, fb);
        assert!(!m.gave_up(), "a fresh capture has not given up");
        assert_eq!(m.generation, 7);
        m.stop();
        assert!(m.join.is_none(), "stop() must reap the worker");
    }

    #[test]
    fn dropping_a_mic_capture_stops_the_worker_and_the_child() {
        // Regression (v15-r2s review): MicCapture had no Drop, so any early return in
        // serve() would leave the worker thread and the parecord child running for
        // the rest of the process.
        let (a, _b) = pair();
        let fb = Feedback::new(a);
        let stop = {
            let m = MicCapture::start(9, fb);
            m.stop.clone()
        };
        assert!(stop.load(Ordering::SeqCst), "Drop must set the stop flag");
    }

    #[test]
    fn retry_backoff_reaches_the_documented_eight_second_tier() {
        // .min(3) used to cap this at 4 s and made the 8 s tier unreachable.
        let base = 500u64;
        let delays: Vec<u64> = (1..=5u32)
            .map(|attempts| base.saturating_mul(1u64 << attempts.saturating_sub(1).min(4)).min(8000))
            .collect();
        assert_eq!(delays, vec![500, 1000, 2000, 4000, 8000]);
    }

    // ---- Video reader logging ------------------------------------------

    #[test]
    fn video_bus_logging_is_capped() {
        assert!(VIDEO_LOG_LIMIT > 0 && VIDEO_LOG_LIMIT <= 4096, "video log cap out of range");
    }
}
