use std::path::{Path, PathBuf};
use serde_json::Value;
use std::collections::HashMap;
use std::sync::Arc;
use tokio::io::{AsyncReadExt, AsyncWriteExt, WriteHalf};
use tokio::sync::{Mutex, oneshot};
use tauri::{AppHandle, Emitter, Manager};

#[cfg(windows)]
type EngineStream = tokio::net::windows::named_pipe::NamedPipeClient;
#[cfg(unix)]
type EngineStream = tokio::net::UnixStream;

#[cfg(windows)]
async fn open_engine() -> std::io::Result<EngineStream> {
    tokio::net::windows::named_pipe::ClientOptions::new().open(pipe_name())
}
#[cfg(unix)]
async fn open_engine() -> std::io::Result<EngineStream> {
    tokio::net::UnixStream::connect(pipe_name()).await
}

/// The account's own folder for sockets and locks, as src/shared/pipe_linux.h chooses it. Without XDG_RUNTIME_DIR it is a
/// folder under /tmp, taken only when it is ours and closed to everybody else: somebody else's folder there would be handed
/// everything this window says.
#[cfg(unix)]
pub(crate) fn runtime_folder() -> Option<PathBuf> {
    use std::os::unix::fs::MetadataExt;
    if let Some(runtime) = std::env::var_os("XDG_RUNTIME_DIR").map(PathBuf::from).filter(|p| p.is_absolute()) {
        return Some(runtime);
    }
    let account = unsafe { libc::getuid() };
    let folder = PathBuf::from(format!("/tmp/buffrx-{account}"));
    let found = std::fs::symlink_metadata(&folder).ok()?;
    (found.is_dir() && found.uid() == account && found.mode() & 0o077 == 0).then_some(folder)
}

/// The engine's socket: `BUFFRX_PIPE` is a name, as on Windows, or a whole path.
#[cfg(unix)]
pub(crate) fn pipe_name() -> String {
    let name = std::env::var("BUFFRX_PIPE").ok().filter(|name| !name.is_empty()).unwrap_or_else(|| "buffrx".to_string());
    if name.starts_with('/') {
        return name;
    }
    let leaf = name.strip_prefix(r"\\.\pipe\").unwrap_or(&name).to_string();
    match runtime_folder() {
        Some(folder) if !leaf.is_empty() && !leaf.contains('/') => folder.join(format!("{leaf}.sock")).to_string_lossy().into_owned(),
        _ => String::new(),
    }
}

/// The engine's pipe: `buffrx`, or `BUFFRX_PIPE` when a test engine runs beside the one in use.
#[cfg(windows)]
pub(crate) fn pipe_name() -> String {
    match std::env::var("BUFFRX_PIPE") {
        Ok(name) if !name.is_empty() => format!(r"\\.\pipe\{name}"),
        _ => r"\\.\pipe\buffrx".to_string(),
    }
}

/// One line into ui.log with an engine.log-style timestamp. The shell only logs failures and
/// engine lifetime events; this is the one record of why the engine went away.
pub(crate) fn write_log(data_root: &Path, msg: &str) {
    write_log_to(data_root, "ui.log", "shell", msg, true);
}

/// The Timeline page's own lines join the engine's timeline.log (one file for the Timeline). The engine rotates that file, so
/// this writer never does. The page's poll lines (thousands a day, each a heartbeat) are written only when a probe asks for them.
pub(crate) fn write_timeline_log(data_root: &Path, msg: &str) {
    if msg.contains("poll:") && std::env::var_os("BUFFRX_TIMELINE_DUMP").is_none() {
        return;
    }
    write_log_to(data_root, "timeline.log", "timeline", msg, false);
}

fn write_log_to(data_root: &Path, file: &str, tag: &str, msg: &str, rotate: bool) {
    use std::io::Write;
    let dir = data_root.join("logs");
    let _ = std::fs::create_dir_all(&dir);
    let path = dir.join(file);
    // Failures only, and bounded like engine.log: a log past 1 MiB moves to <file>.1 (the one before it goes), never
    // deleted, because what the last run left in it is what the next one is read for.
    if let Ok(meta) = std::fs::metadata(&path) {
        if rotate && meta.len() > 1024 * 1024 {
            let previous = dir.join(format!("{file}.1"));
            let _ = std::fs::remove_file(&previous);
            let _ = std::fs::rename(&path, &previous);
        }
    }
    // The same shape as an engine.log line, so one filter reads both: [time] [level] [shell] text.
    if let Ok(mut f) = std::fs::OpenOptions::new().create(true).append(true).open(&path) {
        let _ = writeln!(f, "[{}] [note] [{}] {}", timestamp(), tag, msg);
    }
}

/// Local time, second resolution, matching engine.log: SystemTimeToTzSpecificLocalTime does the
/// timezone work, so no calendar or tz crate is pulled in.
#[cfg(windows)]
fn timestamp() -> String {
    #[repr(C)]
    struct SystemTime {
        year: u16,
        month: u16,
        day_of_week: u16,
        day: u16,
        hour: u16,
        minute: u16,
        second: u16,
        milliseconds: u32,
    }
    extern "system" {
        fn SystemTimeToTzSpecificLocalTime(time_zone: *const std::ffi::c_void, utc: *const SystemTime, local: *mut SystemTime) -> i32;
    }
    let since_epoch = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap_or_default();
    let now = since_epoch.as_secs();
    let millis = since_epoch.subsec_millis();
    // FILETIME is 100 ns units since 1601-01-01.
    let file_time = (now + 11_644_473_600) * 10_000_000;
    let mut utc = SystemTime {
        year: 0,
        month: 0,
        day_of_week: 0,
        day: 0,
        hour: 0,
        minute: 0,
        second: 0,
        milliseconds: 0,
    };
    // Splitting the 64-bit value is what FileTimeToSystemTime does; do it inline to avoid the FFI
    // type dance for a second call.
    let (high, low) = ((file_time >> 32) as u32, file_time as u32);
    unsafe {
        extern "system" {
            fn FileTimeToSystemTime(ft: *const u32, st: *mut SystemTime) -> i32;
        }
        let ft = [low, high];
        if FileTimeToSystemTime(ft.as_ptr(), &mut utc) == 0 {
            return String::new();
        }
    }
    let mut local = SystemTime {
        year: 0,
        month: 0,
        day_of_week: 0,
        day: 0,
        hour: 0,
        minute: 0,
        second: 0,
        milliseconds: 0,
    };
    if unsafe { SystemTimeToTzSpecificLocalTime(std::ptr::null(), &utc, &mut local) } == 0 {
        return String::new();
    }
    format!(
        "{:04}-{:02}-{:02} {:02}:{:02}:{:02}.{:03}",
        local.year, local.month, local.day, local.hour, local.minute, local.second, millis
    )
}

/// Local time, second resolution, matching engine.log.
#[cfg(unix)]
fn timestamp() -> String {
    let since_epoch = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).unwrap_or_default();
    let now = since_epoch.as_secs() as libc::time_t;
    let mut local: libc::tm = unsafe { std::mem::zeroed() };
    if unsafe { libc::localtime_r(&now, &mut local) }.is_null() {
        return String::new();
    }
    format!(
        "{:04}-{:02}-{:02} {:02}:{:02}:{:02}.{:03}",
        local.tm_year + 1900, local.tm_mon + 1, local.tm_mday, local.tm_hour, local.tm_min, local.tm_sec, since_epoch.subsec_millis()
    )
}

pub struct PipeClient {
    app: AppHandle,
    data_root: PathBuf,
    engine_path: PathBuf,
    may_spawn: bool,
    supervisor: Arc<Mutex<Supervisor>>,
    pending: Arc<Mutex<HashMap<i64, Pending>>>,
    next_id: Arc<Mutex<i64>>,
    writer: Arc<Mutex<Option<WriteHalf<EngineStream>>>>,
    connected: Arc<Mutex<bool>>,
}

struct Pending {
    tx: oneshot::Sender<String>,
}

/// Engine restart bookkeeping: how many times the pipe was missing in a row, and when the last
/// spawn went out. One successful connection resets both.
struct Supervisor {
    attempts: u32,
    last_attempt: Option<std::time::Instant>,
}

impl Default for Supervisor {
    fn default() -> Self {
        Self { attempts: 0, last_attempt: None }
    }
}

impl PipeClient {
    pub fn new(app: AppHandle, data_root: PathBuf, engine_path: PathBuf, may_spawn: bool) -> Self {
        Self {
            app,
            data_root,
            engine_path,
            may_spawn,
            supervisor: Arc::new(Mutex::new(Supervisor::default())),
            pending: Arc::new(Mutex::new(HashMap::new())),
            next_id: Arc::new(Mutex::new(1)),
            writer: Arc::new(Mutex::new(None)),
            connected: Arc::new(Mutex::new(false)),
        }
    }

    /// Spawns the engine and arms a watcher that records its exit code. Called with backoff while
    /// the pipe is gone: the first miss spawns immediately, a crash loop backs off 1s..30s.
    fn spawn_engine(&self) {
        if !self.may_spawn || !self.engine_path.exists() {
            return;
        }
        #[cfg(windows)]
        {
            use std::os::windows::process::CommandExt;
            const CREATE_NO_WINDOW: u32 = 0x08000000;
            match std::process::Command::new(&self.engine_path)
                .arg("--minimized")
                .creation_flags(CREATE_NO_WINDOW)
                .spawn()
            {
                Ok(mut child) => {
                    let data_root = self.data_root.clone();
                    std::thread::spawn(move || match child.wait() {
                        Ok(status) => {
                            let code = status
                                .code()
                                .map(|c| c.to_string())
                                .unwrap_or_else(|| "<no code>".to_string());
                            write_log(&data_root, &format!("engine exited: code={code}"));
                        }
                        Err(e) => write_log(&data_root, &format!("engine exit unreadable: {e}")),
                    });
                }
                Err(e) => write_log(&self.data_root, &format!("engine spawn failed: {e}")),
            }
        }
        #[cfg(not(windows))]
        {
            let _ = std::process::Command::new(&self.engine_path).arg("--minimized").spawn();
        }
    }

    /// The backoff decision: spawn only when the current attempt is due. First miss spawns
    /// immediately; a crash loop backs off 1s, 2s, 4s, 8s, 16s, then caps at 30s. Attempts reset on
    /// any successful connection, so a healthy session never accumulates delay.
    async fn maybe_spawn_engine(&self) {
        if !self.may_spawn {
            return;
        }
        const SCHEDULE_MS: [u64; 7] = [0, 1000, 2000, 4000, 8000, 16000, 30000];
        let mut supervisor = self.supervisor.lock().await;
        let wait_ms = SCHEDULE_MS[(supervisor.attempts as usize).min(SCHEDULE_MS.len() - 1)];
        let due = match supervisor.last_attempt {
            None => true,
            Some(at) => at.elapsed().as_millis() as u64 >= wait_ms,
        };
        if due {
            supervisor.attempts = supervisor.attempts.saturating_add(1);
            supervisor.last_attempt = Some(std::time::Instant::now());
            drop(supervisor);
            self.spawn_engine();
        }
    }

    pub fn start(self: Arc<Self>) {
        let client = self.clone();
        tauri::async_runtime::spawn(async move {
            loop {
                if !*client.connected.lock().await {
                    match open_engine().await {
                        Ok(pipe) => {
                            {
                                let mut supervisor = client.supervisor.lock().await;
                                supervisor.attempts = 0;
                                supervisor.last_attempt = None;
                            }
                            let (mut reader, writer) = tokio::io::split(pipe);
                            *client.writer.lock().await = Some(writer);
                            *client.connected.lock().await = true;
                            let _ = client.app.emit("engine_status", "connected");
                            loop {
                                let mut header = [0u8; 4];
                                match reader.read_exact(&mut header).await {
                                    Ok(_) => {}
                                    Err(_) => break,
                                }
                                let len = u32::from_le_bytes(header) as usize;
                                if len == 0 || len > 16 * 1024 * 1024 {
                                    break;
                                }
                                let mut payload = vec![0u8; len];
                                if reader.read_exact(&mut payload).await.is_err() {
                                    break;
                                }
                                let text = String::from_utf8_lossy(&payload).to_string();
                                client.handle_frame(text).await;
                            }
                            *client.connected.lock().await = false;
                            *client.writer.lock().await = None;
                            client.log("engine connection closed; the window goes with it");
                            let _ = client.app.emit("engine_status", "disconnected");
                            let mut pending = client.pending.lock().await;
                            for (_, p) in pending.drain() {
                                let _ = p.tx.send(serde_json::json!({"ok": false, "error": "the connection to the engine was lost"}).to_string());
                            }
                            drop(pending);
                            // The engine and this window are one product: when its pipe closes, this
                            // process ends. Watching for `app.quit` alone was not enough - the server
                            // flushes before it disconnects, which throws a queued frame away, so the
                            // editor and the Timeline preview outlived every quit that raced it.
                            if let Some(shared) = client.app.try_state::<std::sync::Arc<crate::Shared>>() {
                                crate::media::cancel_all(&shared.exports);
                            }
                            client.app.exit(0);
                        }
                        Err(_) => {
                            client.maybe_spawn_engine().await;
                            tokio::time::sleep(std::time::Duration::from_millis(500)).await;
                        }
                    }
                } else {
                    tokio::time::sleep(std::time::Duration::from_millis(100)).await;
                }
            }
        });
    }

    async fn handle_frame(&self, text: String) {
        let parsed: Value = match serde_json::from_str(&text) {
            Ok(v) => v,
            Err(_) => return,
        };
        let obj = match parsed.as_object() {
            Some(o) => o,
            None => return,
        };
        // A response resolves its pending request (the invoke returns it); it is not an event.
        if let Some(engine_id) = obj.get("id").and_then(|v| v.as_i64()) {
            let mut pending = self.pending.lock().await;
            if let Some(p) = pending.remove(&engine_id) {
                let _ = p.tx.send(text.clone());
            }
            return;
        }
        // Window events the shell acts on itself (the tray's quick panel, the editor's files, quit),
        // handled on their own thread.
        if let Some(name) = obj.get("event").and_then(|v| v.as_str()) {
            if matches!(name, "ui.show" | "ui.toggle" | "editor.files" | "app.quit" | "timeline.close") {
                let app = self.app.clone();
                let name = name.to_string();
                let data = obj.get("data").cloned().unwrap_or(Value::Null);
                // Off the event loop: building a window from inside a main-thread callback deadlocks on
                // Windows (the builder waits for the loop it is blocking). Tauri dispatches it itself.
                std::thread::spawn(move || crate::handle_engine_event(&app, &name, &data));
            }
        }
        let _ = self.app.emit("engine_event", text);
    }

    pub fn log(&self, msg: &str) {
        write_log(&self.data_root, msg);
    }

    pub async fn send(&self, frame: String) -> Result<String, String> {
        let parsed: Value = serde_json::from_str(&frame).map_err(|e| format!("bad json: {e}"))?;
        let obj = parsed.as_object().ok_or("not an object")?;
        let cmd = obj.get("cmd").and_then(|v| v.as_str()).unwrap_or("?").to_string();
        let page_id = obj.get("id").map(|v| {
            if let Some(s) = v.as_str() { s.to_string() } else { v.to_string() }
        }).unwrap_or_default();

        let engine_id = {
            let mut n = self.next_id.lock().await;
            let id = *n;
            *n += 1;
            id
        };

        let mut outgoing = parsed.clone();
        if let Some(o) = outgoing.as_object_mut() {
            o.insert("id".to_string(), Value::Number(engine_id.into()));
        }
        let outgoing_text = outgoing.to_string();

        let (tx, rx) = oneshot::channel();
        {
            let mut pending = self.pending.lock().await;
            pending.insert(engine_id, Pending { tx });
        }

        {
            // The engine may still be starting when the page fires its first request: wait for the
            // pipe instead of failing the request the moment the window appears.
            let mut connected = false;
            for _ in 0..50 {
                if *self.connected.lock().await { connected = true; break; }
                tokio::time::sleep(std::time::Duration::from_millis(100)).await;
            }
            if !connected {
                let mut pending = self.pending.lock().await;
                pending.remove(&engine_id);
                self.log("send failed: not connected");
                return Err("the BuffrX engine is not running".to_string());
            }
            let mut write_failed: Option<String> = None;
            {
                let mut w = self.writer.lock().await;
                if let Some(writer) = w.as_mut() {
                    let bytes = outgoing_text.as_bytes();
                    let len = bytes.len() as u32;
                    let result = writer.write_all(&len.to_le_bytes()).await;
                    let result = if result.is_err() { result } else { writer.write_all(bytes).await };
                    let result = if result.is_err() { result } else { writer.flush().await };
                    if let Err(e) = result {
                        write_failed = Some(e.to_string());
                    }
                } else {
                    let mut pending = self.pending.lock().await;
                    pending.remove(&engine_id);
                    self.log("send failed: not connected");
                    return Err("the BuffrX engine is not running".to_string());
                }
            }
            if let Some(e) = write_failed {
                // The connection is gone: stop pretending it is live, retire this request now.
                *self.connected.lock().await = false;
                *self.writer.lock().await = None;
                let mut pending = self.pending.lock().await;
                if let Some(p) = pending.remove(&engine_id) {
                    let _ = p.tx.send(serde_json::json!({"ok": false, "error": "the connection to the engine was lost"}).to_string());
                }
                drop(pending);
                self.log(&format!("write failed: {e}"));
                return Err("the BuffrX engine is not running".to_string());
            }
        }

        let timeout = command_timeout(&cmd);
        match tokio::time::timeout(timeout, rx).await {
            Ok(Ok(resp)) => {
                let mut v: Value = serde_json::from_str(&resp).unwrap_or(Value::Null);
                if let Some(o) = v.as_object_mut() {
                    o.insert("id".to_string(), Value::String(page_id));
                }
                Ok(v.to_string())
            }
            Ok(Err(_)) => {
                let mut pending = self.pending.lock().await;
                pending.remove(&engine_id);
                Err("engine connection lost".to_string())
            }
            Err(_) => {
                let mut pending = self.pending.lock().await;
                pending.remove(&engine_id);
                self.log("request timed out");
                Err(format!("{cmd} timed out after {} seconds", timeout.as_secs()))
            }
        }
    }
}

/// How long one engine command may wait before the page is told it timed out.
fn command_timeout(cmd: &str) -> std::time::Duration {
    use std::time::Duration;
    match cmd {
        // Listing a large library probes every file once; everything else answers in milliseconds.
        // A folder picker waits for the person choosing. A Timeline save at the live edge closes the
        // chunk and copies through the 180 s media lock, and a Timeline read can walk a whole session.
        "clips.list" | "screenshots.list" | "timeline.get" | "timeline.edit_source" | "timeline.loudness" => Duration::from_secs(60),
        // Saves run one after another on their own engine worker: giving up early reported "failed" for a save that
        // still finished, and the retry made the clip twice.
        "timeline.save" => Duration::from_secs(900),
        "app.pick_folder" => Duration::from_secs(900),
        // Slow helper startup and Discord video uploads keep working in the engine after the old 10 s limit.
        "link.share" => Duration::from_secs(45),
        "share.discord" => Duration::from_secs(120),
        _ => Duration::from_secs(10),
    }
}

#[cfg(test)]
mod log_tests {
    use super::*;

    fn read(path: &Path) -> String {
        std::fs::read_to_string(path).unwrap_or_default()
    }

    fn scratch(name: &str) -> PathBuf {
        let dir = std::env::temp_dir().join(format!("buffrx-shell-log-{name}-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        dir
    }

    #[test]
    fn a_shell_line_has_the_engine_shape() {
        let root = scratch("shape");
        write_log(&root, "shell: the engine sent x");
        let text = read(&root.join("logs").join("ui.log"));
        // [2026-11-15 18:03:00.123] [note] [shell] text
        assert!(text.starts_with('['), "{text}");
        assert!(text.contains("] [note] [shell] shell: the engine sent x"), "{text}");
        let stamp = &text[1..24];
        assert_eq!(&stamp[4..5], "-");
        assert_eq!(&stamp[19..20], ".", "milliseconds follow the seconds: {stamp}");
        let _ = std::fs::remove_dir_all(&root);
    }

    #[test]
    fn the_timeline_page_joins_timeline_log_without_its_heartbeats() {
        let root = scratch("timeline");
        write_timeline_log(&root, "timeline page: poll: 10 chunk(s) held");
        write_timeline_log(&root, "timeline page: seek to 7662 ms");
        let text = read(&root.join("logs").join("timeline.log"));
        assert!(!text.contains("poll:"), "a heartbeat is not written: {text}");
        assert!(text.contains("] [note] [timeline] timeline page: seek to 7662 ms"), "{text}");
        let _ = std::fs::remove_dir_all(&root);
    }

    #[test]
    fn a_shell_log_moves_aside_past_a_mebibyte_and_timeline_log_never_does() {
        let root = scratch("rotate");
        let logs = root.join("logs");
        std::fs::create_dir_all(&logs).unwrap();
        std::fs::write(logs.join("ui.log"), vec![b'x'; 1024 * 1024 + 10]).unwrap();
        std::fs::write(logs.join("timeline.log"), vec![b'y'; 1024 * 1024 + 10]).unwrap();
        write_log(&root, "shell: after");
        write_timeline_log(&root, "timeline page: after");
        assert!(logs.join("ui.log.1").exists(), "the shell's log is kept as .1, not deleted");
        assert!(read(&logs.join("ui.log")).contains("shell: after"));
        assert!(!logs.join("timeline.log.1").exists(), "the engine owns timeline.log's rotation");
        let _ = std::fs::remove_dir_all(&root);
    }
}

#[cfg(test)]
mod timeout_tests {
    use super::command_timeout;
    use std::time::Duration;

    #[test]
    fn share_commands_get_time_for_slow_helpers_and_uploads() {
        assert_eq!(command_timeout("link.share"), Duration::from_secs(45));
        assert_eq!(command_timeout("share.discord"), Duration::from_secs(120));
        assert_eq!(command_timeout("timeline.save"), Duration::from_secs(900));
        assert_eq!(command_timeout("clips.list"), Duration::from_secs(60));
        assert_eq!(command_timeout("hello"), Duration::from_secs(10));
    }
}
