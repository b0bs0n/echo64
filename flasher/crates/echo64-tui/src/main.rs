// SPDX-License-Identifier: GPL-2.0-only
//! Entrypoint for the `echo64` native TUI & CLI flasher.

mod app;
mod cli;
mod shell;
mod ui;

use std::io;
use std::time::Duration;

use crossterm::event::{
    self, DisableMouseCapture, EnableMouseCapture, Event, KeyEventKind,
};
use crossterm::execute;
use crossterm::terminal::{
    disable_raw_mode, enable_raw_mode, EnterAlternateScreen, LeaveAlternateScreen,
};
use ratatui::backend::CrosstermBackend;
use ratatui::Terminal;

use crate::app::App;
use crate::cli::{run_subcommand, Cli};

fn main() {
    let args = match Cli::parse() {
        Ok(a) => a,
        Err(msg) => {
            eprintln!("{msg}");
            std::process::exit(2);
        }
    };
    if let Some(ref cmd) = args.command {
        if let Err(e) = run_subcommand(&args, cmd) {
            eprintln!("error: {e}");
            std::process::exit(1);
        }
        return;
    }

    if let Err(e) = run_tui(args) {
        eprintln!("error: {e}");
        std::process::exit(1);
    }
}

fn restore_terminal() {
    let _ = disable_raw_mode();
    let mut stdout = io::stdout();
    let _ = execute!(stdout, DisableMouseCapture, LeaveAlternateScreen, crossterm::cursor::Show);
}

fn run_tui(args: Cli) -> Result<(), String> {
    let mut app = App::new(args.dir, args.mock, args.skip_bl2, args.attach_console)?;

    // Install panic hook BEFORE entering raw mode / mouse capture so any panic restores the terminal.
    let prev_hook = std::panic::take_hook();
    std::panic::set_hook(Box::new(move |info| {
        restore_terminal();
        prev_hook(info);
    }));

    enable_raw_mode().map_err(|e| format!("failed to enable terminal raw mode: {e}"))?;
    let mut stdout = io::stdout();
    execute!(stdout, EnterAlternateScreen, EnableMouseCapture)
        .map_err(|e| format!("failed to enter alternate screen: {e}"))?;
    let backend = CrosstermBackend::new(stdout);
    let mut terminal =
        Terminal::new(backend).map_err(|e| format!("failed to init terminal: {e}"))?;

    let mut mouse_enabled = app.mouse_capture_enabled;
    let result = (|| -> Result<(), String> {
        while !app.should_quit {
            app.poll_worker();

            if app.mouse_capture_enabled != mouse_enabled {
                if app.mouse_capture_enabled {
                    execute!(terminal.backend_mut(), EnableMouseCapture)
                        .map_err(|e| format!("failed to enable mouse capture: {e}"))?;
                } else {
                    execute!(terminal.backend_mut(), DisableMouseCapture)
                        .map_err(|e| format!("failed to disable mouse capture: {e}"))?;
                }
                mouse_enabled = app.mouse_capture_enabled;
            }

            if app.pending_interactive_shell {
                app.pending_interactive_shell = false;
                if let Some(mut conn) = app.connected.take() {
                    let _ = execute!(
                        terminal.backend_mut(),
                        DisableMouseCapture,
                        LeaveAlternateScreen,
                        crossterm::cursor::Show
                    );
                    let shell_res = shell::run_interactive_rescue_shell(&mut conn);
                    let _ = execute!(terminal.backend_mut(), EnterAlternateScreen);
                    if app.mouse_capture_enabled {
                        let _ = execute!(terminal.backend_mut(), EnableMouseCapture);
                    }
                    let _ = terminal.clear();
                    app.connected = Some(conn);
                    match shell_res {
                        Ok(()) => app.push_log(
                            echo64_core::transport::LogLevel::Info,
                            "shell",
                            "Returned from RAM rescue shell.",
                        ),
                        Err(e) => {
                            app.last_error = Some(e.clone());
                            app.push_log(echo64_core::transport::LogLevel::Error, "shell", &e);
                        }
                    }
                }
            }

            terminal
                .draw(|f| ui::draw(f, &mut app))
                .map_err(|e| format!("TUI draw error: {e}"))?;
            if event::poll(Duration::from_millis(50)).map_err(|e| format!("event poll: {e}"))? {
                match event::read().map_err(|e| format!("event read: {e}"))? {
                    Event::Key(key) if key.kind == KeyEventKind::Press => {
                        app.handle_key(key);
                    }
                    Event::Mouse(mouse) if mouse_enabled => {
                        app.handle_mouse(mouse);
                    }
                    _ => {}
                }
            }
        }
        Ok(())
    })();

    app.shutdown();
    restore_terminal();
    result
}
