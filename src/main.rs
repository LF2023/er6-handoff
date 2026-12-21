use hellocar::logln;
use serde_json::json;

fn help() {
    logln!("HelloCar {} — Linux wireless HiCar receiver", env!("CARGO_PKG_VERSION"));
    logln!("Usage: hellocar run --network-interface IFACE (--peer MAC | --pair SECONDS) [OPTIONS]");
    logln!("       hellocar identity-init [--identity PATH] [--name NAME]");
    logln!("  --identity PATH       Private persisted identity and fixed PIN");
    logln!("  --auth-store PATH     Persistent native authentication key directory");
    logln!("  --auth-library PATH   Native HiChain compatibility library");
    logln!("  --live-socket PATH    Connect to a local media consumer (Unix socket)");
    logln!("  --audio-binary PATH   Audio-only FFmpeg or a system FFmpeg executable");
    logln!("  --adapter PATH        BlueZ adapter path (default /org/bluez/hci0)");
    logln!("  --duration SECONDS    Stop after this duration; 0 runs until signalled");
    logln!("  --managed-handoff    On SIGUSR1, release radio without restoring the prior Wi-Fi profile");
    logln!("Developer commands: codec, identity-check; private workers are launched internally.");
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.is_empty() || args.iter().any(|a| a == "--help" || a == "-h") || args[0] == "help" {
        help(); return;
    }
    if args == ["--version"] || args == ["version"] {
        logln!("hellocar {}", env!("CARGO_PKG_VERSION")); return;
    }
    if let Err(error) = hellocar::hicar::run(&args) {
        let line = json!({"event":"hicar_error","detail":error}).to_string();
        logln!("{}", hellocar::hicar::backend::redact_log(&line));
        std::process::exit(1);
    }
}
