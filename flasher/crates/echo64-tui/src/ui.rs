// SPDX-License-Identifier: GPL-2.0-only
//! Old-school functional `ratatui` renderer with exact hit-rect registration for mouse clicks,
//! highlighted focus rows for arrow/vim navigation, and a scrollable docked console log.

use ratatui::layout::{Constraint, Direction, Layout, Rect};
use ratatui::style::{Color, Modifier, Style};
use ratatui::text::{Line, Span};
use ratatui::widgets::{Block, Borders, Clear, Gauge, List, ListItem, Paragraph, Tabs, Wrap};
use ratatui::Frame;

use echo64_core::apk::OPTIONAL_PACKAGES;
use echo64_core::boards::BoardName;
use echo64_core::runner::{BootEntryMode, WorkflowMode};
use echo64_core::seed::{validate_esphome_key, SshSeedMode, WifiSeedMode};
use echo64_core::transport::LogLevel;
use echo64_core::ubi::DEFAULT_RESTORE_VOLUMES;

use crate::app::{App, ClickTarget, InputField, Screen};

const STEP_TITLES: &[&str] = &[
    " 1. Device ",
    " 2. Software ",
    " 3. Connect ",
    " 4. Backup ",
    " 5. Flash ",
    " 6. Done ",
];

fn fg(color: Color) -> Style {
    Style::default().fg(color)
}

fn bold(color: Color) -> Style {
    Style::default().fg(color).add_modifier(Modifier::BOLD)
}

pub fn draw(frame: &mut Frame, app: &mut App) {
    app.hit_map.clear();
    let console_h = if app.console_expanded { 16 } else { 8 };
    let chunks = Layout::default()
        .direction(Direction::Vertical)
        .constraints([
            Constraint::Length(3),
            Constraint::Min(12),
            Constraint::Length(console_h),
            Constraint::Length(1),
        ])
        .split(frame.area());

    app.hit_map.main_area = chunks[1];
    app.hit_map.console_area = chunks[2];

    draw_header(frame, app, chunks[0]);
    draw_main(frame, app, chunks[1]);
    draw_console(frame, app, chunks[2]);
    draw_footer(frame, app, chunks[3]);

    if app.active_input == InputField::WriteConfirm {
        draw_write_modal(frame, app);
    }
}

fn draw_header(frame: &mut Frame, app: &mut App, area: Rect) {
    let ws_label = app
        .ws
        .as_ref()
        .map(|w| w.root.display().to_string())
        .unwrap_or_else(|| app.cwd.display().to_string());
    let mode_tag = if app.use_mock { " [MOCK]" } else { "" };
    let unit_tag = match app.effective_serial() {
        Some(ser) if !app.device_label.trim().is_empty() => {
            format!("{ser} ({})", app.device_label.trim())
        }
        Some(ser) => ser,
        None => "auto-serial".to_string(),
    };
    let title = format!(
        " echo64 v{} │ {} │ {}{} │ {} ",
        env!("CARGO_PKG_VERSION"),
        app.board.as_str(),
        unit_tag,
        mode_tag,
        ws_label
    );

    let tabs = Tabs::new(STEP_TITLES.iter().copied())
        .block(Block::default().borders(Borders::ALL).title(title))
        .select(app.screen.step_index().unwrap_or(0))
        .highlight_style(bold(Color::Black).bg(Color::Cyan))
        .padding("", "")
        .divider("→");
    frame.render_widget(tabs, area);

    let (mut cur_x, tab_y, max_x) = (area.x + 1, area.y + 1, area.x + area.width.saturating_sub(1));
    for (idx, label) in STEP_TITLES.iter().enumerate() {
        let w = label.chars().count() as u16;
        if cur_x < max_x {
            let clamped_w = w.min(max_x.saturating_sub(cur_x));
            app.hit_map
                .push(Rect::new(cur_x, tab_y, clamped_w, 1), ClickTarget::StepTab(idx));
        }
        cur_x = cur_x.saturating_add(w).saturating_add(1);
    }
}

struct RowBuilder {
    lines: Vec<Line<'static>>,
    row_targets: Vec<(usize, usize)>,
    focused_line: Option<usize>,
    focus_idx: usize,
}

impl RowBuilder {
    fn new(focus_idx: usize) -> Self {
        Self {
            lines: Vec::new(),
            row_targets: Vec::new(),
            focused_line: None,
            focus_idx,
        }
    }

    fn title(&mut self, text: impl Into<String>, color: Color) {
        self.lines.push(Line::styled(text.into(), bold(color)));
        self.blank();
    }

    fn text(&mut self, line: impl Into<Line<'static>>) {
        self.lines.push(line.into());
    }

    fn blank(&mut self) {
        self.lines.push(Line::from(""));
    }

    fn item(&mut self, idx: usize, spans: Vec<Span<'static>>) {
        let focused = idx == self.focus_idx;
        let line_idx = self.lines.len();
        self.row_targets.push((line_idx, idx));
        if focused {
            self.focused_line = Some(line_idx);
        }
        let mut all = Vec::with_capacity(spans.len() + 1);
        if focused {
            all.push(Span::styled(" ▸ ", bold(Color::Black).bg(Color::Cyan)));
            for s in spans {
                all.push(Span::styled(
                    s.content,
                    s.style.bg(Color::DarkGray).add_modifier(Modifier::BOLD),
                ));
            }
        } else {
            all.push(Span::raw("   "));
            all.extend(spans);
        }
        self.lines.push(Line::from(all));
    }

    fn kv(&mut self, idx: usize, key: &'static str, val: impl Into<String>) {
        self.item(idx, vec![Span::styled(key, fg(Color::Yellow)), Span::raw(val.into())]);
    }

    fn btn(&mut self, idx: usize, label: impl Into<String>, color: Color) {
        self.item(idx, vec![Span::styled(label.into(), bold(color))]);
    }

    fn back(&mut self, idx: usize, label: &'static str) {
        self.item(idx, vec![Span::styled(label, fg(Color::DarkGray))]);
    }
}

fn draw_main(frame: &mut Frame, app: &mut App, area: Rect) {
    let mut rb = RowBuilder::new(app.focus_idx);

    if let Some(ref err) = app.last_error {
        rb.text(Line::from(vec![
            Span::styled(" ERROR: ", bold(Color::White).bg(Color::Red)),
            Span::styled(format!(" {err}"), fg(Color::Red)),
        ]));
        rb.blank();
    }

    match app.screen {
        Screen::InitWorkspace => {
            rb.title("First Start — Choose Workspace Directory", Color::Cyan);
            rb.text(format!("Current directory: {}", app.cwd.display()));
            rb.text(if app.cwd_is_empty {
                "Directory is empty — safe to initialize directly here."
            } else {
                "Directory already contains files — creating a subfolder keeps it tidy."
            });
            rb.blank();
            rb.item(0, vec![Span::raw(format!("1. Use current directory directly ({})", app.cwd.display()))]);
            rb.item(
                1,
                vec![Span::raw(format!(
                    "2. Create subfolder one level deeper ({})",
                    app.cwd.join("echo64-workspace").display()
                ))],
            );
        }

        Screen::FirstStartPrep => {
            rb.title("First Start — Prepare Official 8349 Firmware", Color::Cyan);
            rb.text("Slices ~1.1 MiB via HTTP Range (or uses any .bin in firmware/stock/), extracts verified TEE,");
            rb.text("and builds + BL2 RSA-PSS verifies uboot_a.img & uboot-ram.img.");
            rb.blank();
            rb.item(0, vec![Span::raw("1. Prepare Echo Dot 5th Gen (cannoli)")]);
            rb.item(1, vec![Span::raw("2. Prepare Echo Pop 1st Gen (churro)")]);
            rb.item(2, vec![Span::raw("3. Prepare Both cannoli & churro")]);
            rb.back(3, "Skip to main workflow [s]");
        }

        Screen::Step1Device => {
            rb.title("1. Choose Echo Unit, Model & Action", Color::Cyan);
            let unit_label = match app.selected_device_idx.and_then(|i| app.known_devices.get(i)) {
                Some(proj) => {
                    let nick = proj
                        .label
                        .as_deref()
                        .filter(|l| !l.trim().is_empty())
                        .map(|l| format!(" [{l}]"))
                        .unwrap_or_default();
                    format!("{}{} ({}, {} backup(s))", proj.serial, nick, proj.board.as_str(), proj.backups.len())
                }
                None => format!("New Echo (auto-detect serial on connect; {} saved)", app.known_devices.len()),
            };
            rb.kv(0, "Echo unit:    ", format!("◀ {unit_label} ▶"));
            rb.kv(1, "Model:        ", format!("◀ {} ({}) ▶", app.board.spec().model, app.board.as_str()));
            let action_txt = match app.workflow {
                WorkflowMode::Install => "Install echo64 (backup first, then flash)",
                WorkflowMode::Backup => "Backup Only (zero flash writes)",
                WorkflowMode::Restore => "Restore Saved Backup",
                WorkflowMode::RescueShell => "RAM-Boot Rescue Shell (bare Linux 6.12 shell in RAM, zero flash writes)",
                WorkflowMode::RamBoot => "RAM-Boot Test (boot installed rootfs with Linux 6.12 FIT)",
                WorkflowMode::Repair => "Repair Interrupted Install",
            };
            rb.kv(2, "Action:       ", format!("◀ {action_txt} ▶"));
            let dir_preview = match app.effective_serial() {
                Some(ser) => format!("devices/{ser}/"),
                None => "devices/<serial>/ (auto on connect)".to_string(),
            };
            rb.item(
                3,
                vec![
                    Span::styled("Nickname:     ", fg(Color::Yellow)),
                    Span::raw(format!(
                        "{}{}",
                        if app.device_label.is_empty() { "<optional>" } else { &app.device_label },
                        if app.active_input == InputField::DeviceLabel { "▎" } else { "" }
                    )),
                    Span::styled(format!("  → {dir_preview}"), fg(Color::Green)),
                ],
            );
            let fw = if app.board == BoardName::Cannoli { &app.cannoli_fw } else { &app.churro_fw };
            let fw_label = match fw {
                Some(m) => format!(
                    " READY (uboot={}… tee={}… RSA-PSS OK) — click/Enter to rebuild",
                    &m.uboot_nand_sha256[..10],
                    &m.tee_sha256[..10]
                ),
                None => " NOT PREPARED — click/Enter to download & build 8349 firmware".to_string(),
            };
            rb.kv(4, "8349 Firmware:", fw_label);
            if !app.interrupted_checkpoints.is_empty() {
                rb.blank();
                let cp_names: Vec<&str> = app.interrupted_checkpoints.iter().map(|c| c.device_name.as_str()).collect();
                rb.text(Line::styled(
                    format!("  ! Interrupted checkpoint(s) for [{}] — select unit & 'Repair' mode.", cp_names.join(", ")),
                    bold(Color::Yellow),
                ));
            }
            rb.blank();
            rb.btn(5, "[ Continue → Step 2: Software ]", Color::Green);
        }

        Screen::Step2Software => {
            if app.workflow == WorkflowMode::RescueShell {
                rb.title("2. Rescue Environment — Bare Linux 6.12 Boot FIT (No SquashFS / Wi-Fi / SSH Needed)", Color::Cyan);
            } else {
                rb.title("2. Software, Packages & Wi-Fi / SSH Credentials", Color::Cyan);
            }
            rb.item(
                0,
                vec![
                    Span::styled("Kernel FIT:   ", fg(Color::Yellow)),
                    match &app.boot_fit {
                        Some((lbl, b)) => Span::styled(
                            format!("{lbl} ({:.2} MiB) VERIFIED [refresh]", b.len() as f64 / 1_048_576.0),
                            fg(Color::Green),
                        ),
                        None => Span::styled("Not loaded — click/Enter to fetch signed releases", fg(Color::Red)),
                    },
                ],
            );
            rb.kv(1, "Preset:       ", format!("◀ {} ▶  (TECHO5 / Base / Full)", app.profile.as_str().to_uppercase()));
            for (i, pkg) in OPTIONAL_PACKAGES.iter().enumerate() {
                let checked = app.selected_optional.iter().any(|p| p == pkg.name);
                rb.item(
                    2 + i,
                    vec![
                        Span::styled(if checked { "[x] " } else { "[ ] " }, fg(if checked { Color::Green } else { Color::DarkGray })),
                        Span::raw(format!("{} — {}", pkg.label, pkg.description)),
                    ],
                );
            }
            let mut idx = 2 + OPTIONAL_PACKAGES.len();
            rb.kv(idx, "Prebuilt img: ", "[ Download RSA-4096 signed prebuilt .sqfs ]");
            idx += 1;
            rb.kv(idx, "Custom build: ", "[ Build custom ZSTD SquashFS natively from .apks ]");
            idx += 1;
            if let Some((lbl, src, b)) = &app.system_image {
                rb.text(Line::styled(
                    format!("   ✓ Ready: {lbl} ({:.2} MiB, {src})", b.len() as f64 / 1_048_576.0),
                    fg(Color::Green),
                ));
            }
            rb.blank();
            let cur = |f: InputField| if app.active_input == f { "▎" } else { "" };
            let wifi_mode_txt = match app.wifi_mode {
                WifiSeedMode::ReuseExisting => "◀ Reuse from Echo (previous TECHO5 / stock OS) ▶",
                WifiSeedMode::ConfigureNew => "◀ Configure new Wi-Fi ▶",
            };
            rb.kv(idx, "Wi-Fi source: ", wifi_mode_txt);
            idx += 1;
            match app.wifi_mode {
                WifiSeedMode::ConfigureNew => {
                    rb.kv(
                        idx,
                        "Wi-Fi SSID:   ",
                        format!("{}{}", if app.wifi_ssid.is_empty() { "<empty>" } else { &app.wifi_ssid }, cur(InputField::WifiSsid)),
                    );
                    idx += 1;
                    let mask = if app.wifi_psk.is_empty() { "<empty>".to_string() } else { "*".repeat(app.wifi_psk.len()) };
                    rb.kv(idx, "Wi-Fi Pass:   ", format!("{mask}{}", cur(InputField::WifiPsk)));
                    idx += 1;
                }
                WifiSeedMode::ReuseExisting => {
                    let (txt, color) = match app.connected.as_ref() {
                        Some(conn) => match &conn.existing_creds.wifi {
                            Some(w) => (format!("   ✓ Detected on Echo: {}", w.summary()), Color::Green),
                            None => (
                                "   ! No saved Wi-Fi found on Echo — switch Wi-Fi source to Configure new".to_string(),
                                Color::Red,
                            ),
                        },
                        None => (
                            "   Will auto-detect & reuse saved Wi-Fi on /data when Echo connects (passphrase never leaves device)".to_string(),
                            Color::DarkGray,
                        ),
                    };
                    rb.text(Line::styled(txt, fg(color)));
                }
            }
            let cc_label = if app.wifi_mode == WifiSeedMode::ReuseExisting {
                format!(
                    " {}{} (optional for stock OS / wifi.conf import)",
                    if app.wifi_country.is_empty() { "<keep>" } else { &app.wifi_country },
                    cur(InputField::WifiCountry)
                )
            } else {
                format!(" {}{}", app.wifi_country, cur(InputField::WifiCountry))
            };
            rb.kv(idx, "Wi-Fi Country:", cc_label);
            idx += 1;

            let ssh_mode_txt = match app.ssh_mode {
                SshSeedMode::ReuseExisting => "◀ Reuse from Echo (previous TECHO5 / echo64) ▶",
                SshSeedMode::ConfigureNew => "◀ Configure new / local SSH key ▶",
            };
            rb.kv(idx, "SSH source:   ", ssh_mode_txt);
            idx += 1;
            match app.ssh_mode {
                SshSeedMode::ConfigureNew => {
                    rb.kv(idx, "SSH Keygen:   ", "[ Generate new Ed25519 keypair in keys/ ]");
                    idx += 1;
                    rb.item(
                        idx,
                        vec![
                            Span::styled("SSH Import:   ", fg(Color::Yellow)),
                            if app.active_input == InputField::SshKeyPath {
                                Span::styled(format!("{}▎", app.ssh_pubkey_label), fg(Color::Cyan))
                            } else if app.ssh_pubkey_text.is_empty() {
                                Span::styled("Missing — click/Enter to enter .pub file path", fg(Color::Red))
                            } else {
                                Span::styled(format!("READY ({})", app.ssh_pubkey_label), fg(Color::Green))
                            },
                        ],
                    );
                    idx += 1;
                }
                SshSeedMode::ReuseExisting => {
                    let (txt, color) = match app.connected.as_ref() {
                        Some(conn) => match &conn.existing_creds.ssh {
                            Some(s) => (format!("   ✓ Detected on Echo: {}", s.summary()), Color::Green),
                            None => (
                                "   ! No existing SSH keys found on Echo — switch SSH source to Configure new".to_string(),
                                Color::Red,
                            ),
                        },
                        None => (
                            "   Will auto-detect & reuse authorized_keys on /data from previous TECHO5 / echo64".to_string(),
                            Color::DarkGray,
                        ),
                    };
                    rb.text(Line::styled(txt, fg(color)));
                }
            }
            rb.blank();
            let existing = app.connected.as_ref().map(|c| &c.existing_creds);

            let name_display = if !app.techo5_name.is_empty() || app.active_input == InputField::Techo5Name {
                format!("{}{}", app.techo5_name, cur(InputField::Techo5Name))
            } else if let Some(nm) = existing.and_then(|c| c.techo5_name.as_deref()) {
                format!("<keep existing: \"{nm}\">")
            } else {
                "<optional — keeps existing or default>".to_string()
            };
            rb.kv(idx, "TECHO5 name:  ", name_display);
            idx += 1;

            let host_display = if !app.hostname.is_empty() || app.active_input == InputField::Hostname {
                format!("{}{}", app.hostname, cur(InputField::Hostname))
            } else if app.techo5_name.trim().is_empty() && existing.is_some_and(|c| c.hostname.is_some()) {
                format!("<keep existing: {}>", app.effective_ssh_host())
            } else {
                format!("<auto: {}>", app.effective_ssh_host())
            };
            rb.kv(idx, "Hostname:     ", host_display);
            idx += 1;

            rb.kv(idx, "ESPHome key:  ", "[ Generate new 32-byte ESPHome / HA encryption key ]");
            idx += 1;

            let psk_span = if app.active_input == InputField::EsphomeKey {
                let masked = "*".repeat(app.esphome_key.len().min(32));
                Span::styled(
                    format!("{masked}▎ ({} chars, Enter to save, empty to keep existing)", app.esphome_key.len()),
                    fg(Color::Cyan),
                )
            } else if !app.esphome_key.trim().is_empty() {
                let k = app.esphome_key.trim();
                if validate_esphome_key(k).is_ok() {
                    // Valid base64 is pure ASCII, so byte slicing cannot split a character
                    Span::styled(
                        format!("SET {}…{} — will write /data/misc/echolocal/psk", &k[..4], &k[k.len() - 4..]),
                        fg(Color::Green),
                    )
                } else {
                    Span::styled(
                        format!("INVALID ({} chars) — click/Enter to edit or clear", k.chars().count()),
                        fg(Color::Red),
                    )
                }
            } else if existing.is_some_and(|c| c.has_esphome_key) {
                Span::styled("✓ Detected on Echo (will keep existing /data/misc/echolocal/psk)", fg(Color::Green))
            } else {
                Span::styled("<optional — keeps existing or echod auto-generates on boot>", fg(Color::DarkGray))
            };
            rb.item(idx, vec![Span::styled("ESPHome PSK:  ", fg(Color::Yellow)), psk_span]);
            idx += 1;

            let missing = app.software_ready_missing();
            rb.blank();
            if missing.is_empty() {
                rb.btn(idx, "[ Continue → Step 3: Connect & Boot ]", Color::Green);
            } else {
                rb.item(idx, vec![Span::styled(format!("Still needed: {}", missing.join(" · ")), fg(Color::Yellow))]);
            }
            idx += 1;
            rb.back(idx, "← Back to Step 1");
        }

        Screen::Step3Connect => {
            rb.title("3. Connect Echo & Boot Installer in RAM (Zero Flash Writes)", Color::Cyan);
            let mode_txt = match app.entry_mode {
                BootEntryMode::Full => "Full automatic (BL2 0e8d:2000 → Fastboot → USB Gadget)",
                BootEntryMode::SkipBl2 => "Skip BL2 (unit already in unlocked Fastboot)",
                BootEntryMode::AttachConsole => "Direct attach (unit already in Linux /dev/ttyGS0)",
            };
            rb.kv(0, "Boot path: ", format!("◀ {mode_txt} ▶"));
            rb.blank();
            rb.text("  1. Unplug your Echo's power cable for 5 seconds and connect USB.");
            rb.text("  2. Activate 'Start Connect & Boot' below to begin the 5 ms BL2 listener.");
            rb.text("  3. Plug power back in — BL2, Fastboot, and Linux 6.12 run automatically.");
            rb.blank();
            rb.btn(1, "[ Start Connect & Boot ]", Color::Green);
            rb.back(2, "← Back to Step 2");
        }

        Screen::Step4Backup => {
            rb.title("4. Verified Pre-Flash UBI Backup to Disk", Color::Cyan);
            let ser = app.effective_serial().unwrap_or_else(|| "<serial>".to_string());
            if let Some(ref conn) = app.connected {
                rb.text(format!(
                    "  Connected: {} | serial={ser} | ubi0 ro_mode={} | {} UBI volumes",
                    conn.session.label(),
                    conn.ubi_ro_mode,
                    conn.volumes.len()
                ));
                for t in &conn.tee_checks {
                    rb.text(format!(
                        "    {} : {}",
                        t.volume,
                        if t.matches_8349 { "8349 BL31 OK" } else { t.reason.as_deref().unwrap_or("needs 8349 upgrade") }
                    ));
                }
                let creds = &conn.existing_creds;
                if creds.userdata_mounted {
                    let wifi_desc = creds
                        .wifi
                        .as_ref()
                        .map(|w| w.summary())
                        .unwrap_or_else(|| "none found".to_string());
                    let ssh_desc = creds
                        .ssh
                        .as_ref()
                        .map(|s| s.summary())
                        .unwrap_or_else(|| "none found".to_string());
                    rb.text(format!("    /data Wi-Fi: {wifi_desc}"));
                    rb.text(format!("    /data SSH:   {ssh_desc}"));
                    if creds.techo5_name.is_some() || creds.hostname.is_some() {
                        rb.text(format!(
                            "    /data Name:  {} | Hostname: {}",
                            creds.techo5_name.as_deref().unwrap_or("<none>"),
                            creds.hostname.as_deref().unwrap_or("<auto>")
                        ));
                    }
                    if creds.has_esphome_key {
                        rb.text("    /data ESPHome: existing encryption key present (preserved unless replaced)");
                    }
                }
            }
            rb.blank();
            rb.text(format!("  Backups save to: devices/{ser}/backups/<timestamp>/ (SHA-256 readback verified)."));
            rb.blank();
            rb.btn(0, "[ Start Verified Backup ]", Color::Green);
            rb.back(1, "← Back to Step 3");
        }

        Screen::Step5Flash if app.workflow == WorkflowMode::Restore => {
            let ser = app.effective_serial().unwrap_or_else(|| "<serial>".to_string());
            rb.title(format!("5. Restore Saved Backup (devices/{ser}/backups/)"), Color::Cyan);
            rb.kv(
                0,
                "Firmware restore: ",
                format!(
                    "{} (default: {:?})",
                    if app.allow_firmware_restore { "ON — includes tee1/tee2/mcupm_a/scp_a!" } else { "OFF (safe)" },
                    DEFAULT_RESTORE_VOLUMES
                ),
            );
            rb.blank();
            for (i, (id, _, m)) in app.available_backups.iter().enumerate() {
                let mark = if i == app.selected_restore_idx { "(*)" } else { "( )" };
                rb.item(
                    1 + i,
                    vec![Span::raw(format!("{mark} {id}  board={}  pristine={}  ({} volumes)", m.board, m.pristine, m.volumes.len()))],
                );
            }
            rb.blank();
            let bcount = app.available_backups.len();
            rb.btn(bcount + 1, "[ Begin Restore (confirm WRITE) ]", Color::Yellow);
            rb.back(bcount + 2, "← Back to Step 3");
        }

        Screen::Step5Flash => {
            rb.title("5. Review Frozen Write Plan & Flash NAND", Color::Cyan);
            if let Some(ref plan) = app.frozen_plan {
                for item in &plan.items {
                    rb.text(format!(
                        "  {:10} ({})  {:>10} B  sha256={}…  {}",
                        item.volume, item.dev, item.size, &item.sha256[..12], item.label
                    ));
                }
                rb.blank();
                if plan.seed_names.is_empty() {
                    rb.text("  Credentials on /data: (none)");
                } else {
                    rb.text("  Credentials on /data:");
                    for s in &plan.seed_names {
                        rb.text(format!("    • {s}"));
                    }
                }
                rb.text(Line::styled("  uboot_a is written LAST with automatic rollback on readback mismatch.", fg(Color::Yellow)));
            } else {
                rb.text(Line::styled("  Write plan unavailable — check error message above.", fg(Color::Red)));
            }
            rb.blank();
            rb.btn(0, "[ Begin NAND Flash (confirm WRITE) ]", Color::Red);
            rb.back(1, "← Back to Step 4");
        }

        Screen::Step6Done => {
            if app.workflow == WorkflowMode::RescueShell {
                rb.title("6. RAM Rescue Environment Ready (Zero Flash Writes)", Color::Green);
            } else {
                rb.title("6. Done!", Color::Green);
            }
            if let Some(ser) = app.effective_serial() {
                rb.text(format!("  Echo serial: {ser}  (config & backups in devices/{ser}/)"));
            }
            if let Some(ref bkp) = app.latest_backup {
                rb.text(format!("  Verified backup saved in: {}", bkp.backup_dir.display()));
            }
            if app.workflow == WorkflowMode::RescueShell {
                if let Some(ref conn) = app.connected {
                    rb.text(format!(
                        "  Rescue shell connected on {} ({} UBI volumes, ro_mode={}).",
                        conn.session.label(),
                        conn.volumes.len(),
                        conn.ubi_ro_mode
                    ));
                }
                rb.text("  Press Enter on 'Open Interactive Rescue Shell' below anytime (Ctrl-] returns here).");
            }
            if matches!(app.workflow, WorkflowMode::Install | WorkflowMode::Repair) {
                let key_hint = if app.ssh_mode == SshSeedMode::ReuseExisting {
                    String::new()
                } else {
                    app.generated_privkey_path
                        .as_ref()
                        .map(|p| format!("-i {} ", p.display()))
                        .unwrap_or_default()
                };
                rb.blank();
                if app.ssh_mode == SshSeedMode::ReuseExisting {
                    rb.text("  After reboot, connect with your existing SSH key:");
                } else {
                    rb.text("  After reboot, connect via SSH:");
                }
                rb.text(Line::styled(
                    format!("    ssh {key_hint}root@{}.local", app.effective_ssh_host()),
                    bold(Color::Cyan),
                ));
                if app.shows_esphome_key() {
                    rb.blank();
                    rb.text("  ESPHome / Home Assistant encryption key (/data/misc/echolocal/psk):");
                    rb.text(Line::styled(format!("    {}", app.esphome_key.trim()), bold(Color::Yellow)));
                }
            }
            rb.blank();
            let mut idx = 0usize;
            if app.shows_esphome_key() {
                rb.btn(idx, "[ Copy ESPHome Key to Clipboard ]", Color::Yellow);
                idx += 1;
            }
            if app.connected.is_some() {
                rb.btn(idx, "[ Open Interactive Rescue Shell (USB, Ctrl-] to return) ]", Color::Cyan);
                idx += 1;
            }
            rb.btn(
                idx,
                if app.workflow == WorkflowMode::RescueShell {
                    "[ Reboot Echo ]"
                } else {
                    "[ Reboot Echo into echo64 ]"
                },
                Color::Green,
            );
            idx += 1;
            rb.item(idx, vec![Span::raw("[ Start New Session (Next Echo) ]")]);
            idx += 1;
            rb.back(idx, "[ Quit ]");
        }
    }

    let content_area = if let Some(ref busy) = app.busy_label {
        let split = Layout::default()
            .direction(Direction::Vertical)
            .constraints([Constraint::Min(6), Constraint::Length(3)])
            .split(area);
        let (ratio, label) = match &app.progress {
            Some((d, t, detail)) if *t > 0 => {
                let r = (*d as f64 / *t as f64).clamp(0.0, 1.0);
                (r, format!("{detail} ({d}/{t}, {:.0}%)", r * 100.0))
            }
            _ => (0.0, busy.clone()),
        };
        let gauge = Gauge::default()
            .block(Block::default().borders(Borders::ALL).title(busy.as_str()))
            .gauge_style(fg(Color::Cyan))
            .ratio(ratio)
            .label(label);
        frame.render_widget(gauge, split[1]);
        split[0]
    } else {
        area
    };

    let inner_h = content_area.height.saturating_sub(2) as usize;
    if let Some(fl) = rb.focused_line {
        let scroll = app.main_scroll as usize;
        if fl < scroll {
            app.main_scroll = fl as u16;
        } else if inner_h > 0 && fl >= scroll + inner_h {
            app.main_scroll = (fl + 1 - inner_h) as u16;
        }
    }

    let (scroll, inner_x, inner_w, inner_y) = (
        app.main_scroll as usize,
        content_area.x + 1,
        content_area.width.saturating_sub(2),
        content_area.y + 1,
    );
    for &(line_idx, fidx) in &rb.row_targets {
        if line_idx >= scroll && line_idx < scroll + inner_h {
            let y = inner_y + (line_idx - scroll) as u16;
            app.hit_map.push(Rect::new(inner_x, y, inner_w, 1), ClickTarget::FocusItem(fidx));
        }
    }

    let para = Paragraph::new(rb.lines)
        .block(Block::default().borders(Borders::ALL))
        .scroll((app.main_scroll, 0));
    frame.render_widget(para, content_area);
}

fn draw_console(frame: &mut Frame, app: &mut App, area: Rect) {
    let max_lines = area.height.saturating_sub(2) as usize;
    let total = app.logs.len();
    let scroll_off = app.console_scroll_from_bottom.min(total.saturating_sub(max_lines));
    app.console_scroll_from_bottom = scroll_off;

    let end = total.saturating_sub(scroll_off);
    let start = end.saturating_sub(max_lines);
    let items: Vec<ListItem> = app.logs[start..end]
        .iter()
        .map(|l| {
            let color = match l.level {
                LogLevel::Info => Color::Gray,
                LogLevel::Warn => Color::Yellow,
                LogLevel::Error => Color::Red,
            };
            ListItem::new(Line::from(vec![
                Span::styled(format!("[{}] ", l.ts), fg(Color::DarkGray)),
                Span::styled(format!("[{}] ", l.source), fg(Color::Cyan)),
                Span::styled(l.message.as_str(), fg(color)),
            ]))
        })
        .collect();

    let scroll_note = if scroll_off > 0 { format!(" ↑{scroll_off} [End: live]") } else { String::new() };
    let expand_lbl = if app.console_expanded { "[c] shrink" } else { "[c] expand" };
    let select_lbl = if app.mouse_capture_enabled {
        "[v] select text"
    } else {
        "SELECT MODE ([v] mouse ON)"
    };
    let copy_lbl = "[y] copy log";
    let left_prefix = format!(" Console ({total} lines{scroll_note}) — {expand_lbl} ");
    let mid_seg = format!("│ {select_lbl} ");
    let right_seg = format!("│ {copy_lbl} ");
    let title = format!("{left_prefix}{mid_seg}{right_seg}");

    let border_style = if app.mouse_capture_enabled {
        Style::default()
    } else {
        fg(Color::Yellow)
    };
    frame.render_widget(
        List::new(items).block(
            Block::default()
                .borders(Borders::ALL)
                .border_style(border_style)
                .title(title),
        ),
        area,
    );

    let left_w = (left_prefix.chars().count() as u16 + 1).min(area.width);
    let mid_x = area.x.saturating_add(left_w);
    let mid_w = (mid_seg.chars().count() as u16).min(area.x.saturating_add(area.width).saturating_sub(mid_x));
    let right_x = mid_x.saturating_add(mid_w);
    let right_w = (right_seg.chars().count() as u16).min(area.x.saturating_add(area.width).saturating_sub(right_x));
    app.hit_map.push(Rect::new(area.x, area.y, left_w, 1), ClickTarget::ToggleConsole);
    if mid_w > 0 {
        app.hit_map.push(Rect::new(mid_x, area.y, mid_w, 1), ClickTarget::ToggleMouseCapture);
    }
    if right_w > 0 {
        app.hit_map.push(Rect::new(right_x, area.y, right_w, 1), ClickTarget::CopyConsole);
    }
}

fn draw_footer(frame: &mut Frame, app: &App, area: Rect) {
    let (text, style) = if app.active_input != InputField::None {
        (" EDITING: Type value, Enter to confirm, Esc to cancel ", fg(Color::Black).bg(Color::Gray))
    } else if app.flash_locked {
        (" [LOCKED: NAND WRITE ACTIVE — DO NOT UNPLUG POWER OR USB] ", bold(Color::White).bg(Color::Red))
    } else if !app.mouse_capture_enabled {
        (
            " [TEXT SELECT MODE: drag to mark & copy text]  [v] Mouse Clicks ON  [y] Copy Console  [c] Expand  [q] Quit ",
            bold(Color::Black).bg(Color::Yellow),
        )
    } else {
        (
            " ↑↓/jk Move  ←→/hl Cycle  Enter/Click Select  [v] Mark Text  [y] Copy Log  [c] Console  [q] Quit ",
            fg(Color::Black).bg(Color::Gray),
        )
    };
    frame.render_widget(Paragraph::new(text).style(style), area);
}

fn draw_write_modal(frame: &mut Frame, app: &mut App) {
    let area = centered_rect(64, 42, frame.area());
    app.hit_map.modal_area = Some(area);
    frame.render_widget(Clear, area);
    let lines = vec![
        Line::styled("CONFIRM SPI-NAND FLASH WRITE", bold(Color::Red)),
        Line::from(""),
        Line::from("Do NOT unplug power or USB while writing."),
        Line::from("Power loss during uboot_a write or rollback can leave the Echo unbootable."),
        Line::from(""),
        Line::from(vec![
            Span::raw("Type "),
            Span::styled("WRITE", bold(Color::Yellow)),
            Span::raw(" and press Enter to begin: "),
            Span::styled(format!("{}▎", app.write_confirm_text), bold(Color::Cyan)),
        ]),
        Line::from(""),
        Line::styled("Press Esc or click outside this dialog to cancel safely.", fg(Color::DarkGray)),
    ];
    let modal = Paragraph::new(lines)
        .block(Block::default().borders(Borders::ALL).border_style(fg(Color::Red)).title(" Safety Gate "))
        .wrap(Wrap { trim: false });
    frame.render_widget(modal, area);
}

fn centered_rect(percent_x: u16, percent_y: u16, r: Rect) -> Rect {
    let v = Layout::default()
        .direction(Direction::Vertical)
        .constraints([
            Constraint::Percentage((100 - percent_y) / 2),
            Constraint::Percentage(percent_y),
            Constraint::Percentage((100 - percent_y) / 2),
        ])
        .split(r);
    Layout::default()
        .direction(Direction::Horizontal)
        .constraints([
            Constraint::Percentage((100 - percent_x) / 2),
            Constraint::Percentage(percent_x),
            Constraint::Percentage((100 - percent_x) / 2),
        ])
        .split(v[1])[1]
}
