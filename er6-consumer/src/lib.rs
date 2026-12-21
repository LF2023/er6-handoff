//! HiCar media protocol (HelloCar `media.sock`) + ER6 input mapping.
//!
//! Record layout (docs/media-protocol.md of HelloCar):
//!   u32 LE `N` | kind u8 | flags u8 | reserved u16 | pts_us u64 LE | payload (N-12 bytes)
//!
//! Receiver -> consumer kinds: 1 Config(w,h,fps), 2 H.264 Annex B (flags bit0 = IDR),
//! 3 PCM s16le 44100 stereo (flags 0 media, 3 modem/call), 4 Source (flags bit0 active),
//! 5 Audio on/off (payload[0] 0/1), 6 Video fence, 7 Mic ctl JSON, 8 return_to_car.
//!
//! Consumer -> receiver: kind 129, flags/reserved/pts = 0, UTF-8 JSON payload:
//!   {"type":"touch","contacts":[{"x":0.9,"y":0.5,"down":true}]}
//!   {"type":"touch","contacts":[]}
//!   {"type":"key-press","code":N}   (0 home,1 back,2 confirm,3 left,4 right,5 up,6 down,7 play/pause,8 next,9 previous)
//!   {"type":"keyframe"} / {"type":"return-projection"}

pub const KIND_CONFIG: u8 = 1;
pub const KIND_VIDEO: u8 = 2;
pub const KIND_AUDIO: u8 = 3;
pub const KIND_SOURCE: u8 = 4;
pub const KIND_AUDIO_CTL: u8 = 5;
pub const KIND_VIDEO_FENCE: u8 = 6;
pub const KIND_MIC_CTL: u8 = 7;
pub const KIND_RETURN_TO_CAR: u8 = 8;
pub const KIND_FEEDBACK: u8 = 129;

pub const MAX_RECORD: usize = 512 * 1024 + 12;

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Record {
    Config { width: u32, height: u32, fps: u32 },
    Video { idr: bool, data: Vec<u8> },
    Audio { flags: u8, data: Vec<u8> },
    Source { active: bool },
    AudioCtl { on: bool, flags: u8 },
    VideoFence,
    MicCtl(Vec<u8>),
    ReturnToCar,
    Other { kind: u8, flags: u8, data: Vec<u8> },
}

/// Drain as many complete records as available from `buf`.
pub fn drain_records(buf: &mut Vec<u8>) -> Result<Vec<Record>, String> {
    let mut out = Vec::new();
    loop {
        if buf.len() < 4 {
            break;
        }
        let n = u32::from_le_bytes([buf[0], buf[1], buf[2], buf[3]]) as usize;
        if n < 12 || n > MAX_RECORD {
            return Err(format!("invalid record length {n}"));
        }
        if buf.len() < 4 + n {
            break;
        }
        let rec = &buf[4..4 + n];
        let kind = rec[0];
        let flags = rec[1];
        let data = rec[12..].to_vec();
        let r = match kind {
            KIND_CONFIG if data.len() >= 12 => Record::Config {
                width: u32::from_le_bytes([data[0], data[1], data[2], data[3]]),
                height: u32::from_le_bytes([data[4], data[5], data[6], data[7]]),
                fps: u32::from_le_bytes([data[8], data[9], data[10], data[11]]),
            },
            KIND_VIDEO => Record::Video { idr: flags & 1 != 0, data },
            KIND_AUDIO => Record::Audio { flags, data },
            KIND_SOURCE => Record::Source { active: flags & 1 != 0 },
            KIND_AUDIO_CTL if !data.is_empty() => Record::AudioCtl { on: data[0] != 0, flags },
            KIND_VIDEO_FENCE => Record::VideoFence,
            KIND_MIC_CTL => Record::MicCtl(data),
            KIND_RETURN_TO_CAR => Record::ReturnToCar,
            _ => Record::Other { kind, flags, data },
        };
        out.push(r);
        buf.drain(..4 + n);
    }
    Ok(out)
}

/// Encode a kind=129 feedback record (flags/reserved/pts zero).
pub fn feedback_record(json: &str) -> Vec<u8> {
    let n = 12 + json.len();
    let mut out = Vec::with_capacity(4 + n);
    out.extend_from_slice(&(n as u32).to_le_bytes());
    out.push(KIND_FEEDBACK);
    out.push(0);
    out.extend_from_slice(&[0, 0]);
    out.extend_from_slice(&[0u8; 8]);
    out.extend_from_slice(json.as_bytes());
    out
}

pub fn touch_feedback(x: f64, y: f64, down: bool) -> Vec<u8> {
    let x = x.clamp(0.0, 1.0);
    let y = y.clamp(0.0, 1.0);
    if down {
        feedback_record(&format!(
            "{{\"type\":\"touch\",\"contacts\":[{{\"x\":{x:.4},\"y\":{y:.4},\"down\":true}}]}}"
        ))
    } else {
        feedback_record("{\"type\":\"touch\",\"contacts\":[]}")
    }
}

pub fn key_feedback(code: u8) -> Vec<u8> {
    feedback_record(&format!("{{\"type\":\"key-press\",\"code\":{code}}}"))
}

pub fn keyframe_feedback() -> Vec<u8> {
    feedback_record("{\"type\":\"keyframe\"}")
}

/// Consumer -> receiver "return to projection" request. The receiver side handles
/// this message (live.rs bumps `return_projection`, which makes the owner send
/// `dmsdp-display-resume` and recover the video link), but the consumer has no
/// trigger for it yet: nothing in the ER6 input mapping asks to leave the native
/// car UI. Kept so the protocol stays complete and the gap is explicit.
pub fn return_projection_feedback() -> Vec<u8> {
    feedback_record("{\"type\":\"return-projection\"}")
}

/// Consumer -> receiver display pipeline status (P0-3). Stages: "prerolled",
/// "playing", "error", "stopped", "exit". HelloCar exposes the last value as
/// `consumer_display` in its status so the owner can emit a staged event.
pub fn display_feedback(stage: &str) -> Vec<u8> {
    let stage = match stage {
        "prerolled" | "playing" | "error" | "stopped" | "exit" => stage,
        _ => "error",
    };
    feedback_record(&format!("{{\"type\":\"display-status\",\"stage\":\"{stage}\"}}"))
}

/// Display pipeline stage derived from GStreamer's own bus messages
/// (`gst-launch-1.0 -m`, without `-q`, prints them to stdout).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum GstStage {
    /// Pipeline reached PAUSED after preroll: a decoded buffer reached the sink.
    Prerolled,
    /// Pipeline state-changed to PLAYING.
    Playing,
    /// Error message on the bus (or gst-launch fatal error line).
    Error,
    /// End of stream.
    Eos,
}

/// Classify one line of `gst-launch-1.0 -m` output. The structured bus lines look
/// like `Got message #12 from element "pipeline0" (state-changed): GstMessageState,
/// old-state=..., new-state=(GstState)PLAYING, ...`; the progress line
/// `Pipeline is PREROLLED ...` is printed by gst-launch when the pipeline
/// actually prerolled. Prints from a fake program are NOT accepted as proof by
/// the test-suite; real GStreamer output is used there.
pub fn classify_gst_line(line: &str) -> Option<GstStage> {
    if line.contains("from element \"pipeline0\" (state-changed)") {
        // GStreamer prints state nick names in lower case: (GstState)paused / (GstState)playing.
        let lower = line.to_ascii_lowercase();
        if lower.contains("new-state=(gststate)playing") {
            return Some(GstStage::Playing);
        }
        if lower.contains("new-state=(gststate)paused") {
            return Some(GstStage::Prerolled);
        }
        return None;
    }
    if line.contains("from element \"pipeline0\" (error)")
        || line.starts_with("ERROR:")
        || line.contains("ERROR: from element")
    {
        return Some(GstStage::Error);
    }
    if line.contains("from element \"pipeline0\" (eos)") || line.contains("Got EOS from element") {
        return Some(GstStage::Eos);
    }
    if line.contains("Pipeline is PREROLLED") {
        return Some(GstStage::Prerolled);
    }
    None
}

/// Evdev (armv7 32-bit `input_event`, 16 bytes): type u16 @8, code u16 @10, value i32 @12.
pub fn decode_event(buf: &[u8; 16]) -> (u16, u16, i32) {
    (
        u16::from_le_bytes([buf[8], buf[9]]),
        u16::from_le_bytes([buf[10], buf[11]]),
        i32::from_le_bytes([buf[12], buf[13], buf[14], buf[15]]),
    )
}

/// Touch area in raw evdev coordinates (ER6 touch: ABS_MT_POSITION_X/Y, typical 0..959 / 0..1279).
#[derive(Debug, Clone, Copy)]
pub struct TouchArea {
    pub min_x: i32,
    pub max_x: i32,
    pub min_y: i32,
    pub max_y: i32,
}

impl Default for TouchArea {
    fn default() -> Self {
        TouchArea { min_x: 0, max_x: 959, min_y: 0, max_y: 1279 }
    }
}

impl TouchArea {
    pub fn parse(s: &str) -> Result<Self, String> {
        let v: Vec<i32> = s
            .split(',')
            .map(|p| p.trim().parse::<i32>().map_err(|_| "invalid touch area".to_string()))
            .collect::<Result<_, _>>()?;
        if v.len() != 4 || v[2] <= v[0] || v[3] <= v[1] {
            return Err("touch area must be minX,minY,maxX,maxY with min<max".into());
        }
        Ok(TouchArea { min_x: v[0], min_y: v[1], max_x: v[2], max_y: v[3] })
    }
    pub fn normalize(&self, x: i32, y: i32) -> (f64, f64) {
        let w = (self.max_x - self.min_x) as f64;
        let h = (self.max_y - self.min_y) as f64;
        let nx = ((x - self.min_x) as f64 / w).clamp(0.0, 1.0);
        let ny = ((y - self.min_y) as f64 / h).clamp(0.0, 1.0);
        (nx, ny)
    }
}

/// Touch state machine (port of the ER6 host_er6.js event5 logic for slot 0).
#[derive(Debug)]
pub struct TouchState {
    slot: i32,
    x: i32,
    y: i32,
    touching: bool,
    uses_tracking: bool,
    sync_lost: bool,
}

impl Default for TouchState {
    fn default() -> Self {
        Self::new()
    }
}

impl TouchState {
    pub fn new() -> Self {
        TouchState { slot: 0, x: 0, y: 0, touching: false, uses_tracking: false, sync_lost: false }
    }

    /// Feed one event; returns `Some((x, y, down))` on SYN_REPORT (or a forced release).
    pub fn feed(&mut self, kind: u16, code: u16, value: i32) -> Option<(i32, i32, bool)> {
        if self.sync_lost {
            if kind == 0 && code == 0 {
                self.sync_lost = false;
            }
            return None;
        }
        match (kind, code) {
            (0, 3) => {
                // SYN_DROPPED
                self.sync_lost = true;
                if self.touching {
                    self.touching = false;
                    return Some((self.x, self.y, false));
                }
                None
            }
            (3, 47) => {
                self.slot = value;
                None
            }
            (3, 53) if self.slot == 0 => {
                self.x = value;
                None
            }
            (3, 54) if self.slot == 0 => {
                self.y = value;
                None
            }
            (3, 57) if self.slot == 0 => {
                self.uses_tracking = true;
                self.touching = value >= 0;
                None
            }
            (1, 330) if !self.uses_tracking => {
                self.touching = value != 0;
                None
            }
            (0, 0) => Some((self.x, self.y, self.touching)),
            _ => None,
        }
    }
}

/// Map ER6 key codes (event0) to HiCar key-press codes (docs/media-protocol.md).
///  402 prev -> 9 previous; 403 next -> 8 next; 164 play/pause -> 7;
///  139 MENU -> 0 home; 169 phone -> 2 confirm. (Provisional mapping; verify on car.)
pub fn map_key(code: u16) -> Option<u8> {
    match code {
        402 => Some(9),
        403 => Some(8),
        164 => Some(7),
        139 => Some(0),
        169 => Some(2),
        _ => None,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn rec(kind: u8, flags: u8, payload: &[u8]) -> Vec<u8> {
        let n = 12 + payload.len();
        let mut v = Vec::new();
        v.extend_from_slice(&(n as u32).to_le_bytes());
        v.push(kind);
        v.push(flags);
        v.extend_from_slice(&[0, 0]);
        v.extend_from_slice(&[0u8; 8]);
        v.extend_from_slice(payload);
        v
    }

    #[test]
    fn parse_config_video_audio_and_partial() {
        let mut buf = Vec::new();
        let mut cfg = Vec::new();
        cfg.extend_from_slice(&800u32.to_le_bytes());
        cfg.extend_from_slice(&480u32.to_le_bytes());
        cfg.extend_from_slice(&30u32.to_le_bytes());
        buf.extend(rec(KIND_CONFIG, 0, &cfg));
        buf.extend(rec(KIND_VIDEO, 1, b"\x00\x00\x00\x01h264"));
        buf.extend(rec(KIND_AUDIO, 3, &[1, 2, 3, 4]));
        let partial = rec(KIND_VIDEO_FENCE, 0, &[]);
        buf.extend(&partial[..5]); // incomplete tail
        let rs = drain_records(&mut buf).unwrap();
        assert_eq!(rs.len(), 3);
        assert_eq!(rs[0], Record::Config { width: 800, height: 480, fps: 30 });
        assert_eq!(rs[1], Record::Video { idr: true, data: b"\x00\x00\x00\x01h264".to_vec() });
        assert_eq!(rs[2], Record::Audio { flags: 3, data: vec![1, 2, 3, 4] });
        assert_eq!(buf.len(), 5);
        buf.extend(&partial[5..]);
        let rs = drain_records(&mut buf).unwrap();
        assert_eq!(rs, vec![Record::VideoFence]);
        assert!(buf.is_empty());
    }

    #[test]
    fn control_records() {
        let mut buf = Vec::new();
        buf.extend(rec(KIND_SOURCE, 1, &[]));
        buf.extend(rec(KIND_SOURCE, 0, &[]));
        buf.extend(rec(KIND_AUDIO_CTL, 0, &[1]));
        buf.extend(rec(KIND_AUDIO_CTL, 3, &[0]));
        buf.extend(rec(KIND_RETURN_TO_CAR, 0, &[]));
        buf.extend(rec(KIND_MIC_CTL, 0, br#"{"generation":1,"active":true}"#));
        let rs = drain_records(&mut buf).unwrap();
        assert_eq!(rs[0], Record::Source { active: true });
        assert_eq!(rs[1], Record::Source { active: false });
        assert_eq!(rs[2], Record::AudioCtl { on: true, flags: 0 });
        assert_eq!(rs[3], Record::AudioCtl { on: false, flags: 3 });
        assert_eq!(rs[4], Record::ReturnToCar);
        assert!(matches!(rs[5], Record::MicCtl(_)));
    }

    #[test]
    fn invalid_length_rejected() {
        let mut buf = 5u32.to_le_bytes().to_vec();
        buf.extend_from_slice(&[0; 10]);
        assert!(drain_records(&mut buf).is_err());
    }

    #[test]
    fn feedback_record_layout() {
        let r = key_feedback(8);
        let n = u32::from_le_bytes([r[0], r[1], r[2], r[3]]) as usize;
        assert_eq!(n, r.len() - 4);
        assert_eq!(r[4], KIND_FEEDBACK);
        assert_eq!(&r[5..16], &[0u8; 11]); // flags, reserved, pts zero
        assert_eq!(&r[16..], b"{\"type\":\"key-press\",\"code\":8}");
        let t = touch_feedback(1.5, -0.2, true);
        let s = String::from_utf8(t[16..].to_vec()).unwrap();
        assert!(s.contains("\"x\":1.0000") && s.contains("\"y\":0.0000") && s.contains("down\":true"));
        let up = touch_feedback(0.0, 0.0, false);
        assert_eq!(&up[16..], b"{\"type\":\"touch\",\"contacts\":[]}");
    }

    #[test]
    fn display_feedback_layout_and_stage_filter() {
        let r = display_feedback("playing");
        let n = u32::from_le_bytes([r[0], r[1], r[2], r[3]]) as usize;
        assert_eq!(n, r.len() - 4);
        assert_eq!(r[4], KIND_FEEDBACK);
        assert_eq!(&r[16..], b"{\"type\":\"display-status\",\"stage\":\"playing\"}");
        let bad = display_feedback("not a stage");
        assert_eq!(&bad[16..], b"{\"type\":\"display-status\",\"stage\":\"error\"}");
    }

    #[test]
    fn touch_state_machine_slot0() {
        let mut t = TouchState::new();
        assert_eq!(t.feed(3, 53, 100), None); // ABS_MT_POSITION_X
        assert_eq!(t.feed(3, 54, 200), None); // ABS_MT_POSITION_Y
        assert_eq!(t.feed(3, 57, 7), None); // TRACKING_ID >= 0 -> touching
        assert_eq!(t.feed(0, 0, 0), Some((100, 200, true))); // SYN_REPORT
        // events for slot 1 ignored
        assert_eq!(t.feed(3, 47, 1), None);
        assert_eq!(t.feed(3, 53, 999), None);
        assert_eq!(t.feed(0, 0, 0), Some((100, 200, true)));
        // back to slot 0: move
        assert_eq!(t.feed(3, 47, 0), None);
        assert_eq!(t.feed(3, 53, 300), None);
        assert_eq!(t.feed(0, 0, 0), Some((300, 200, true)));
        // release
        assert_eq!(t.feed(3, 57, -1), None);
        assert_eq!(t.feed(0, 0, 0), Some((300, 200, false)));
        // SYN_DROPPED while touching -> forced release, then swallow until SYN_REPORT
        assert_eq!(t.feed(3, 53, 10), None);
        assert_eq!(t.feed(3, 57, 5), None);
        assert_eq!(t.feed(0, 0, 0), Some((10, 200, true)));
        assert_eq!(t.feed(0, 3, 0), Some((10, 200, false)));
        assert_eq!(t.feed(3, 53, 11), None); // swallowed
        assert_eq!(t.feed(0, 0, 0), None); // sync restored
        assert_eq!(t.feed(0, 0, 0), Some((10, 200, false)));
    }

    #[test]
    fn touch_state_btn_touch_without_tracking_id() {
        let mut t = TouchState::new();
        assert_eq!(t.feed(3, 53, 50), None);
        assert_eq!(t.feed(3, 54, 60), None);
        assert_eq!(t.feed(1, 330, 1), None); // BTN_TOUCH down
        assert_eq!(t.feed(0, 0, 0), Some((50, 60, true)));
        assert_eq!(t.feed(1, 330, 0), None);
        assert_eq!(t.feed(0, 0, 0), Some((50, 60, false)));
    }

    #[test]
    fn touch_area_normalizes() {
        let a = TouchArea::parse("0,0,959,1279").unwrap();
        assert_eq!(a.normalize(0, 0), (0.0, 0.0));
        let (x, y) = a.normalize(959, 1279);
        assert!((x - 1.0).abs() < 1e-9 && (y - 1.0).abs() < 1e-9);
        let (x, y) = a.normalize(2000, -5);
        assert_eq!((x, y), (1.0, 0.0));
        assert!(TouchArea::parse("0,0,0,1").is_err());
        assert!(TouchArea::parse("a,b,c,d").is_err());
    }

    #[test]
    fn key_mapping() {
        assert_eq!(map_key(402), Some(9));
        assert_eq!(map_key(403), Some(8));
        assert_eq!(map_key(164), Some(7));
        assert_eq!(map_key(139), Some(0));
        assert_eq!(map_key(169), Some(2));
        assert_eq!(map_key(113), None);
    }

    #[test]
    fn evdev_decode_16_byte() {
        let mut b = [0u8; 16];
        b[8..10].copy_from_slice(&3u16.to_le_bytes());
        b[10..12].copy_from_slice(&53u16.to_le_bytes());
        b[12..16].copy_from_slice(&(0x1234_5678i32).to_le_bytes());
        assert_eq!(decode_event(&b), (3, 53, 0x1234_5678));
    }

    #[test]
    fn gst_bus_messages_are_classified() {
        use crate::{classify_gst_line, GstStage};
        // Real gst-launch 1.22 -m line shapes (structure string on the same line).
        // Captured from real gst-launch 1.22+ (`-m`): type name GstMessageStateChanged, lower-case state nicks.
        let playing = "Got message #56 from element \"pipeline0\" (state-changed): GstMessageStateChanged, old-state=(GstState)paused, new-state=(GstState)playing, pending-state=(GstState)void-pending;";
        let paused = "Got message #47 from element \"pipeline0\" (state-changed): GstMessageStateChanged, old-state=(GstState)ready, new-state=(GstState)paused, pending-state=(GstState)void-pending;";
        let upper = "Got message #42 from element \"pipeline0\" (state-changed): GstMessageState, old-state=(GstState)PAUSED, new-state=(GstState)PLAYING;";
        assert_eq!(classify_gst_line(upper), Some(GstStage::Playing));
        let err = "Got message #5 from element \"pipeline0\" (error): GstMessageError, gerror=(GError)NULL, debug=(string)NULL;";
        let eos = "Got message #99 from element \"pipeline0\" (eos): GstMessageEos, ...;";
        assert_eq!(classify_gst_line(playing), Some(GstStage::Playing));
        assert_eq!(classify_gst_line(paused), Some(GstStage::Prerolled));
        assert_eq!(classify_gst_line(err), Some(GstStage::Error));
        assert_eq!(classify_gst_line(eos), Some(GstStage::Eos));
        assert_eq!(classify_gst_line("Pipeline is PREROLLED ..."), Some(GstStage::Prerolled));
        assert_eq!(classify_gst_line("Setting pipeline to PLAYING ..."), None);
        // State changes of child elements do not count as pipeline readiness.
        let sink = "Got message #43 from element \"waylandsink0\" (state-changed): GstMessageState, old-state=(GstState)PAUSED, new-state=(GstState)PLAYING;";
        assert_eq!(classify_gst_line(sink), None);
        assert_eq!(classify_gst_line("[consumer] random text"), None);
    }
}

// ---------------------------------------------------------------------------
// Microphone uplink (kind 7 request -> kind 130 PCM records)
// ---------------------------------------------------------------------------

pub const KIND_MIC_PCM: u8 = 130;

/// Encode one kind 130 microphone record: payload is generation (u64 LE) + PCM16.
pub fn microphone_record(generation: u64, pcm: &[u8], pts_us: u64) -> Result<Vec<u8>, String> {
    if generation == 0 || pcm.is_empty() || pcm.len() > 16384 || pcm.len() % 2 != 0 {
        return Err("invalid microphone generation, timestamp or PCM".into());
    }
    let payload = 8 + pcm.len();
    let n = 12 + payload;
    let mut out = Vec::with_capacity(n);
    out.extend_from_slice(&(n as u32).to_le_bytes());
    out.push(KIND_MIC_PCM);
    out.push(0);
    out.extend_from_slice(&0u16.to_le_bytes());
    out.extend_from_slice(&pts_us.to_le_bytes());
    out.extend_from_slice(&generation.to_le_bytes());
    out.extend_from_slice(pcm);
    Ok(out)
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct MicCtl {
    pub generation: u64,
    pub active: bool,
    pub sample_rate: u32,
    pub channels: u16,
}

fn json_value<'a>(s: &'a str, key: &str) -> Option<&'a str> {
    let pat = format!("\"{key}\"");
    let idx = s.find(&pat)?;
    let rest = s[idx + pat.len()..].trim_start();
    let rest = rest.strip_prefix(':')?.trim_start();
    Some(rest)
}

fn json_u64(s: &str, key: &str) -> Option<u64> {
    let r = json_value(s, key)?;
    let end = r.find(|c: char| !c.is_ascii_digit()).unwrap_or(r.len());
    if end == 0 {
        return None;
    }
    r[..end].parse().ok()
}

fn json_bool(s: &str, key: &str) -> Option<bool> {
    let r = json_value(s, key)?;
    if r.starts_with("true") {
        Some(true)
    } else if r.starts_with("false") {
        Some(false)
    } else {
        None
    }
}

/// Parse the kind 7 mic ctl JSON (`{"generation":N,"active":bool,"sample_rate":16000,"channels":1}`).
pub fn parse_mic_ctl(data: &[u8]) -> Option<MicCtl> {
    let s = std::str::from_utf8(data).ok()?;
    let generation = json_u64(s, "generation")?;
    let active = json_bool(s, "active")?;
    let sample_rate = json_u64(s, "sample_rate").unwrap_or(16000) as u32;
    let channels = json_u64(s, "channels").unwrap_or(1) as u16;
    Some(MicCtl { generation, active, sample_rate, channels })
}

/// ER6 microphone DSP: 4ch 48 kHz s16le (PulseAudio `alsa_input.multicapture`) ->
/// mono 16 kHz s16le: channel 0 only (main mic per ER6 measurements), ~80 Hz
/// first-order high-pass, 3-sample average downsampling, frame-level AGC.
pub struct MicDsp {
    hx: f32,
    hy: f32,
    acc: f32,
    nacc: u8,
    gain: f32,
    fixed_gain: f32,
    channel: usize,
    rem: Vec<u8>,
    pcm: Vec<u8>,
    /// Reused 640-byte frame buffer (avoids two allocations per 20 ms frame).
    frame: Vec<u8>,
}

impl MicDsp {
    pub fn new(channel: usize, fixed_gain: f32) -> Self {
        Self {
            hx: 0.0,
            hy: 0.0,
            acc: 0.0,
            nacc: 0,
            gain: if fixed_gain > 0.0 { fixed_gain } else { 4.0 },
            fixed_gain,
            channel: channel.min(3),
            rem: Vec::new(),
            pcm: Vec::new(),
            frame: Vec::with_capacity(640),
        }
    }

    /// Feed raw 4ch 48k s16le bytes; emits 640-byte (20 ms) 16k mono PCM frames.
    pub fn process(&mut self, data: &[u8], mut emit: impl FnMut(&[u8])) {
        self.rem.extend_from_slice(data);
        let unit = 8usize;
        let full = self.rem.len() / unit * unit;
        let a = 1.0 / (1.0 + 2.0 * std::f32::consts::PI * 80.0 / 48000.0);
        let off = self.channel * 2;
        for i in 0..(full / unit) {
            let base = i * unit + off;
            let x = i16::from_le_bytes([self.rem[base], self.rem[base + 1]]) as f32;
            let y = a * (self.hy + x - self.hx);
            self.hx = x;
            self.hy = y;
            self.acc += y;
            self.nacc += 1;
            if self.nacc == 3 {
                let v = (self.acc / 3.0).round().clamp(-32768.0, 32767.0) as i16;
                self.pcm.extend_from_slice(&v.to_le_bytes());
                self.acc = 0.0;
                self.nacc = 0;
            }
        }
        if full > 0 {
            self.rem.drain(..full);
        }
        while self.pcm.len() >= 640 {
            // Process in place: this runs every 20 ms (50x/s), and the previous
            // drain(..640).collect() plus the agc() return allocated twice per frame.
            self.frame.clear();
            self.frame.extend_from_slice(&self.pcm[..640]);
            self.pcm.drain(..640);
            self.agc_in_place();
            emit(&self.frame);
        }
    }

    /// Soft limiter shared by the AGC and fixed-gain paths: linear below 24000,
    /// asymptotically approaching 31000 above it. The fixed-gain path used to hard
    /// clamp at 30000, which clips loud speech and adds harmonics.
    fn soft_limit(v: f32) -> f32 {
        let av = v.abs();
        if av <= 24000.0 {
            return v;
        }
        let over = av - 24000.0;
        let lim = 24000.0 + (7000.0 * over / (over + 7000.0)).floor();
        if v < 0.0 { -lim } else { lim }
    }

    /// Apply gain to `self.frame` in place.
    fn agc_in_place(&mut self) {
        let n = self.frame.len() / 2;
        if self.fixed_gain > 0.0 {
            for i in 0..n {
                let x = i16::from_le_bytes([self.frame[i * 2], self.frame[i * 2 + 1]]) as f32;
                let v = Self::soft_limit((x * self.fixed_gain).round());
                self.frame[i * 2..i * 2 + 2].copy_from_slice(&(v as i16).to_le_bytes());
            }
            return;
        }
        let mut sum_sq = 0.0f64;
        for i in 0..n {
            let x = i16::from_le_bytes([self.frame[i * 2], self.frame[i * 2 + 1]]) as f64;
            sum_sq += x * x;
        }
        let rms = (sum_sq / n.max(1) as f64).sqrt() as f32;
        if rms > 30.0 {
            let desired = (3500.0 / rms).clamp(1.0, 40.0);
            let k = if desired < self.gain { 0.35 } else { 0.08 };
            self.gain = (self.gain + (desired - self.gain) * k).clamp(1.0, 40.0);
        }
        let g = self.gain;
        for i in 0..n {
            let x = i16::from_le_bytes([self.frame[i * 2], self.frame[i * 2 + 1]]) as f32;
            let v = Self::soft_limit((x * g).round());
            self.frame[i * 2..i * 2 + 2].copy_from_slice(&(v as i16).to_le_bytes());
        }
    }
}

#[cfg(test)]
mod mic_tests {
    use super::*;

    #[test]
    fn microphone_record_layout_matches_protocol() {
        let pcm = [1u8, 2, 3, 4];
        let r = microphone_record(7, &pcm, 0x0102030405060708).unwrap();
        assert_eq!(r.len(), 4 + 12 + 8 + 4);
        assert_eq!(&r[0..4], &((12u32 + 8 + 4).to_le_bytes()));
        assert_eq!(&r[4..8], &[130, 0, 0, 0]);
        assert_eq!(&r[8..16], &0x0102030405060708u64.to_le_bytes());
        assert_eq!(&r[16..24], &7u64.to_le_bytes());
        assert_eq!(&r[24..], &pcm);
        assert!(microphone_record(0, &pcm, 0).is_err());
        assert!(microphone_record(1, &[], 0).is_err());
        assert!(microphone_record(1, &[1, 2, 3], 0).is_err());
        assert!(microphone_record(1, &vec![0u8; 16386], 0).is_err());
    }

    #[test]
    fn mic_ctl_json_parses_generation_and_active() {
        let on = br#"{"generation":123456789,"active":true,"sample_rate":16000,"channels":1}"#;
        assert_eq!(parse_mic_ctl(on), Some(MicCtl { generation: 123456789, active: true, sample_rate: 16000, channels: 1 }));
        let off = br#"{"generation":5,"active":false}"#;
        assert_eq!(parse_mic_ctl(off), Some(MicCtl { generation: 5, active: false, sample_rate: 16000, channels: 1 }));
        assert!(parse_mic_ctl(b"not json").is_none());
    }

    #[test]
    fn mic_dsp_downmixes_4ch48k_to_640_byte_frames() {
        // 320 output samples at 16 kHz = 960 input 4ch/48k frames = 7680 bytes.
        let mut input = Vec::new();
        for i in 0..960 {
            let v = ((i as f32 * 0.1).sin() * 12000.0) as i16;
            input.extend_from_slice(&v.to_le_bytes()); // ch0 main mic
            input.extend_from_slice(&0i16.to_le_bytes());
            input.extend_from_slice(&(-v).to_le_bytes());
            input.extend_from_slice(&0i16.to_le_bytes());
        }
        // Split across arbitrary chunks (7 bytes leftovers must be preserved).
        let mut dsp = MicDsp::new(0, 0.0);
        let mut out = Vec::new();
        let mut calls = 0;
        for chunk in input.chunks(777) {
            dsp.process(chunk, |frame| { calls += 1; out.extend_from_slice(frame); });
        }
        assert_eq!(calls, 1);
        assert_eq!(out.len(), 640);
        assert!(out.iter().any(|b| *b != 0));
    }
}

// ---------------------------------------------------------------------------
// PulseAudio / aplay diagnostics and consumer -> receiver status feedback
// ---------------------------------------------------------------------------

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct PulseSource {
    pub name: String,
    pub sample_format: String,
    pub channels: u32,
    pub rate: u32,
    pub sample_spec: String,
}

/// Parse a PulseAudio sample specification such as `s16le 4ch 48000Hz`.
pub fn parse_sample_spec(spec: &str) -> Option<(String, u32, u32)> {
    let mut tokens = spec.split_whitespace();
    let format = tokens.next()?.to_string();
    let mut channels = None;
    let mut rate = None;
    for token in tokens {
        if let Some(n) = token.strip_suffix("ch") {
            if let Ok(v) = n.parse::<u32>() {
                channels = Some(v);
            }
        } else if let Some(n) = token.strip_suffix("Hz") {
            if let Ok(v) = n.parse::<u32>() {
                rate = Some(v);
            }
        }
    }
    Some((format, channels?, rate?))
}

/// Find the named source in `pactl list sources` output and record its actual format.
pub fn find_pulse_source(text: &str, device: &str) -> Option<PulseSource> {
    for block in text.split("Source #").skip(1) {
        let mut name = None;
        let mut spec = None;
        for line in block.lines() {
            let t = line.trim();
            if let Some(v) = t.strip_prefix("Name:") {
                if name.is_none() {
                    name = Some(v.trim().to_string());
                }
            } else if let Some(v) = t.strip_prefix("Sample Specification:") {
                if spec.is_none() {
                    spec = Some(v.trim().to_string());
                }
            }
        }
        let Some(name) = name else { continue };
        if name != device {
            continue;
        }
        let sample_spec = spec.unwrap_or_default();
        let (sample_format, channels, rate) = parse_sample_spec(&sample_spec).unwrap_or_default();
        return Some(PulseSource { name, sample_format, channels, rate, sample_spec });
    }
    None
}

impl Default for PulseSource {
    fn default() -> Self {
        Self { name: String::new(), sample_format: String::new(), channels: 0, rate: 0, sample_spec: String::new() }
    }
}

fn quoted_prop<'a>(line: &'a str, key: &str) -> Option<&'a str> {
    let needle = format!("{key} = \"");
    let idx = line.find(&needle)?;
    let rest = &line[idx + needle.len()..];
    let end = rest.find('"')?;
    let value = &rest[..end];
    if value.is_empty() || value.chars().any(|c| c.is_control()) { None } else { Some(value) }
}

/// Select an unmuted `Source Output` carrying a `connection_id`. Only streams
/// that look like the ER6 natp/VR voice source are accepted (application.name
/// contains natp/vr, or connection_id starts with VR:); unrelated unmuted
/// streams are skipped so other audio applications cannot donate their id.
/// Raw pactl output is never logged.
pub fn find_source_output_cid(text: &str) -> Option<String> {
    for block in text.split("Source Output #").skip(1) {
        let unmuted = block.lines().any(|l| l.trim() == "Mute: no");
        if !unmuted {
            continue;
        }
        let mut cid = None;
        let mut app = None;
        for line in block.lines() {
            if cid.is_none() {
                cid = quoted_prop(line, "connection_id").map(str::to_string);
            }
            if app.is_none() {
                app = quoted_prop(line, "application.name").map(str::to_string);
            }
        }
        let Some(cid) = cid else { continue };
        let app_l = app.unwrap_or_default().to_ascii_lowercase();
        let cid_l = cid.to_ascii_lowercase();
        if app_l.contains("natp") || app_l.contains("vr") || cid_l.starts_with("vr:") {
            return Some(cid);
        }
    }
    None
}

/// Positive aplay verbose marker printed only after the PCM device was opened
/// and its hardware setup was established. `aplay -v` on common ALSA versions
/// prints "Hardware PCM card ..." / "Its setup is:"; `--dump-hw-params` prints
/// "HW Params ...". None of these appear on an open failure.
pub fn is_aplay_opened_line(line: &str) -> bool {
    let l = line.trim_start().to_ascii_lowercase();
    if l.starts_with("its setup is:") || l.starts_with("hardware pcm card") {
        return true;
    }
    if l.starts_with("plug pcm:") {
        return l["plug pcm:".len()..].trim_start().starts_with("hardware pcm card");
    }
    l.starts_with("hardware params") || l.starts_with("hw params")
}

/// Classify PulseAudio client errors from stderr.
pub fn classify_pulse_error(stderr: &str) -> &'static str {
    let l = stderr.to_ascii_lowercase();
    if l.contains("permission denied") || l.contains("access denied") {
        "permission_denied"
    } else if l.contains("connection failure") || l.contains("connection refused") || l.contains("no such file") || l.contains("daemon") {
        "pulse_unavailable"
    } else {
        "pactl_failed"
    }
}

/// Classify ALSA `aplay` stderr lines. Device occupancy is reported separately
/// from mixer/route problems (the latter are the audio keeper's domain).
pub fn classify_aplay_line(line: &str) -> Option<&'static str> {
    let l = line.to_ascii_lowercase();
    if l.contains("device or resource busy") || l.contains("resource busy") || l.contains("device busy") {
        Some("device_busy")
    } else if l.contains("permission denied") || l.contains("access denied") {
        Some("permission_denied")
    } else if l.contains("no such file") || l.contains("no such device") {
        Some("device_missing")
    } else if l.contains("audio open error") || l.contains("open error") || l.contains("cannot open") || l.contains("failed to open") {
        Some("open_error")
    } else {
        None
    }
}

pub fn sanitize_reason(reason: &str) -> String {
    reason
        .chars()
        .filter(|c| c.is_ascii_alphanumeric() || *c == '_' || *c == '-')
        .take(40)
        .collect()
}

/// Consumer -> receiver microphone state notification (kind 129 JSON).
pub fn mic_status_feedback(stage: &str, generation: u64, reason: &str, attempts: u32, will_retry: bool) -> Vec<u8> {
    let stage = match stage {
        "starting" | "streaming" | "failed" | "stopped" => stage,
        _ => "failed",
    };
    let reason = sanitize_reason(reason);
    let retry = if will_retry { "true" } else { "false" };
    feedback_record(&format!(
        "{{\"type\":\"mic-status\",\"stage\":\"{stage}\",\"generation\":{generation},\"reason\":\"{reason}\",\"attempts\":{attempts},\"will_retry\":{retry}}}"
    ))
}

/// Consumer -> receiver audio pipeline state notification (kind 129 JSON).
pub fn audio_status_feedback(stage: &str, reason: &str) -> Vec<u8> {
    let stage = match stage {
        "alive" | "opened" | "error" | "exit" | "stopped" => stage,
        _ => "error",
    };
    let reason = sanitize_reason(reason);
    feedback_record(&format!("{{\"type\":\"audio-status\",\"stage\":\"{stage}\",\"reason\":\"{reason}\"}}"))
}

#[cfg(test)]
mod diagnostic_tests {
    use super::*;

    const SOURCES: &str = "Source #0\n\tState: SUSPENDED\n\tName: alsa_output.foo\n\tSample Specification: float32le 2ch 48000Hz\nSource #1\n\tState: RUNNING\n\tName: alsa_input.multicapture\n\tSample Specification: s16le 4ch 48000Hz\n\tMute: no\n";

    #[test]
    fn pulse_source_parses_actual_format() {
        let s = find_pulse_source(SOURCES, "alsa_input.multicapture").unwrap();
        assert_eq!(s.name, "alsa_input.multicapture");
        assert_eq!(s.sample_format, "s16le");
        assert_eq!(s.channels, 4);
        assert_eq!(s.rate, 48000);
        assert!(find_pulse_source(SOURCES, "missing").is_none());
        assert_eq!(parse_sample_spec("s16le 2ch 44100Hz"), Some(("s16le".into(), 2, 44100)));
        assert!(parse_sample_spec("garbage").is_none());
    }

    #[test]
    fn source_output_cid_skips_muted_blocks_and_uses_first_unmuted() {
        let out = "Source Output #1\n\tMute: yes\n\tProperties:\n\t\tconnection_id = \"WRONG:1\"\nSource Output #2\n\tMute: no\n\tProperties:\n\t\tapplication.name = \"vr\"\n\t\tconnection_id = \"VR:MIC-35\"\nSource Output #3\n\tMute: no\n\tProperties:\n\t\tconnection_id = \"SECOND:2\"\n";
        assert_eq!(find_source_output_cid(out), Some("VR:MIC-35".into()));
        let muted = "Source Output #1\n\tMute: yes\n\t\tconnection_id = \"MUTED:1\"\nSource Output #2\n\tMute: yes\n\t\tconnection_id = \"MUTED:2\"\n";
        assert_eq!(find_source_output_cid(muted), None);
        assert_eq!(find_source_output_cid(""), None);
        let unrelated = "Source Output #1\n\tMute: no\n\tProperties:\n\t\tapplication.name = \"music\"\n\t\tconnection_id = \"MUSIC:1\"\nSource Output #2\n\tMute: no\n\tProperties:\n\t\tapplication.name = \"natp.exe\"\n\t\tconnection_id = \"CUSTOM:9\"\n";
        assert_eq!(find_source_output_cid(unrelated), Some("CUSTOM:9".into()));
        let only_unrelated = "Source Output #1\n\tMute: no\n\tProperties:\n\t\tapplication.name = \"music\"\n\t\tconnection_id = \"MUSIC:1\"\n";
        assert_eq!(find_source_output_cid(only_unrelated), None);
    }

    #[test]
    fn aplay_errors_are_classified() {
        assert_eq!(classify_aplay_line("audio open error: Device or resource busy"), Some("device_busy"));
        assert_eq!(classify_aplay_line("audio open error: Permission denied"), Some("permission_denied"));
        assert_eq!(classify_aplay_line("audio open error: No such file or directory"), Some("device_missing"));
        assert_eq!(classify_aplay_line("audio open error: Invalid argument"), Some("open_error"));
        assert_eq!(classify_aplay_line("Playing raw data 'stdin' : Signed 16 bit"), None);
        assert!(is_aplay_opened_line("Hardware Params: Format: S16_LE"));
        assert!(is_aplay_opened_line("HW Params of device \"default\":"));
        assert!(!is_aplay_opened_line("unable to open hardware params"));
        assert!(!is_aplay_opened_line("cannot open hw params"));
        assert!(is_aplay_opened_line("Hardware PCM card 0 'rockchip' device 0 subdevice 0"));
        assert!(is_aplay_opened_line("  Hardware PCM card 0 'rockchip' device 0 subdevice 0"));
        assert!(is_aplay_opened_line("Plug PCM: Hardware PCM card 0 'rockchip' device 0 subdevice 0"));
        assert!(is_aplay_opened_line("  Its setup is:"));
        assert!(!is_aplay_opened_line("error: its setup is:"));
        assert!(!is_aplay_opened_line("audio open error: its setup is:"));
        assert!(!is_aplay_opened_line("Plug PCM: error: Hardware PCM card 0"));
        assert!(!is_aplay_opened_line("Plug PCM: unable to open hardware PCM card"));
        assert!(!is_aplay_opened_line("unable to open hardware PCM"));
        assert!(!is_aplay_opened_line("unable to open hardware PCM card"));
        assert!(!is_aplay_opened_line("audio open error: unable to open hardware PCM card"));
        assert!(!is_aplay_opened_line("Playing raw data 'stdin' : Signed 16 bit"));
        assert_eq!(classify_pulse_error("Connection failure: Connection refused"), "pulse_unavailable");
        assert_eq!(classify_pulse_error("Permission denied"), "permission_denied");
        assert_eq!(classify_pulse_error("weird error"), "pactl_failed");
    }

    #[test]
    fn status_feedback_layout_is_kind129_json() {
        let r = mic_status_feedback("streaming", 7, "source_missing", 2, true);
        assert_eq!(&r[0..4], &((r.len() - 4) as u32).to_le_bytes());
        assert_eq!(&r[4..8], &[129, 0, 0, 0]);
        assert_eq!(&r[8..16], &0u64.to_le_bytes());
        assert_eq!(
            &r[16..],
            br#"{"type":"mic-status","stage":"streaming","generation":7,"reason":"source_missing","attempts":2,"will_retry":true}"#
        );
        let bad = mic_status_feedback("bogus", 1, "bad reason\"\n", 1, false);
        assert_eq!(
            &bad[16..],
            br#"{"type":"mic-status","stage":"failed","generation":1,"reason":"badreason","attempts":1,"will_retry":false}"#
        );
        let a = audio_status_feedback("error", "device_busy");
        assert_eq!(&a[16..], br#"{"type":"audio-status","stage":"error","reason":"device_busy"}"#);
    }
}
