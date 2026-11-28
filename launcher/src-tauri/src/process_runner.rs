use serde::{Deserialize, Serialize};
use std::collections::HashMap;
use std::fs;
use std::io::{Read, Seek, SeekFrom};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicU32, Ordering};
use tauri::Emitter;

use crate::config_manager::{locate_ini_path, RecompConfig};

static ACTIVE_COUNT: AtomicU32 = AtomicU32::new(0);

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct LaunchOptions {
    pub connect_ip: Option<String>,
    pub connect_port: Option<u16>,
    pub active_mod: Option<String>,
    pub fullscreen_override: Option<bool>,
    pub player_name: Option<String>,
    pub session_name: Option<String>,
    pub net_port_base: Option<u16>,
    pub save_dir: Option<String>,
    pub allow_multi_instance: Option<bool>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct RuntimeDiagnostics {
    pub binary_path: String,
    pub binary_exists: bool,
    pub ini_path: String,
    pub game_dir: String,
    pub game_files_ready: bool,
    pub running_instances: u32,
    pub kernel_log_tail: String,
    pub stderr_log_tail: String,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct GameExitPayload {
    pub exit_code: i32,
    pub crash_log: Option<String>,
}

pub fn find_game_binary() -> Result<PathBuf, String> {
    let candidates = [
        PathBuf::from("swbf2_recomp.exe"),
        PathBuf::from("swbf2_recomp"),
        PathBuf::from("game_files/swbf2_recomp.exe"),
        PathBuf::from("game_files/swbf2_recomp"),
        PathBuf::from("../game_files/swbf2_recomp.exe"),
        PathBuf::from("../game_files/swbf2_recomp"),
        PathBuf::from("../../game_files/swbf2_recomp.exe"),
        PathBuf::from("bf2_recomp/game_files/swbf2_recomp.exe"),
        PathBuf::from("bf2_recomp/game_files/swbf2_recomp"),
        PathBuf::from("bf2_recomp/build/Release/swbf2_recomp.exe"),
        PathBuf::from("../bf2_recomp/build/Release/swbf2_recomp.exe"),
        PathBuf::from("bf2_recomp/build/swbf2_recomp"),
        PathBuf::from("out/build-linux/swbf2_recomp"),
    ];

    for candidate in &candidates {
        if candidate.exists() {
            return Ok(candidate.clone());
        }
    }

    // Default fallback
    #[cfg(target_os = "windows")]
    return Ok(PathBuf::from("game_files/swbf2_recomp.exe"));
    #[cfg(not(target_os = "windows"))]
    return Ok(PathBuf::from("game_files/swbf2_recomp"));
}

pub fn build_launch_command(
    opts: &LaunchOptions,
    cfg: &RecompConfig,
) -> Result<(PathBuf, Vec<String>, HashMap<String, String>), String> {
    let binary_path = find_game_binary()?;
    let mut args = Vec::new();
    let mut envs = cfg.to_env_map();

    if let Some(ref ip) = opts.connect_ip {
        let port = opts.connect_port.unwrap_or(1000);
        let endpoint = format!("{}:{}", ip, port);
        args.push("-connect".to_string());
        args.push(endpoint);
        envs.insert("RECOMP_CONNECT_IP".to_string(), ip.clone());
        envs.insert("RECOMP_CONNECT_PORT".to_string(), port.to_string());
    }

    if let Some(fs) = opts.fullscreen_override {
        if fs {
            args.push("-fullscreen".to_string());
            envs.insert("RECOMP_FULLSCREEN".to_string(), "1".to_string());
        } else {
            args.push("-windowed".to_string());
            envs.insert("RECOMP_FULLSCREEN".to_string(), "0".to_string());
        }
    }

    if let Some(ref mod_id) = opts.active_mod {
        args.push("-mod".to_string());
        args.push(mod_id.clone());
        envs.insert("RECOMP_ACTIVE_MOD".to_string(), mod_id.clone());
    }

    if let Some(ref pname) = opts.player_name {
        if !pname.trim().is_empty() {
            args.push("-name".to_string());
            args.push(pname.clone());
            envs.insert("RECOMP_PLAYER_NAME".to_string(), pname.clone());
        }
    }

    if let Some(ref sname) = opts.session_name {
        if !sname.trim().is_empty() {
            envs.insert("RECOMP_SESSION_NAME".to_string(), sname.clone());
        }
    }

    if let Some(port_base) = opts.net_port_base {
        args.push("-net_port".to_string());
        args.push(port_base.to_string());
        envs.insert("RECOMP_NET_PORT_BASE".to_string(), port_base.to_string());
    }

    if let Some(ref sdir) = opts.save_dir {
        if !sdir.trim().is_empty() {
            args.push("-save_dir".to_string());
            args.push(sdir.clone());
            envs.insert("RECOMP_SAVE_DIR".to_string(), sdir.clone());
        }
    }

    Ok((binary_path, args, envs))
}

fn read_tail(path: &Path, max_lines: usize) -> String {
    const MAX_TAIL_BYTES: u64 = 64 * 1024;
    let read_window = || -> std::io::Result<Vec<u8>> {
        let mut file = fs::File::open(path)?;
        let end = file.metadata()?.len();
        let start = end.saturating_sub(MAX_TAIL_BYTES);
        file.seek(SeekFrom::Start(start))?;
        let mut bytes = Vec::with_capacity((end - start) as usize);
        file.take(end - start).read_to_end(&mut bytes)?;
        Ok(bytes)
    };

    let Ok(bytes) = read_window() else {
        return String::new();
    };
    let content = String::from_utf8_lossy(&bytes);
    let mut tail: Vec<_> = content.lines().rev().take(max_lines).collect();
    tail.reverse();
    tail.join("\n")
}

#[tauri::command]
pub fn get_runtime_diagnostics() -> RuntimeDiagnostics {
    let bin = find_game_binary().unwrap_or_else(|_| PathBuf::from("game_files/swbf2_recomp.exe"));
    let ini = locate_ini_path();
    let game_dir = crate::mod_scanner::locate_game_dir();
    let binary_exists = bin.is_file();
    let log_dir = if binary_exists {
        bin.parent()
            .filter(|dir| !dir.as_os_str().is_empty())
            .unwrap_or_else(|| Path::new("."))
    } else {
        &game_dir
    };
    let ready = game_dir.join("default.xbe").is_file()
        && game_dir.join("Data").is_dir()
        && game_dir.join("media").is_dir();
    RuntimeDiagnostics {
        binary_path: bin.to_string_lossy().to_string(),
        binary_exists,
        ini_path: ini.to_string_lossy().to_string(),
        game_dir: game_dir.to_string_lossy().to_string(),
        game_files_ready: ready,
        running_instances: ACTIVE_COUNT.load(Ordering::SeqCst),
        kernel_log_tail: read_tail(&log_dir.join("xbox_kernel.log"), 40),
        stderr_log_tail: read_tail(&log_dir.join("stderr.txt"), 40),
    }
}

#[tauri::command]
pub fn is_game_running() -> bool {
    ACTIVE_COUNT.load(Ordering::SeqCst) > 0
}

#[tauri::command]
pub fn launch_game(options: LaunchOptions, app: tauri::AppHandle) -> Result<u32, String> {
    let allow_multi = options.allow_multi_instance.unwrap_or(false)
        || options.net_port_base.unwrap_or(0) > 0;
    let prev = ACTIVE_COUNT.fetch_add(1, Ordering::SeqCst);
    if prev > 0 && !allow_multi {
        ACTIVE_COUNT.fetch_sub(1, Ordering::SeqCst);
        return Err("A game instance is already running. Use 'Launch 2nd Client' with a port offset or close the active game first.".to_string());
    }

    let ini_path = locate_ini_path();
    let cfg = RecompConfig::load_from_path(&ini_path).unwrap_or_default();
    let (binary_path, args, envs) = match build_launch_command(&options, &cfg) {
        Ok(res) => res,
        Err(e) => {
            ACTIVE_COUNT.fetch_sub(1, Ordering::SeqCst);
            return Err(e);
        }
    };

    let binary_path = match std::path::absolute(binary_path) {
        Ok(path) => path,
        Err(error) => {
            ACTIVE_COUNT.fetch_sub(1, Ordering::SeqCst);
            return Err(format!("Failed to resolve the game executable: {error}"));
        }
    };
    if !binary_path.is_file() {
        ACTIVE_COUNT.fetch_sub(1, Ordering::SeqCst);
        return Err(format!("Game executable is missing: {}", binary_path.display()));
    }

    let game_dir = binary_path.parent().unwrap_or_else(|| Path::new(".")).to_path_buf();
    let log_suffix = options.net_port_base
        .filter(|port| *port > 0)
        .map(|port| format!("_{port}"))
        .unwrap_or_default();
    let stdout_path = game_dir.join(format!("stdout{log_suffix}.txt"));
    let stderr_path = game_dir.join(format!("stderr{log_suffix}.txt"));
    let stdout = fs::File::create(stdout_path)
        .map(Stdio::from)
        .unwrap_or_else(|_| Stdio::null());
    let stderr = fs::File::create(&stderr_path);
    let captured_stderr = stderr.is_ok();

    let mut cmd = Command::new(&binary_path);
    cmd.args(&args);
    cmd.envs(&envs);
    cmd.current_dir(&game_dir);
    cmd.stdout(stdout);
    cmd.stderr(stderr.map(Stdio::from).unwrap_or_else(|_| Stdio::null()));

    let mut child = match cmd.spawn() {
        Ok(child) => child,
        Err(e) => {
            ACTIVE_COUNT.fetch_sub(1, Ordering::SeqCst);
            return Err(format!("Failed to spawn game process '{}': {}", binary_path.display(), e));
        }
    };

    let pid = child.id();
    let app_handle = app.clone();
    std::thread::spawn(move || {
        let status = child.wait();
        let code = match status {
            Ok(s) => s.code().unwrap_or(-1),
            Err(_) => -1,
        };

        let mut crash_log = None;
        if code != 0 {
            let log_tail = read_tail(&game_dir.join("xbox_kernel.log"), 30);
            let stderr_tail = if captured_stderr {
                read_tail(&stderr_path, 30)
            } else {
                String::new()
            };

            let combined = format!("Process exited with code {}\nSTDERR TAIL:\n{}\n\nXBOX KERNEL LOG TAIL:\n{}", code, stderr_tail, log_tail);
            crash_log = Some(combined);
        }

        let payload = GameExitPayload {
            exit_code: code,
            crash_log,
        };

        ACTIVE_COUNT.fetch_sub(1, Ordering::SeqCst);
        let _ = app_handle.emit("game-exit", payload);
    });

    Ok(pid)
}

#[cfg(test)]
mod tests {
    use super::read_tail;
    use std::fs;

    #[test]
    fn diagnostics_return_only_the_last_lines_from_large_logs() {
        let path = std::env::temp_dir().join(format!("swbf2-diagnostics-{}.txt", std::process::id()));
        let log = format!("{}\r\nfirst\r\nsecond\r\nthird\r\n", "x".repeat(128 * 1024));
        fs::write(&path, log).expect("write diagnostics fixture");
        let last_lines = read_tail(&path, 2);
        let bounded = read_tail(&path, 40);
        fs::remove_file(&path).expect("remove diagnostics fixture");

        assert_eq!(last_lines, "second\nthird");
        assert!(bounded.len() <= 64 * 1024);
        assert!(bounded.ends_with("first\nsecond\nthird"));
        assert!(read_tail(&path, 40).is_empty());
    }
}
