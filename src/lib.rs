//! Linux wireless HiCar receiver. See docs/media-protocol.md for output integration.
#![recursion_limit = "256"]

/// Logging macros that never panic. `println!`/`eprintln!` panic when the write
/// fails (ENOSPC on a full `/data`, EPIPE); with `panic = "abort"` in the release
/// profile one full disk aborted the whole receiver and dropped the session. A
/// full disk must degrade logging, not the receiver.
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

pub mod hicar;
