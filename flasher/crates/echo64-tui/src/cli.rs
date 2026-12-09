// SPDX-License-Identifier: GPL-2.0-only
//! Zero-dependency CLI parser and subcommands (`prep`, `ramboot`, `backup`, `setup-linux`)
//! sharing `echo64-core` with the TUI.

use std::path::PathBuf;
use std::sync::atomic::AtomicBool;

use crossterm::terminal::{disable_raw_mode, enable_raw_mode};

use echo64_core::boards::BoardName;
use echo64_core::release::{build_http_client, fetch_verified_boot_fit, fetch_verified_release_sums};
use echo64_core::runner::{
    boot_and_probe, prepare_firmware_8349, resolve_device_id, run_backup, BootEntryMode,
    ConnectedDevice, WorkflowMode,
};
use echo64_core::transport::mock::{MockFault, MockTransport};
use echo64_core::transport::{DeviceTransport, FastbootInfo, LogLevel, NativeTransport};
use echo64_core::ubi::DEFAULT_BACKUP_VOLUMES;
use echo64_core::workspace::Workspace;

use crate::shell::run_interactive_rescue_shell;

const HELP: &str = "\
echo64 — Native TUI & CLI flasher for 64-bit Linux on MT8519 Echo devices (cannoli / churro)

USAGE:
  echo64 [OPTIONS] [COMMAND]

OPTIONS:
  --dir <PATH>              Workspace directory (defaults to current directory)
  --mock                    Use built-in mock hardware transport (zero USB I/O)
  --skip-bl2                Skip BL2 stage (device already in unlocked Fastboot)
  --attach-console <PORT>   Attach directly to an already-booted Linux /dev/ttyGS0 console
  -h, --help                Print help
  -V, --version             Print version

COMMANDS:
  prep [--board cannoli|churro|all]       Prepare verified 8349 bootloader + TEE
  rescue --board <BOARD> [FIT]            RAM-boot bare Linux 6.12 rescue environment & open USB shell
  ramboot --board <BOARD> [FIT]           Zero-flash RAM-boot of Linux 6.12 FIT
  backup --board <BOARD> [--device ID]    Stream verified UBI backup to devices/<serial>/backups/
  setup-linux                             Print Linux udev & ModemManager ignore rules";

#[derive(Debug, Default)]
pub struct Cli {
    pub dir: Option<PathBuf>,
    pub mock: bool,
    pub skip_bl2: bool,
    pub attach_console: Option<PathBuf>,
    pub command: Option<Commands>,
}

#[derive(Debug)]
pub enum Commands {
    Prep { board: String },
    Rescue { board: BoardName, fit: Option<PathBuf> },
    Ramboot { board: BoardName, fit: Option<PathBuf> },
    Backup { board: BoardName, device: Option<String> },
    SetupLinux,
}

fn take_val(it: &mut impl Iterator<Item = String>, flag: &str) -> Result<String, String> {
    it.next().ok_or_else(|| format!("missing value for {flag}"))
}

impl Cli {
    pub fn parse() -> Result<Self, String> {
        Self::parse_from(std::env::args().skip(1).collect())
    }

    pub fn parse_from(raw: Vec<String>) -> Result<Self, String> {
        let mut cli = Cli::default();
        let mut rest = Vec::new();
        let mut it = raw.into_iter().peekable();
        while let Some(arg) = it.next() {
            match arg.as_str() {
                "-h" | "--help" => {
                    println!("{HELP}");
                    std::process::exit(0);
                }
                "-V" | "--version" => {
                    println!("echo64 {}", env!("CARGO_PKG_VERSION"));
                    std::process::exit(0);
                }
                "--dir" => cli.dir = Some(PathBuf::from(take_val(&mut it, "--dir")?)),
                "--mock" => cli.mock = true,
                "--skip-bl2" => cli.skip_bl2 = true,
                "--attach-console" => {
                    cli.attach_console = Some(PathBuf::from(take_val(&mut it, "--attach-console")?));
                }
                other => rest.push(other.to_string()),
            }
        }
        let mut sit = rest.into_iter();
        if let Some(sub) = sit.next() {
            cli.command = Some(match sub.as_str() {
                "setup-linux" => Commands::SetupLinux,
                "prep" => {
                    let mut board = "all".to_string();
                    while let Some(a) = sit.next() {
                        match a.as_str() {
                            "--board" => board = take_val(&mut sit, "--board")?,
                            other => return Err(format!("unknown prep argument '{other}'")),
                        }
                    }
                    Commands::Prep { board }
                }
                "rescue" | "ramboot" => {
                    let is_rescue = sub == "rescue";
                    let mut board: Option<BoardName> = None;
                    let mut fit: Option<PathBuf> = None;
                    while let Some(a) = sit.next() {
                        match a.as_str() {
                            "--board" => board = Some(take_val(&mut sit, "--board")?.parse()?),
                            other if !other.starts_with('-') && fit.is_none() => {
                                fit = Some(PathBuf::from(other));
                            }
                            other => return Err(format!("unknown {sub} argument '{other}'")),
                        }
                    }
                    let board = board.ok_or_else(|| format!("{sub} requires --board cannoli|churro"))?;
                    if is_rescue {
                        Commands::Rescue { board, fit }
                    } else {
                        Commands::Ramboot { board, fit }
                    }
                }
                "backup" => {
                    let mut board: Option<BoardName> = None;
                    let mut device: Option<String> = None;
                    while let Some(a) = sit.next() {
                        match a.as_str() {
                            "--board" => board = Some(take_val(&mut sit, "--board")?.parse()?),
                            "--device" => device = Some(take_val(&mut sit, "--device")?),
                            other => return Err(format!("unknown backup argument '{other}'")),
                        }
                    }
                    let board = board.ok_or("backup requires --board cannoli|churro")?;
                    Commands::Backup { board, device }
                }
                other => return Err(format!("unknown command '{other}' (run `echo64 --help`)")),
            });
        }
        Ok(cli)
    }
}

fn log_stderr(lvl: LogLevel, src: &str, msg: &str) {
    let tag = match lvl {
        LogLevel::Info => "INFO",
        LogLevel::Warn => "WARN",
        LogLevel::Error => "ERR ",
    };
    eprintln!("[{tag}] [{src}] {msg}");
}

fn ensure_ram_uboot(ws: &Workspace, board: BoardName) -> Result<Vec<u8>, String> {
    if let Some((_, ram, _, _)) = ws.load_built_firmware(board)? {
        return Ok(ram);
    }
    prepare_firmware_8349(ws, board, |lvl, msg| log_stderr(lvl, "prep", msg))?;
    ws.load_built_firmware(board)?
        .map(|(_, ram, _, _)| ram)
        .ok_or_else(|| "built firmware missing after prep".to_string())
}

fn fetch_or_read_boot_fit(
    ws: &Workspace,
    board: BoardName,
    fit: Option<&PathBuf>,
) -> Result<Vec<u8>, String> {
    if let Some(p) = fit {
        return std::fs::read(p).map_err(|e| format!("read {}: {e}", p.display()));
    }
    let client = build_http_client();
    let sums = fetch_verified_release_sums(&client, &ws.releases_dir())?;
    let (_, bytes, _) = fetch_verified_boot_fit(&client, &ws.releases_dir(), &sums, board)?;
    Ok(bytes)
}

fn connect_cli(
    cli: &Cli,
    ws: &Workspace,
    board: BoardName,
    workflow: WorkflowMode,
    fit: Option<&PathBuf>,
    cancel: &AtomicBool,
) -> Result<(Option<FastbootInfo>, Option<ConnectedDevice>), String> {
    let ram_uboot = ensure_ram_uboot(ws, board)?;
    let attach = workflow != WorkflowMode::RamBoot && cli.attach_console.is_some();
    let boot_fit = if attach { None } else { Some(fetch_or_read_boot_fit(ws, board, fit)?) };
    let entry = if attach {
        BootEntryMode::AttachConsole
    } else if cli.skip_bl2 {
        BootEntryMode::SkipBl2
    } else {
        BootEntryMode::Full
    };
    let mut transport: Box<dyn DeviceTransport> = if cli.mock {
        Box::new(MockTransport::new(board, MockFault::None))
    } else {
        Box::new(NativeTransport)
    };
    let mut log = |lvl: LogLevel, src: &str, msg: &str| log_stderr(lvl, src, msg);
    let mut prog = |done: u64, total: u64, detail: &str| {
        #[allow(clippy::manual_is_multiple_of)]
        if done == total || (workflow == WorkflowMode::RamBoot && done % (256 * 1024) == 0) {
            eprintln!("[PROG] {detail}: {done}/{total} B");
        }
    };
    boot_and_probe(
        transport.as_mut(),
        board,
        entry,
        workflow,
        Some(&ram_uboot),
        boot_fit.as_deref(),
        if attach { cli.attach_console.as_deref() } else { None },
        cancel,
        &mut log,
        &mut prog,
    )
}

pub fn run_subcommand(cli: &Cli, cmd: &Commands) -> Result<(), String> {
    if let Commands::SetupLinux = cmd {
        println!(
            "# Save to /etc/udev/rules.d/99-echo64.rules, then run:\n\
             #   sudo udevadm control --reload-rules && sudo udevadm trigger\n\
             #   sudo usermod -aG dialout \"$USER\"   # (or uucp on Arch)\n\n\
             SUBSYSTEM==\"tty\", ATTRS{{idVendor}}==\"0e8d\", ATTRS{{idProduct}}==\"2000\", MODE=\"0666\", ENV{{ID_MM_DEVICE_IGNORE}}=\"1\"\n\
             SUBSYSTEM==\"usb\", ATTR{{idVendor}}==\"0e8d\", ATTR{{idProduct}}==\"2000\", MODE=\"0666\", ENV{{ID_MM_DEVICE_IGNORE}}=\"1\"\n\
             SUBSYSTEM==\"usb\", ATTR{{idVendor}}==\"1949\", MODE=\"0666\"\n\
             SUBSYSTEM==\"tty\", ATTRS{{idVendor}}==\"0525\", ATTRS{{idProduct}}==\"a4a7\", MODE=\"0666\", ENV{{ID_MM_DEVICE_IGNORE}}=\"1\"\n\
             SUBSYSTEM==\"tty\", ATTRS{{idVendor}}==\"0525\", ATTRS{{idProduct}}==\"a4a6\", MODE=\"0666\", ENV{{ID_MM_DEVICE_IGNORE}}=\"1\""
        );
        return Ok(());
    }

    let root = match &cli.dir {
        Some(d) => d.clone(),
        None => std::env::current_dir().map_err(|e| format!("cannot get cwd: {e}"))?,
    };
    let ws = Workspace::open_or_init(root)?;
    let cancel = AtomicBool::new(false);

    match cmd {
        Commands::Prep { board } => {
            let targets: Vec<BoardName> = if board.eq_ignore_ascii_case("all") {
                BoardName::ALL.to_vec()
            } else {
                vec![board.parse()?]
            };
            for b in targets {
                prepare_firmware_8349(&ws, b, |lvl, msg| log_stderr(lvl, "prep", msg))?;
            }
            Ok(())
        }
        Commands::Rescue { board, fit } => {
            let (_, connected) = connect_cli(cli, &ws, *board, WorkflowMode::RescueShell, fit.as_ref(), &cancel)?;
            let mut dev = connected.ok_or("failed to connect to USB rescue console")?;
            enable_raw_mode().map_err(|e| format!("failed to enable terminal raw mode: {e}"))?;
            let res = run_interactive_rescue_shell(&mut dev);
            let _ = disable_raw_mode();
            res
        }
        Commands::Ramboot { board, fit } => {
            let (fb, _) = connect_cli(cli, &ws, *board, WorkflowMode::RamBoot, fit.as_ref(), &cancel)?;
            if let Some(info) = fb {
                eprintln!(
                    "RAM-boot complete on {} (max-download={} B).",
                    info.product, info.max_download_size
                );
            }
            Ok(())
        }
        Commands::Backup { board, device } => {
            let (_, connected) = connect_cli(cli, &ws, *board, WorkflowMode::Backup, None, &cancel)?;
            let mut dev = connected.ok_or("failed to connect to USB gadget")?;
            let device_id = resolve_device_id(&dev, device.as_deref())?;
            let vols: Vec<String> = DEFAULT_BACKUP_VOLUMES.iter().map(|s| (*s).to_string()).collect();
            let mut log = |lvl: LogLevel, src: &str, msg: &str| log_stderr(lvl, src, msg);
            let mut prog = |done: u64, total: u64, detail: &str| {
                if done == total {
                    eprintln!("[PROG] {detail}: {done}/{total} B");
                }
            };
            let bkp = run_backup(&ws, &device_id, *board, WorkflowMode::Backup, &mut dev, &vols, &cancel, &mut log, &mut prog)?;
            eprintln!("Backup saved to {}", bkp.backup_dir.display());
            Ok(())
        }
        Commands::SetupLinux => unreachable!(),
    }
}
