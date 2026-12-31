#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

//! The BuffrX editor host (`buffrx-ui.exe --editor [files...]`, `--editor --preview <file>`).
//!
//! The panel, its compact layout, Settings and the tray panel are drawn by the engine itself
//! (src/engine/ui): BuffrX is one process while no editor is open. This executable is the editor, and
//! the clip preview that becomes the editor when Edit is pressed, in a process of its own: closing it
//! frees every byte it used, and a crash in it never touches the engine.
//!
//! It is single-instance: a second launch hands its files to the first through the engine
//! (`editor.open`) and exits. A launch without `--editor` (an old shortcut) asks the engine to show its
//! panel, starting the engine when it is not running.

use std::env;
use std::fs;
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use tauri::{AppHandle, Emitter, Manager, WebviewUrl, WebviewWindowBuilder};

#[cfg(unix)]
mod loopback;
mod media;
mod pipe;
mod pool;
#[cfg_attr(not(windows), allow(dead_code))]  // the window over the game is placed by Wayland there
mod timeline_window;
mod words;

fn data_root() -> PathBuf {
    if let Ok(v) = env::var("BUFFRX_DATA_ROOT") {
        if !v.is_empty() {
            let p = PathBuf::from(v);
            let _ = fs::create_dir_all(&p);
            return p;
        }
    }
    let exe_dir = env::current_exe().ok().and_then(|p| p.parent().map(PathBuf::from)).unwrap_or_default();
    if exe_dir.join("portable.flag").exists() {
        let p = exe_dir.join("data");
        let _ = fs::create_dir_all(&p);
        return p;
    }
    // No profile to put it in: keep the data beside the binaries instead of resolving a relative
    // "BuffrX" against whatever working directory the launch happened to have.
    let p = account_data_root().unwrap_or_else(|| exe_dir.join("data"));
    let _ = fs::create_dir_all(&p);
    p
}

#[cfg(windows)]
fn account_data_root() -> Option<PathBuf> {
    env::var("LOCALAPPDATA").ok().filter(|local| !local.is_empty()).map(|local| PathBuf::from(local).join("BuffrX"))
}

/// The engine's own choice (app_data_root in src/platform/linux/fs.cpp).
#[cfg(unix)]
fn account_data_root() -> Option<PathBuf> {
    let full = |name: &str| env::var_os(name).map(PathBuf::from).filter(|folder| folder.is_absolute());
    full("XDG_DATA_HOME").or_else(|| full("HOME").map(|home| home.join(".local/share"))).map(|base| base.join("buffrx"))
}

pub(crate) fn engine_path() -> PathBuf {
    env::current_exe().ok().and_then(|p| p.parent().map(PathBuf::from)).unwrap_or_default().join(format!("buffrx-engine{}", env::consts::EXE_SUFFIX))
}

/// The two schemes every window serves: media (byte ranges from the allowed root) and thumbnails (cached
/// names only). One copy, so the editor and the Timeline cannot drift apart.
fn with_media_schemes<R: tauri::Runtime>(
    builder: tauri::Builder<R>,
    media_root: PathBuf,
    thumbnail_root: PathBuf,
) -> tauri::Builder<R> {
    builder
        .register_asynchronous_uri_scheme_protocol("media", move |_ctx, request, responder| {
            let root = media_root.clone();
            let path = request.uri().path().to_ascii_lowercase();
            let image = path.ends_with(".jpg") || path.ends_with(".jpeg") || path.ends_with(".png");
            let job = move || responder.respond(media::serve(&root, &request));
            if image { pool::run_image(job) } else { pool::run(job) }
        })
        .register_asynchronous_uri_scheme_protocol("thumbnails", move |_ctx, request, responder| {
            let root = thumbnail_root.clone();
            pool::run_image(move || {
                let name = media::percent_decode(request.uri().path().trim_start_matches('/'));
                let body = resolve_thumbnail(&root, &name).and_then(|p| fs::read(p).ok());
                let response = match body {
                    Some(bytes) => tauri::http::Response::builder()
                        .header("Content-Type", media::content_type(std::path::Path::new(&name)))
                        .header("Cache-Control", "max-age=3600")
                        .body(bytes)
                        .unwrap(),
                    None => tauri::http::Response::builder().status(404).body(Vec::new()).unwrap(),
                };
                responder.respond(response);
            });
        })
}

/// What this process was started to be.
#[derive(Clone)]
struct Launch {
    editor: bool,       // false: not an editor launch at all (hand over to the engine's panel)
    view: String,       // "editor" | "preview" | "timeline"
    files: Vec<String>, // the files it was opened with
    timeline: bool,      // `--timeline [session]`: the on-demand Timeline preview
    timeline_session: String, // the session it opens on, empty for its empty state
    parent: isize,
    language: String,    // `--language <file>`: the words of the person's language, empty for English
}

fn parse_launch(args: &[String]) -> Launch {
    let mut launch = Launch { editor: false, view: "editor".into(), files: Vec::new(), timeline: false, timeline_session: String::new(), parent: 0, language: String::new() };
    let mut section = "files";
    for arg in args.iter().skip(1) {
        match arg.as_str() {
            "--editor" => launch.editor = true,
            "--parent" => section = "parent",
            "--language" => section = "language",
            "--preview" => {
                launch.editor = true;
                launch.view = "preview".into();
            }
            "--timeline" => {
                launch.timeline = true;
                launch.view = "timeline".into();
                section = "timeline";
            }
            other if !other.starts_with("--") => match section {
                "parent" => {
                    launch.parent = other.parse().unwrap_or(0);
                    section = "files";
                }
                "language" => {
                    launch.language = other.to_string();
                    section = "files";
                }
                "timeline" => {
                    launch.timeline_session = other.to_string();
                    section = "files";
                }
                _ => {
                    if launch.editor {
                        launch.files.push(other.to_string())
                    }
                }
            },
            _ => {}
        }
    }
    launch
}

/// True when this process is the first holder of `name`: a lock on an open file, which goes with the process whatever way that ends.
#[cfg(unix)]
fn acquire_instance(name: &str) -> bool {
    let folder = pipe::runtime_folder().unwrap_or_else(data_root);
    let name = name.trim_start_matches("Local\\").replace('/', "_");
    // No place for a lock: starting is better than refusing forever.
    let Ok(file) = fs::OpenOptions::new().write(true).create(true).truncate(false).open(folder.join(format!("{name}.lock"))) else { return true };
    let first = !matches!(file.try_lock(), Err(fs::TryLockError::WouldBlock));
    std::mem::forget(file);  // the lock lasts as long as the process
    first
}

/// True when this process is the first holder of `name`: a named mutex, one per role.
#[cfg(windows)]
fn acquire_instance(name: &str) -> bool {
    use std::ffi::CString;
    extern "system" {
        fn CreateMutexA(attributes: *mut std::ffi::c_void, owner: i32, name: *const i8) -> *mut std::ffi::c_void;
        fn GetLastError() -> u32;
    }
    let name = CString::new(name).unwrap();
    let handle = unsafe { CreateMutexA(std::ptr::null_mut(), 0, name.as_ptr()) };
    // ERROR_ALREADY_EXISTS (183): another process holds the mutex.
    handle.is_null() || unsafe { GetLastError() } != 183
}

/// True when this process is the first Timeline preview. A mutex of its own: the preview may run beside
/// the editor, but there is only ever one preview.
fn acquire_timeline_instance() -> bool {
    // A test strip takes a name of its own (its engine's pipe), so tests never stand in the way of the person's Alt+4
    // or of each other.
    let test = timeline_window::test_strip().then(|| env::var("BUFFRX_PIPE").unwrap_or_default().replace('\\', "_"));
    acquire_instance(&match test {
        Some(pipe) => format!("Local\\BuffrX.timeline.test.{pipe}"),
        None => "Local\\BuffrX.timeline.SingleInstance".to_string(),
    })
}

#[cfg(windows)]
fn open_engine() -> std::io::Result<fs::File> {
    fs::OpenOptions::new().read(true).write(true).open(pipe::pipe_name())
}

/// A read on this socket ends after five seconds, so a hung engine cannot hold a launch.
#[cfg(unix)]
fn open_engine() -> std::io::Result<std::os::unix::net::UnixStream> {
    let socket = std::os::unix::net::UnixStream::connect(pipe::pipe_name())?;
    socket.set_read_timeout(Some(std::time::Duration::from_secs(5)))?;
    socket.set_write_timeout(Some(std::time::Duration::from_secs(5)))?;
    Ok(socket)
}

/// Sends one command to the engine and waits for its answer: how a second launch hands its request to
/// the first instance.
fn engine_once(cmd: &str, args: serde_json::Value) -> bool {
    engine_once_with_timeout(cmd, args, std::time::Duration::from_secs(5))
}

/// Sends one command to the engine and waits at most `timeout` for its answer. A closing Timeline uses a
/// short one, so releasing its lease never holds the process open on a hung engine.
fn engine_once_with_timeout(cmd: &str, args: serde_json::Value, timeout: std::time::Duration) -> bool {
    use std::io::{Read, Write};
    use std::time::Instant;
    let Ok(mut pipe) = open_engine() else { return false };
    let deadline = Instant::now() + timeout;
    #[cfg(unix)]
    {
        let _ = pipe.set_read_timeout(Some(timeout));
        let _ = pipe.set_write_timeout(Some(timeout));
    }
    let mut send = |frame: String| -> bool {
        let bytes = frame.into_bytes();
        pipe.write_all(&(bytes.len() as u32).to_le_bytes()).is_ok() && pipe.write_all(&bytes).is_ok()
    };
    let ok = send(serde_json::json!({"id": 1, "cmd": "hello", "args": {"client": "forward"}}).to_string())
        && send(serde_json::json!({"id": 2, "cmd": cmd, "args": args}).to_string());
    if !ok {
        return false;
    }
    // A hung engine must not leave an invisible process waiting forever: wait for a whole frame, never
    // block inside a read that may never return.
    #[cfg(windows)]
    extern "system" {
        fn PeekNamedPipe(handle: *mut std::ffi::c_void, buffer: *mut std::ffi::c_void, size: u32,
                        read: *mut u32, available: *mut u32, left: *mut u32) -> i32;
    }
    #[cfg(windows)]
    fn read_by_deadline(pipe: &mut std::fs::File, buf: &mut [u8], deadline: Instant) -> bool {
        use std::os::windows::io::AsRawHandle;
        let needed = buf.len();
        loop {
            let mut available = 0u32;
            let ok = unsafe {
                PeekNamedPipe(pipe.as_raw_handle(), std::ptr::null_mut(), 0, std::ptr::null_mut(), &mut available, std::ptr::null_mut())
            };
            if ok == 0 {
                return false;
            }
            if available as usize >= needed {
                return pipe.read_exact(buf).is_ok();
            }
            if Instant::now() >= deadline {
                return false;
            }
            std::thread::sleep(std::time::Duration::from_millis(10));
        }
    }
    #[cfg(unix)]
    fn read_by_deadline(pipe: &mut std::os::unix::net::UnixStream, buf: &mut [u8], deadline: Instant) -> bool {
        let mut got = 0usize;
        while got < buf.len() {
            let Some(rem) = deadline.checked_duration_since(Instant::now()) else { return false };
            if rem.is_zero() {
                return false;
            }
            let _ = pipe.set_read_timeout(Some(rem));
            match pipe.read(&mut buf[got..]) {
                Ok(0) => return false,
                Ok(n) => got += n,
                Err(e) if e.kind() == std::io::ErrorKind::Interrupted => continue,
                Err(_) => return false,
            }
        }
        true
    }
    // Read until the second answer (events may come first).
    for _ in 0..16 {
        let mut header = [0u8; 4];
        if !read_by_deadline(&mut pipe, &mut header, deadline) {
            return false;
        }
        let length = u32::from_le_bytes(header) as usize;
        if length > 4 * 1024 * 1024 {
            return false;
        }
        let mut body = vec![0u8; length];
        if !read_by_deadline(&mut pipe, &mut body, deadline) {
            return false;
        }
        if String::from_utf8_lossy(&body).contains("\"id\":2") {
            return true;
        }
    }
    false
}

/// Releases the Timeline preview's lease before its process leaves, so the footage is not retained for
/// the rest of the ten-minute lease.
fn release_timeline_lease() {
    engine_once_with_timeout(
        "timeline.unpin",
        serde_json::json!({"owner": "timeline-preview"}),
        std::time::Duration::from_millis(500),
    );
}

fn run_self_test() {
    use std::io::{Read, Write};
    let mut file = None;
    for _ in 0..50 {
        if let Ok(f) = open_engine() {
            file = Some(f);
            break;
        }
        std::thread::sleep(std::time::Duration::from_millis(100));
    }
    let Some(mut file) = file else {
        eprintln!("SELF_TEST_FAIL no engine");
        std::process::exit(1);
    };
    let frame = br#"{"id":1,"cmd":"hello"}"#;
    if file.write_all(&(frame.len() as u32).to_le_bytes()).is_err() || file.write_all(frame).is_err() {
        eprintln!("SELF_TEST_FAIL write");
        std::process::exit(1);
    }
    let mut header = [0u8; 4];
    if file.read_exact(&mut header).is_err() {
        eprintln!("SELF_TEST_FAIL read header");
        std::process::exit(1);
    }
    let mut buf = vec![0u8; u32::from_le_bytes(header) as usize];
    if file.read_exact(&mut buf).is_err() {
        eprintln!("SELF_TEST_FAIL read body");
        std::process::exit(1);
    }
    println!("SELF_TEST_OK {}", String::from_utf8_lossy(&buf));
    std::process::exit(0);
}

/// How much larger than usual the person has made text. WebKit would grow the letters alone, out of their places: the desktop's
/// setting is taken from it here, and the windows zoom their whole page, as far as it still has the room its layout is made for.
#[cfg(unix)]
fn take_text_scale() -> f64 {
    // Read once: the desktop value is reset below so WebKit does not grow text out of its places, and a second
    // window in this process (Timeline after the editor, or the reverse) must get the same scale, not 1.0.
    static TEXT: std::sync::OnceLock<f64> = std::sync::OnceLock::new();
    *TEXT.get_or_init(|| {
        use gtk::prelude::GtkSettingsExt;
        let Some(settings) = gtk::Settings::default() else { return 1.0 };
        let scale = settings.gtk_xft_dpi() as f64 / 1024.0 / 96.0;
        settings.set_gtk_xft_dpi(96 * 1024);
        if (0.5..=4.0).contains(&scale) { scale } else { 1.0 }
    })
}

/// The page's scale in a window of this size: the text size wanted, as far as the layout has `roomy` space for it. A tiling
/// desktop may give the window less than its smallest size: then the page shrinks, so no control is ever cut off.
#[cfg(any(unix, test))]
fn page_zoom(text: f64, window: (f64, f64), roomy: (f64, f64), least: (f64, f64)) -> f64 {
    let fit = |page: (f64, f64)| (window.0 / page.0).min(window.1 / page.1);
    if fit(least) < 1.0 { fit(least).max(0.5) } else { text.min(fit(roomy)).max(1.0) }
}

/// The desktop's text size, read once when the editor opens (on the window thread). Windows puts it in the monitor's scale.
fn editor_text() -> f64 {
    #[cfg(unix)]
    {
        take_text_scale()
    }
    #[cfg(not(unix))]
    1.0
}

#[cfg(unix)]
fn editor_zoom(window: (f64, f64)) -> f64 {
    page_zoom(editor_text(), window, (1400.0, 880.0), EDITOR_MIN)
}

/// Where the page finds the person's files when the system's page player cannot play them from a scheme.
#[cfg(unix)]
fn files_script(data_root: &std::path::Path) -> String {
    match loopback::start(data_root.to_path_buf()) {
        Ok(base) => format!("window.__BUFFRX_FILES={base:?};"),
        Err(error) => {
            pipe::write_log(data_root, &format!("shell: no server for the page's files, so videos cannot play: {error}"));
            String::new()
        }
    }
}

fn view_script(view: &str) -> String {
    format!("window.__BUFFRX_VIEW={view:?};")
}

/// Events the engine sends to a running editor.
pub fn handle_engine_event(app: &AppHandle, name: &str, data: &serde_json::Value) {
    match name {
        "editor.files" => {
            let files = data.get("files").cloned().unwrap_or_default();
            if let Some(list) = files.as_array() {
                let paths: Vec<PathBuf> = list.iter().filter_map(|f| f.as_str()).map(PathBuf::from).collect();
                media::allow_dropped(&paths);
            }
            if let Some(window) = app.get_webview_window("editor") {
                let _ = window.unminimize();
                let _ = window.show();
                let _ = window.set_focus();
                // A clip clicked in the panel plays; "Trim in editor" edits.
                let preview = data.get("preview").and_then(|v| v.as_bool()).unwrap_or(false);
                let _ = window.emit(if preview { "preview-files" } else { "editor-files" }, files);
            }
        }
        "timeline.close" => {
            // Only the Timeline preview acts on this: an open Editor shares the engine broadcast stream and stays open.
            let is_timeline = app.try_state::<Arc<Shared>>().map(|shared| shared.launch.timeline).unwrap_or(false);
            if !is_timeline {
                return;
            }
            pipe::write_log(&data_root(), "shell: the engine sent timeline.close; the Timeline window goes with it");
            release_timeline_lease();
            if let Some(shared) = app.try_state::<Arc<Shared>>() { media::cancel_all(&shared.exports); }
            app.exit(0)
        }
        "app.quit" => {
            pipe::write_log(&data_root(), &format!("shell: the engine sent {name}; the window goes with it"));
            if let Some(shared) = app.try_state::<Arc<Shared>>() { media::cancel_all(&shared.exports); }
            app.exit(0)
        }
        _ => {}
    }
}

struct Shared {
    data_root: PathBuf,
    launch: Launch,
    exports: Arc<media::Exports>,
}

/// The main panel's design-unit sizes at its 1.2 UI scale, expressed in logical pixels.
// The editor's start size, minimum and maximum, 35% above what they were (1152x816, 940.8x604.8, 1440x1008).
const EDITOR_SIZE: (f64, f64) = (1555.2, 1101.6);
const EDITOR_MIN: (f64, f64) = (1270.08, 816.48);
const EDITOR_MAX: (f64, f64) = (1944.0, 1360.8);

/// The editor's size, minimum and maximum for a monitor's work area, in logical pixels.
///
/// At 200% the default and minimum can exceed a 1920x1040 work area. All three sizes are clamped to
/// the work area in physical pixels and turned back into logical ones, so the editor still fits a
/// 1024x600 screen. The maximum grows with the desktop's text size, as the page does.
fn editor_sizes(work: (u32, u32), scale: f64, text: f64) -> ((f64, f64), (f64, f64), (f64, f64)) {
    let scale = if scale.is_finite() && scale > 0.1 { scale } else { 1.0 };
    let fit = |(width, height): (f64, f64)| {
        ((width * scale).min(work.0 as f64) / scale, (height * scale).min(work.1 as f64) / scale)
    };
    (fit(EDITOR_SIZE), fit(EDITOR_MIN), fit((EDITOR_MAX.0 * text.max(1.0), EDITOR_MAX.1 * text.max(1.0))))
}

/// A tiling desktop gives a window less than its smallest size and shows only a part of it. On Linux the page shrinks with its
/// window instead (`page_zoom`), so the window may be smaller than the page's own least size.
fn window_min(min: (f64, f64)) -> (f64, f64) {
    if cfg!(unix) { (min.0 / 2.0, min.1 / 2.0) } else { min }
}

/// The limits last given to the editor window, so a move that changes nothing writes nothing.
static EDITOR_MIN_SET: std::sync::OnceLock<std::sync::Mutex<Option<(u64, u32, u32, u32, u32)>>> = std::sync::OnceLock::new();

/// While the preview is fullscreen the window owns the monitor; the editor's design max must not
/// shrink it back. Set by the preview's own command, cleared when it leaves.
static PREVIEW_FULLSCREEN: AtomicBool = AtomicBool::new(false);

/// The editor is on screen with its first size. Until then a move says nothing about where it will be.
static EDITOR_PLACED: AtomicBool = AtomicBool::new(false);

/// Fits the editor to the monitor it is on. Called when it opens, and again when it moves to another
/// monitor or its scale changes: a window carries the minimum it was given on the first, so one moved
/// from a 100% monitor to a 200% one keeps a minimum larger than the screen.
fn clamp_editor(
    label: &str,
    monitor: Option<&tauri::Monitor>,
    current: Option<(u32, u32)>,
    set_min: impl FnOnce(f64, f64),
    set_max: impl FnOnce(f64, f64),
    set_size: impl FnOnce(f64, f64),
) {
    if label != "editor" {
        return;
    }
    if PREVIEW_FULLSCREEN.load(Ordering::Relaxed) {
        return;
    }
    let Some(monitor) = monitor else { return };
    let scale = monitor.scale_factor();
    let work = monitor.work_area().size;
    let (_, min, max) = editor_sizes((work.width, work.height), scale, editor_text());
    let min = window_min(min);
    let key = (scale.to_bits(), min.0.round() as u32, min.1.round() as u32, max.0.round() as u32, max.1.round() as u32);
    let known = EDITOR_MIN_SET.get_or_init(Default::default);
    let mut known = known.lock().unwrap_or_else(|poisoned| poisoned.into_inner());
    let write_min = *known != Some(key);
    if write_min {
        *known = Some(key);
    }
    drop(known); // never held across a call that can post another window event
    if write_min {
        set_min(min.0, min.1);
        set_max(max.0, max.1);
    }
    // Only shrink dimensions outside the new limits; keep the other dimension the person chose.
    if let Some((width, height)) = current {
        let fit = ((max.0 * scale).round() as u32, (max.1 * scale).round() as u32);
        if width > fit.0 || height > fit.1 {
            set_size((width as f64 / scale).min(max.0), (height as f64 / scale).min(max.1));
        }
    }
}

/// Starts the engine and asks it to show its panel (an old shortcut to buffrx-ui.exe still opens BuffrX).
fn hand_over_to_engine() {
    if engine_once("ui.show", serde_json::json!({"view": "main"})) {
        return;
    }
    let engine = engine_path();
    if engine.exists() {
        let mut command = std::process::Command::new(engine);
        command.arg("--show");
        #[cfg(windows)]
        {
            use std::os::windows::process::CommandExt;
            command.creation_flags(0x08000000);  // CREATE_NO_WINDOW: the engine is a console binary
        }
        let _ = command.spawn();
    }
}

/// A failed start must not be a line in a log file only. The panel has already stepped aside for the editor, so a box is
/// the one thing a person will still see. `BUFFRX_TEST_NO_DIALOGS=1` answers at once, so a probe never waits on a click.
fn start_failed(title: &str, text: &str) {
    // There is no box without a toolkit, and on Linux the toolkit is what most often failed: the panel comes back instead.
    #[cfg(unix)]
    {
        eprintln!("{title}: {text}");
        engine_once("ui.show", serde_json::json!({"view": "main"}));
    }
    #[cfg(windows)]
    {
        if std::env::var_os("BUFFRX_TEST_NO_DIALOGS").is_some() {
            return;
        }
        use std::ffi::OsStr;
        use std::os::windows::ffi::OsStrExt;
        extern "system" {
            fn MessageBoxW(hwnd: *mut std::ffi::c_void, text: *const u16, caption: *const u16, kind: u32) -> i32;
        }
        let wide = |s: &str| -> Vec<u16> { OsStr::new(s).encode_wide().chain(std::iter::once(0)).collect() };
        let body = wide(text);
        let caption = wide(title);
        // An error icon, no buttons beyond OK (0), and the foreground: this is the only window at that moment.
        const MB_ICONERROR: u32 = 0x0000_0010;
        const MB_SETFOREGROUND: u32 = 0x0001_0000;
        unsafe { MessageBoxW(std::ptr::null_mut(), body.as_ptr(), caption.as_ptr(), MB_ICONERROR | MB_SETFOREGROUND) };
    }
}

/// WebKit plays through the system's GStreamer, and Fedora and others leave H.264 and HEVC out of theirs: the plugin beside
/// this program has them (tools/linux/build-web-decoder.sh). GStreamer keeps its list of plugins in a file; ours is a file of
/// its own, so no other program's list changes.
#[cfg(target_os = "linux")]
fn offer_own_decoders() {
    let Some(plugins) = env::current_exe().ok().and_then(|exe| Some(exe.parent()?.parent()?.join("lib/gstreamer-1.0"))).filter(|p| p.is_dir()) else {
        return;
    };
    let before = env::var_os("GST_PLUGIN_PATH_1_0").or_else(|| env::var_os("GST_PLUGIN_PATH")).unwrap_or_default();
    let all = std::iter::once(plugins).chain(env::split_paths(&before).filter(|p| !p.as_os_str().is_empty()));
    if let Ok(path) = env::join_paths(all) {
        env::set_var("GST_PLUGIN_PATH_1_0", path);
    }
    if env::var_os("GST_REGISTRY_1_0").is_none() && env::var_os("GST_REGISTRY").is_none() {
        let folder = data_root().join("cache");
        if fs::create_dir_all(&folder).is_ok() {
            env::set_var("GST_REGISTRY_1_0", folder.join("gstreamer.bin"));
        }
    }
}

/// Decides whether WebKitGTK's DMA-BUF renderer must be turned off before the first window opens.
/// On NVIDIA's own driver (including PRIME offload on hybrid laptops) it can end the window ("Error 71")
/// or leave it blank (tauri.app, "Linux graphics issues"). On X11 sessions (tested on Intel UHD Mesa +
/// WebKitGTK 2.52), DMA-BUF corrupts WebGL2 video canvas previews (Sharpen turns black, Smooth Motion
/// renders horizontal static bands); the copy path draws cleanly.
#[cfg(any(target_os = "linux", test))]
fn nvidia_offload_env(prime: Option<&str>, glx_vendor: Option<&str>, gbm_backend: Option<&str>) -> bool {
    prime.is_some_and(|v| v == "1" || v.eq_ignore_ascii_case("true"))
        || glx_vendor.is_some_and(|v| v.eq_ignore_ascii_case("nvidia"))
        || gbm_backend.is_some_and(|v| v.eq_ignore_ascii_case("nvidia-drm"))
}

#[cfg(any(target_os = "linux", test))]
fn needs_dmabuf_off(
    nvidia_draws: bool,
    session_type: Option<&str>,
    wayland_display: Option<&str>,
    x_display: Option<&str>,
) -> bool {
    if nvidia_draws {
        return true;
    }
    if session_type.is_some_and(|s| s.eq_ignore_ascii_case("x11")) {
        return true;
    }
    let has_wayland = wayland_display.is_some_and(|s| !s.is_empty());
    let has_x11 = x_display.is_some_and(|s| !s.is_empty());
    !has_wayland && has_x11
}

/// On NVIDIA's own driver and on X11 sessions, turns off WebKitGTK's DMA-BUF renderer (and explicit sync on NVIDIA).
/// Its other path costs a copy of each picture and draws everywhere. A value a person already set stays.
#[cfg(target_os = "linux")]
fn configure_webkit_graphics() {
    let cards = || fs::read_dir("/sys/class/drm").into_iter().flatten().flatten().map(|card| card.path().join("device"));
    let nvidia = |device: &std::path::Path| fs::read_link(device.join("driver")).is_ok_and(|driver| driver.ends_with("nvidia"));
    let first = |device: &std::path::Path| fs::read_to_string(device.join("boot_vga")).is_ok_and(|flag| flag.trim() == "1");
    let has_nvidia = cards().any(|d| nvidia(&d));
    let offload = nvidia_offload_env(
        env::var("__NV_PRIME_RENDER_OFFLOAD").ok().as_deref(),
        env::var("__GLX_VENDOR_LIBRARY_NAME").ok().as_deref(),
        env::var("GBM_BACKEND").ok().as_deref(),
    );
    let draws = cards().any(|device| nvidia(&device) && first(&device))
        || (has_nvidia && (!cards().any(|d| first(&d)) || offload));
    let session = env::var("XDG_SESSION_TYPE").ok();
    let wayland = env::var("WAYLAND_DISPLAY").ok();
    let x11 = env::var("DISPLAY").ok();
    if needs_dmabuf_off(draws, session.as_deref(), wayland.as_deref(), x11.as_deref())
        && env::var_os("WEBKIT_DISABLE_DMABUF_RENDERER").is_none()
    {
        env::set_var("WEBKIT_DISABLE_DMABUF_RENDERER", "1");
    }
    if draws && env::var_os("__NV_DISABLE_EXPLICIT_SYNC").is_none() {
        env::set_var("__NV_DISABLE_EXPLICIT_SYNC", "1");
    }
}

fn main() {
    // The release profile aborts on a panic: without this the window went and no log said why.
    let panic_root = data_root();
    std::panic::set_hook(Box::new(move |info| pipe::write_log(&panic_root, &format!("shell: panic: {info}"))));
    let args: Vec<String> = env::args().collect();
    // WebView2 reads WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS from our environment; a leftover from a
    // debugging shell can turn on Chromium logging and a console window, so the value is replaced, not
    // inherited. The one flag kept is the autoplay policy: the Timeline preview opens on footage and
    // Live plays the chunk the writer holds, and Chromium otherwise blocks that unmuted play until a
    // trusted click. The panel's own clip page sets the same flag for the same reason.
    #[cfg(windows)]
    {
        extern "system" {
            fn SetEnvironmentVariableA(name: *const u8, value: *const u8) -> i32;
        }
        unsafe {
            SetEnvironmentVariableA(
                b"WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS\0".as_ptr(),
                b"--autoplay-policy=no-user-gesture-required\0".as_ptr(),
            )
        };
    }
    #[cfg(target_os = "linux")]
    {
        offer_own_decoders();
        configure_webkit_graphics();
    }
    if args.iter().any(|a| a == "--self-test") {
        run_self_test();
        return;
    }
    let launch = parse_launch(&args);
    words::open(&launch.language);
    if launch.timeline {
        run_timeline(launch);
        return;
    }
    if !launch.editor {
        hand_over_to_engine();
        return;
    }
    if launch.parent == 0 && !acquire_instance("Local\\BuffrX.editor.SingleInstance") {
        // The first editor does the work; this one only passes the files along.
        engine_once("editor.open", serde_json::json!({"files": launch.files, "preview": launch.view == "preview"}));
        return;
    }

    let data = data_root();
    let embedded = launch.parent != 0;
    media::cleanup_timeline_cache(&data);
    let shared = Arc::new(Shared { data_root: data.clone(), launch: launch.clone(), exports: Arc::new(media::Exports::default()) });
    let media_root = data.clone();
    let thumbnail_root = data.clone();
    let builder = tauri::Builder::default()
        .manage(shared.clone())
        .invoke_handler(tauri::generate_handler![
            engine_request,
            get_launch,
            editor_ready,
            editor_leaving,
            parent_drag,
            parent_minimise,
            parent_expand,
            get_data_root,
            preview_fullscreen,
            preview_fullscreen_state,
            preview_proxy,
            timeline_preview_proxy,
            media_run,
            media_read_cancel,
            timeline_merge,
            timeline_forget,
            media_export,
            media_cancel,
            unique_path,
            write_image,
            copy_image,
            pick_clips,
            pick_music
        ]);
    let result = with_media_schemes(builder, media_root, thumbnail_root)
        .on_window_event(|window, event| match event {
            // Files dropped on the editor may be read from wherever they are: the user handed them over.
            // The editor hears of the drop from here as well as from the page's own listener, so a drop is
            // never lost to the page's side failing to register; the page ignores the repeat.
            tauri::WindowEvent::DragDrop(tauri::DragDropEvent::Drop { paths, .. }) => {
                media::allow_dropped(paths);
                if window.label() == "editor" {
                    let files: Vec<String> = paths.iter().map(|path| path.to_string_lossy().into_owned()).collect();
                    let _ = window.emit("editor-files", files);
                }
            }
            // Another monitor, or another scale on this one: the window and its minimum follow it.
            tauri::WindowEvent::Moved(_) | tauri::WindowEvent::ScaleFactorChanged { .. } if EDITOR_PLACED.load(Ordering::Relaxed) && window.app_handle().try_state::<Arc<Shared>>().map(|s| s.launch.parent == 0).unwrap_or(true) => clamp_editor(
                window.label(),
                window.current_monitor().ok().flatten().as_ref(),
                window.inner_size().ok().map(|size| (size.width, size.height)),
                |width, height| {
                    let _ = window.set_min_size(Some(tauri::LogicalSize::new(width, height)));
                },
                |width, height| {
                    let _ = window.set_max_size(Some(tauri::LogicalSize::new(width, height)));
                },
                |width, height| {
                    let _ = window.set_size(tauri::LogicalSize::new(width, height));
                },
            ),
            #[cfg(unix)]
            tauri::WindowEvent::Resized(size) if window.label() == "editor" => {
                let size = size.to_logical::<f64>(window.scale_factor().unwrap_or(1.0));
                if let Some(page) = window.app_handle().get_webview_window("editor") {
                    let _ = page.set_zoom(editor_zoom((size.width, size.height)));
                }
            }
            // The process ends with its window, and takes its exports with it.
            tauri::WindowEvent::Destroyed => {
                pipe::write_log(&data_root(), &format!("shell: window {} was destroyed; the process ends", window.label()));
                if let Some(shared) = window.app_handle().try_state::<Arc<Shared>>() {
                    media::cancel_all(&shared.exports);
                    // On Windows opening the editor stepped the panel aside: closing it brings the panel back, in its full form.
                    // On Linux the panel was never hidden, so closing the editor must not raise it over the desktop.
                    // A clip preview never hid the panel, and the Timeline preview is not an editor.
                    #[cfg(windows)]
                    if window.label() == "editor" && shared.launch.view == "editor" && shared.launch.parent == 0 {
                        engine_once("ui.show", serde_json::json!({"view": "main"}));
                    }
                }
                window.app_handle().exit(0);
            }
            _ => {}
        })
        .setup(move |app| {
            let handle = app.handle().clone();
            // Files the editor was opened with are as much the user's choice as a drop.
            media::allow_dropped(&launch.files.iter().map(PathBuf::from).collect::<Vec<_>>());
            // The editor never starts the engine: it may run without one.
            let pipe = Arc::new(pipe::PipeClient::new(handle.clone(), data.clone(), engine_path(), false));
            app.manage(pipe.clone());
            pipe.start();
            // The editor opens inside the work area of the monitor it is on: at 200% its own size and
            // minimum are larger than a 1080p screen.
            let (start, min, max) = app
                .primary_monitor()
                .ok()
                .flatten()
                // Wayland names no primary monitor: a size that fits the smallest fits wherever the window lands.
                .or_else(|| app.available_monitors().ok()?.into_iter().min_by_key(|monitor| monitor.size().width as u64 * monitor.size().height as u64))
                .map(|monitor| editor_sizes((monitor.work_area().size.width, monitor.work_area().size.height), monitor.scale_factor(), editor_text()))
                .unwrap_or((EDITOR_SIZE, EDITOR_MIN, EDITOR_MAX));
            #[cfg(windows)]
            let zoom = 1.0;
            #[cfg(unix)]
            let zoom;
            let mut editor = WebviewWindowBuilder::new(app, "editor", WebviewUrl::App("index.html".into()))
                .title(if launch.view == "preview" { words::tr("BuffrX Preview") } else { words::tr("BuffrX Editor") })
                .inner_size(start.0, start.1)
                .maximizable(false)
                .decorations(false)
                .shadow(false)
                .theme(Some(tauri::Theme::Dark))
                // 4G: the window's own ground, the default theme's (Clutch, the page's first paint), so the frame never shows
                // WebView2's white before the page has painted. The editor and the preview are opaque; only the Timeline is not.
                .background_color(tauri::window::Color(11, 12, 13, 255))
                .initialization_script(words::script())
                .initialization_script(&format!("{}window.__BUFFRX_EMBEDDED={};", view_script(&launch.view), launch.parent != 0));
            #[cfg(windows)]
            if launch.parent != 0 {
                editor = editor.parent_raw(windows::Win32::Foundation::HWND(launch.parent as *mut _)).visible(false);
            } else {
                editor = editor.min_inner_size(min.0, min.1).max_inner_size(max.0, max.1);
            }
            #[cfg(unix)]
            {
                // The page grows with the desktop's text size, so its window does too. A Wayland desktop does not say how much of
                // the screen its bars and title bars take: some is left for them. On a small screen that is less than the page's
                // own least size, and the page shrinks (`page_zoom`) rather than hang over the edge.
                let text = editor_text();
                let room = |wanted: f64, limit: f64| (wanted * text).min(limit * 0.9);
                let start = (room(EDITOR_SIZE.0, max.0), room(EDITOR_SIZE.1, max.1));
                let _ = min;
                zoom = editor_zoom(start);
                // Some desktops give a new window a size of their own, but none goes under a window's smallest size: it opens with
                // the size it wants as its smallest, and gets the real one once it is on screen (`settle` below). The same size as
                // its largest makes a tiling desktop let it float, as it does a dialog: half a screen is too little for an editor.
                editor = editor
                    .inner_size(start.0, start.1)
                    .min_inner_size(start.0, start.1)
                    .max_inner_size(start.0, start.1)
                    .initialization_script(&files_script(&data));
            }
            // A probe drives the page over the DevTools protocol instead of guessing at pixels: the port is opened
            // only when the variable is set, so a packaged BuffrX never listens for one.
            // 3.2: the browser features the page never shows (the Office and PDF bars, SmartScreen lookups) are off from the start,
            // with or without the debug port.
            #[cfg(windows)]
            {
                let mut browser_args = String::from("--disable-features=msWebOOUI,msPdfOOUI,msSmartScreenProtection");
                if let Ok(port) = std::env::var("BUFFRX_WEBVIEW_DEBUG_PORT") {
                    if !port.is_empty() {
                        browser_args.push_str(&format!(" --remote-debugging-port={port}"));
                    }
                }
                editor = editor.additional_browser_args(&browser_args);
            }
            let editor = editor.build()?;
            #[cfg(windows)]
            if let Ok(hwnd) = editor.hwnd() {
                square_window_corners(hwnd.0 as isize);
            }
            // The monitor the window actually landed on, which is not always the primary one.
            let window = editor.clone();
            let settle = move || {
                EDITOR_PLACED.store(true, Ordering::Relaxed);
                clamp_editor(
                    window.label(),
                    window.current_monitor().ok().flatten().as_ref(),
                    window.inner_size().ok().map(|size| (size.width, size.height)),
                    |width, height| {
                        let _ = window.set_min_size(Some(tauri::LogicalSize::new(width, height)));
                    },
                    |width, height| {
                        let _ = window.set_max_size(Some(tauri::LogicalSize::new(width, height)));
                    },
                    |width, height| {
                        let _ = window.set_size(tauri::LogicalSize::new(width, height));
                    },
                )
            };
            #[cfg(windows)]
            if launch.parent == 0 {
                settle();
                // In the middle of what the taskbar leaves free: Windows' own place for a new window is a step down and to the
                // right, and on a 1080p screen the editor is as tall as the screen allows, so its lower edge could end up under it.
                if let (Ok(Some(monitor)), Ok(size)) = (editor.current_monitor(), editor.outer_size()) {
                    let work = monitor.work_area();
                    let _ = editor.set_position(tauri::PhysicalPosition::new(
                        work.position.x + (work.size.width as i32 - size.width as i32).max(0) / 2,
                        work.position.y + (work.size.height as i32 - size.height as i32).max(0) / 2,
                    ));
                }
            }
            #[cfg(unix)]
            {
                let settle = std::cell::Cell::new(Some(settle));
                let on_screen = move || {
                    if let Some(settle) = settle.take() {
                        gtk::glib::timeout_add_local_once(std::time::Duration::from_millis(300), settle);
                    }
                };
                let window = editor.gtk_window()?;
                // It can be on screen already, and then no second word of it comes.
                if gtk::prelude::WidgetExt::is_mapped(&window) {
                    on_screen();
                } else {
                    gtk::prelude::WidgetExt::connect_map(&window, move |_| on_screen());
                }
            }
            // The editor is drawn at the page's own size (the owner asked for it larger than the panel's text). It is a
            // zoom, so pointer positions and element rectangles stay in step and the trim and crop handles still land.
            let _ = editor.set_zoom(zoom);
            Ok(())
        })
        .build(tauri::generate_context!());
    match result {
        Ok(app) => app.run(|_app, _event| {}),
        Err(e) => {
            pipe::write_log(&data_root(), &format!("editor could not start: {e}"));
            if embedded { std::process::exit(1); }
            // The engine hid its panel for this window, so the box is the only way the person learns why it never came.
            start_failed(
                "BuffrX",
                &words::tr("The editor did not open.\n\nRecording, clips, screenshots and the panel keep working.\n\nThe details are in this file:\n{path}")
                    .replace("{path}", &data_root().join("logs").join("engine.log").display().to_string()),
            );
        }
    }
}

/// The Timeline preview (`--timeline <session>`): the engine's Alt+4 starts it when playable footage
/// exists. Its own process, so closing the window gives the player's memory back. It shows the 75% slide
/// window (timeline_window) with the preview page (ui/src/timeline), which reads `timeline.get` through
/// the pipe and ends the process when it closes.
fn run_timeline(launch: Launch) {
    if !acquire_timeline_instance() {
        // One preview runs. The engine already tracks that one; a second launch has nothing to do.
        return;
    }
    let data = data_root();
    let media_root = data.clone();
    let thumbnail_root = data.clone();
    let shared = Arc::new(Shared { data_root: data.clone(), launch: launch.clone(), exports: Arc::new(media::Exports::default()) });
    let builder = tauri::Builder::default()
        .manage(shared.clone())
        .invoke_handler(tauri::generate_handler![engine_request, get_launch, timeline_log, timeline_exit, timeline_height, timeline_hide, timeline_ready, timeline_fade, timeline_leave, timeline_backdrop, timeline_share_screen, preview_proxy, timeline_preview_proxy, timeline_live_copy, media_run, media_read_cancel, media_cancel]);
    let result = with_media_schemes(builder, media_root, thumbnail_root)
        .on_window_event(|window, event| {
            // The process ends with its window, and takes the player with it.
            if let tauri::WindowEvent::Destroyed = event {
                pipe::write_log(&data_root(), &format!("shell: window {} was destroyed; the process ends", window.label()));
                release_timeline_lease();
                if let Some(shared) = window.app_handle().try_state::<Arc<Shared>>() { media::cancel_all(&shared.exports); }
                window.app_handle().exit(0);
            }
        })
        .setup(move |app| {
            let handle = app.handle().clone();
            // The preview never starts the engine: it was started by it.
            let pipe = Arc::new(pipe::PipeClient::new(handle, data.clone(), engine_path(), false));
            app.manage(pipe.clone());
            pipe.start();
            let mut preview = WebviewWindowBuilder::new(app, "timeline", WebviewUrl::App("timeline.html".into()))
                .title(words::tr("BuffrX Timeline"))
                .initialization_script(words::script())
                .inner_size(1440.0, 900.0)
                // The slide preview: no frame, no shadow (an undecorated window keeps 8 white pixels around the page),
                // always above the game, out of the taskbar. Created hidden; timeline_window shows it where it belongs.
                .decorations(false)
                .shadow(false)
                .resizable(false)
                .always_on_top(true)
                .skip_taskbar(true)
                .focused(false)
                .theme(Some(tauri::Theme::Dark))
                // Transparent: the page paints a blurred copy of the screen behind it (timeline_backdrop).
                .transparent(true)
                .visible(false);
            #[cfg(unix)]
            {
                // GTK holds a window that cannot be resized to its first size, on a full screen too.
                preview = preview.resizable(true).initialization_script(&files_script(&data));
            }
            // Same dev-only door as the editor's: a probe drives this page over the DevTools protocol, and a
            // packaged BuffrX never listens for one.
            #[cfg(windows)]
            if let Ok(port) = std::env::var("BUFFRX_WEBVIEW_DEBUG_PORT") {
                if !port.is_empty() {
                    // A test strip is mostly covered: Chromium must not treat the page as hidden and throttle it.
                    let covered = if timeline_window::test_strip() {
                        ",CalculateNativeWinOcclusion --disable-backgrounding-occluded-windows --disable-renderer-backgrounding"
                    } else {
                        ""
                    };
                    preview = preview.additional_browser_args(&format!(
                        "--disable-features=msWebOOUI,msPdfOOUI,msSmartScreenProtection{covered} --remote-debugging-port={port}"
                    ));
                }
            }
            let window = preview.build()?;
            #[cfg(unix)]
            {
                let screen = window.current_monitor().ok().flatten().or_else(|| window.available_monitors().ok()?.into_iter().next());
                let room = screen.map_or(1.0, |screen| {
                    let size = screen.size().to_logical::<f64>(screen.scale_factor());
                    (size.width / 1440.0).min(size.height / 900.0)
                });
                let _ = window.set_zoom(take_text_scale().min(room).max(1.0));
                // A page that never says it is ready is shown after 3 s, so a broken one is never an invisible process.
                let window = window.clone();
                std::thread::spawn(move || {
                    std::thread::sleep(std::time::Duration::from_secs(3));
                    if !TIMELINE_SHOWN.swap(true, std::sync::atomic::Ordering::SeqCst) {
                        show_timeline(&window);
                    }
                });
            }
            #[cfg(windows)]
            if let Ok(hwnd) = window.hwnd() {
                // Three quarters of the monitor under the game, dropped onto the top of it: the frame removed, the
                // window shown, the slide, then the foreground, so typing in it reaches the preview.
                timeline_window::apply_preview_window(hwnd.0 as isize);
            }
            Ok(())
        })
        .build(tauri::generate_context!());
    match result {
        Ok(app) => app.run(|_app, _event| {}),
        Err(e) => {
            pipe::write_log(&data_root(), &format!("timeline preview could not start: {e}"));
            start_failed(
                "BuffrX",
                &words::tr("The Timeline preview did not open.\n\nFootage and recording keep working.\n\nThe details are in this file:\n{path}")
                    .replace("{path}", &data_root().join("logs").join("engine.log").display().to_string()),
            );
        }
    }
}

/// A line from the Timeline page for ui.log: how far it got when something did not appear.
#[tauri::command]
fn timeline_log(message: String) {
    pipe::write_timeline_log(&data_root(), &format!("timeline page: {}", message.chars().take(300).collect::<String>()));
}

/// Hide video: the window shrinks to the page's top `height` CSS pixels, so the game shows under the
/// strip; 0 gives the whole work area back.
#[tauri::command]
fn timeline_height(window: tauri::WebviewWindow, height: f64) {
    #[cfg(windows)]
    if let Ok(hwnd) = window.hwnd() {
        let scale = window.scale_factor().unwrap_or(1.0);
        let physical = if height > 0.0 { Some((height * scale).ceil() as i32) } else { None };
        timeline_window::set_preview_height(hwnd.0 as isize, physical);
    }
    #[cfg(not(windows))]
    let _ = (window, height);
}

/// The screen behind the preview, small, for the page to blur (Steam's overlay look). None off Windows or on failure.
#[tauri::command]
async fn timeline_backdrop() -> Option<String> {
    #[cfg(windows)]
    return timeline_window::backdrop();
    #[cfg(not(windows))]
    None
}

/// Lets a screen share see the Timeline, or hides it again. Answers whether it is visible to one now.
#[tauri::command]
fn timeline_share_screen(window: tauri::WebviewWindow, on: bool) -> bool {
    #[cfg(windows)]
    if let Ok(hwnd) = window.hwnd() {
        if timeline_window::set_shared(hwnd.0 as isize, on) {
            let _ = window.set_skip_taskbar(!on);
            return on;
        }
    }
    #[cfg(not(windows))]
    let _ = &window;
    !on
}

/// The page has its first frame ready: the window is shown now (it was created hidden so no unpainted frame ever reaches the screen).
#[tauri::command]
async fn timeline_ready(window: tauri::WebviewWindow) {
    #[cfg(windows)]
    if let Ok(hwnd) = window.hwnd() {
        timeline_window::reveal(hwnd.0 as isize);
    }
    #[cfg(unix)]
    {
        TIMELINE_SHOWN.store(true, std::sync::atomic::Ordering::SeqCst);
        show_timeline(&window);
    }
}

/// Whether the Linux Timeline window has been shown, so the 3 s fallback leaves a working page alone.
#[cfg(unix)]
static TIMELINE_SHOWN: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);

// A fullscreen window is the one thing every Linux desktop puts over a fullscreen game.
#[cfg(unix)]
fn show_timeline(window: &tauri::WebviewWindow) {
    let _ = window.set_fullscreen(true);
    let _ = window.show();
    let _ = window.set_focus();
    // Some Linux desktops hand focus back to the game while the window maps: try once more after it is up.
    let retry = window.clone();
    gtk::glib::timeout_add_once(std::time::Duration::from_millis(200), move || {
        if retry.is_visible().unwrap_or(false) {
            let _ = retry.set_focus();
        }
    });
}

/// The page's arrival has started: the window fades in (it was shown at alpha 0).
#[tauri::command]
fn timeline_fade(window: tauri::WebviewWindow) {
    #[cfg(windows)]
    if let Ok(hwnd) = window.hwnd() {
        timeline_window::fade_in(hwnd.0 as isize);
    }
    #[cfg(not(windows))]
    let _ = window;
}

/// The page is on its way out: the window fades over 90 ms while the page lets go of its work.
#[tauri::command]
fn timeline_leave(window: tauri::WebviewWindow) {
    #[cfg(windows)]
    if let Ok(hwnd) = window.hwnd() {
        timeline_window::fade_out(hwnd.0 as isize);
    }
    #[cfg(not(windows))]
    let _ = window;
}

/// Save and back to game: the window goes at once while the page finishes the save behind it.
#[tauri::command]
fn timeline_hide(window: tauri::WebviewWindow) {
    let _ = window.hide();
}

/// The Timeline preview's close button: the process ends, and its window with it.
#[tauri::command]
fn timeline_exit(app: AppHandle) {
    pipe::write_log(&data_root(), "shell: the page asked the Timeline to exit; the process ends");
    if let Some(shared) = app.try_state::<Arc<Shared>>() { media::cancel_all(&shared.exports); }
    release_timeline_lease();
    #[cfg(windows)]
    timeline_window::finish_leave();
    app.exit(0);
}

#[tauri::command]
async fn engine_request(frame: String, pipe: tauri::State<'_, Arc<pipe::PipeClient>>) -> Result<String, String> {
    pipe.send(frame).await
}

#[tauri::command]
fn get_launch(shared: tauri::State<'_, Arc<Shared>>) -> serde_json::Value {
    let launch = &shared.launch;
    let role = if launch.timeline { "timeline" } else { "editor" };
    serde_json::json!({"role": role, "view": launch.view, "files": launch.files,
        "session": launch.timeline_session})
}

#[tauri::command]
fn editor_ready(window: tauri::WebviewWindow, shared: tauri::State<'_, Arc<Shared>>) {
    if shared.launch.parent != 0 { let _ = window.show(); }
}

#[tauri::command]
fn editor_leaving(window: tauri::WebviewWindow, shared: tauri::State<'_, Arc<Shared>>) {
    #[cfg(unix)]
    let _ = (window, shared);
    #[cfg(windows)]
    if shared.launch.parent != 0 {
        extern "system" { fn PostMessageW(hwnd: isize, msg: u32, wp: usize, lp: isize) -> i32; }
        let _ = window.hide();
        unsafe { PostMessageW(shared.launch.parent, 0x8000 + 0x425, 0, 0); }
    }
}

#[tauri::command]
fn parent_drag(shared: tauri::State<'_, Arc<Shared>>) {
    #[cfg(unix)]
    let _ = shared;
    #[cfg(windows)]
    if shared.launch.parent != 0 {
        extern "system" { fn ReleaseCapture() -> i32; fn PostMessageW(hwnd: isize, msg: u32, wp: usize, lp: isize) -> i32; }
        unsafe { ReleaseCapture(); PostMessageW(shared.launch.parent, 0x00a1, 2, 0); }
    }
}

#[tauri::command]
fn parent_minimise(shared: tauri::State<'_, Arc<Shared>>) {
    #[cfg(unix)]
    let _ = shared;
    #[cfg(windows)]
    if shared.launch.parent != 0 {
        extern "system" { fn ShowWindow(hwnd: isize, command: i32) -> i32; }
        unsafe { ShowWindow(shared.launch.parent, 6); }
    }
}

/// Asks the panel to fill the work area, or to go back (kEditorExpand in ui_host.cpp).
#[tauri::command]
fn parent_expand(shared: tauri::State<'_, Arc<Shared>>) {
    #[cfg(unix)]
    let _ = shared;
    #[cfg(windows)]
    if shared.launch.parent != 0 {
        extern "system" { fn PostMessageW(hwnd: isize, msg: u32, wp: usize, lp: isize) -> i32; }
        unsafe { PostMessageW(shared.launch.parent, 0x8000 + 0x426, 0, 0); }
    }
}

#[tauri::command]
fn preview_fullscreen(window: tauri::WebviewWindow, shared: tauri::State<'_, Arc<Shared>>, on: bool) -> bool {
    #[cfg(not(windows))]
    let _ = shared;
    // Inside BuffrX's window this one is a child, and the panel gives a child its own size back at once: the panel itself
    // goes full screen (kEditorFullscreen in ui_host.cpp).
    #[cfg(windows)]
    if shared.launch.parent != 0 {
        extern "system" { fn PostMessageW(hwnd: isize, msg: u32, wp: usize, lp: isize) -> i32; }
        PREVIEW_FULLSCREEN.store(on, Ordering::SeqCst);
        unsafe { PostMessageW(shared.launch.parent, 0x8000 + 0x427, on as usize, 0); }
        return on;
    }
    if on {
        PREVIEW_FULLSCREEN.store(true, Ordering::SeqCst);
        let _ = window.set_max_size(None::<tauri::LogicalSize<f64>>);
        let _ = window.set_fullscreen(true);
    } else {
        let _ = window.set_fullscreen(false);
        if let Ok(Some(monitor)) = window.current_monitor() {
            let (_, min, max) = editor_sizes((monitor.work_area().size.width, monitor.work_area().size.height), monitor.scale_factor(), editor_text());
            let min = window_min(min);
            let _ = window.set_min_size(Some(tauri::LogicalSize::new(min.0, min.1)));
            let _ = window.set_max_size(Some(tauri::LogicalSize::new(max.0, max.1)));
        }
        if let Some(known) = EDITOR_MIN_SET.get() {
            *known.lock().unwrap_or_else(|poisoned| poisoned.into_inner()) = None;
        }
        PREVIEW_FULLSCREEN.store(false, Ordering::SeqCst);
    }
    window.is_fullscreen().unwrap_or(on)
}

#[tauri::command]
fn preview_fullscreen_state(window: tauri::WebviewWindow, shared: tauri::State<'_, Arc<Shared>>) -> bool {
    if shared.launch.parent != 0 {
        return PREVIEW_FULLSCREEN.load(Ordering::SeqCst);
    }
    window.is_fullscreen().unwrap_or(false)
}

#[tauri::command]
fn preview_proxy(
    app: AppHandle,
    input: String,
    shared: tauri::State<'_, Arc<Shared>>,
) -> Result<serde_json::Value, String> {
    media::preview_proxy(app, &shared.data_root, shared.exports.clone(), &input)
}

/// The copy that grows with the chunk the Timeline is writing now. Waits until the page can read it.
#[tauri::command]
async fn timeline_live_copy(input: String, shared: tauri::State<'_, Arc<Shared>>) -> Result<String, String> {
    let root = shared.data_root.clone();
    let exports = shared.exports.clone();
    tauri::async_runtime::spawn_blocking(move || media::timeline_live_copy(&root, &exports, &input))
        .await
        .map_err(|e| e.to_string())?
}

/// One finalized Timeline chunk's fragmented viewing copy. Runs off the UI thread: it reads the disk.
#[tauri::command]
async fn timeline_preview_proxy(
    app: AppHandle,
    input: String,
    duration_ms: f64,
    shared: tauri::State<'_, Arc<Shared>>,
) -> Result<serde_json::Value, String> {
    let root = shared.data_root.clone();
    let exports = shared.exports.clone();
    tauri::async_runtime::spawn_blocking(move || {
        media::timeline_preview_proxy(app, &root, exports, &input, duration_ms)
    })
    .await
    .map_err(|e| e.to_string())?
}

#[tauri::command]
fn get_data_root(shared: tauri::State<'_, Arc<Shared>>) -> String {
    shared.data_root.to_string_lossy().to_string()
}

#[tauri::command]
async fn media_run(args: Vec<String>, id: Option<String>, shared: tauri::State<'_, Arc<Shared>>) -> Result<String, String> {
    let root = shared.data_root.clone();
    let exports = shared.exports.clone();
    tauri::async_runtime::spawn_blocking(move || media::run(&root, &exports, args, id)).await.map_err(|e| e.to_string())?
}

/// Ends one of the page's media reads by the name it was given: the editor kills its process, so a
/// peaks walk of a clip nobody is looking at does not hold the place the clip on screen needs.
#[tauri::command]
fn media_read_cancel(id: String, shared: tauri::State<'_, Arc<Shared>>) {
    media::cancel_read(&shared.exports, &id);
}

#[tauri::command]
async fn timeline_merge(files: Vec<String>, shared: tauri::State<'_, Arc<Shared>>) -> Result<String, String> {
    let root = shared.data_root.clone();
    let exports = shared.exports.clone();
    tauri::async_runtime::spawn_blocking(move || media::merge_timeline(&root, &exports, files))
        .await.map_err(|e| e.to_string())?
}

#[tauri::command]
fn timeline_forget(path: String, shared: tauri::State<'_, Arc<Shared>>) -> bool {
    media::forget_timeline_merge(&shared.data_root, &shared.exports, &path)
}

#[tauri::command]
fn media_export(app: AppHandle, job: serde_json::Value, shared: tauri::State<'_, Arc<Shared>>) -> Result<u64, String> {
    media::start_export(app, &shared.data_root, shared.exports.clone(), job)
}

#[tauri::command]
fn unique_path(path: String, shared: tauri::State<'_, Arc<Shared>>) -> Result<String, String> {
    media::unique_path(&shared.data_root, std::path::Path::new(&path)).map(|p| p.to_string_lossy().to_string())
}

#[tauri::command]
fn media_cancel(id: u64, shared: tauri::State<'_, Arc<Shared>>) {
    media::cancel_export(&shared.exports, id);
}

/// The native multi-file picker: the OS's own open dialog, many files at once, videos first. The files
/// are added to the readable set, as a drop's are, so the page can play them at once.
#[tauri::command]
async fn pick_clips(app: AppHandle) -> Result<Vec<String>, String> {
    #[cfg(windows)]
    {
        let paths = tauri::async_runtime::spawn_blocking(open_clips_dialog)
            .await
            .map_err(|e| e.to_string())??;
        let list: Vec<PathBuf> = paths.iter().map(PathBuf::from).collect();
        media::allow_dropped(&list);
        let _ = app;
        Ok(paths)
    }
    #[cfg(unix)]
    {
        pick_files(app, words::tr("Choose files"), words::tr("Videos and pictures"), &["mp4", "mkv", "mov", "webm", "m4v", "avi", "png", "jpg", "jpeg"], true, media::import_folder(&data_root())).await
    }
}

/// One music file for the editor's soundtrack, readable the same way a picked clip is.
#[tauri::command]
async fn pick_music(app: AppHandle) -> Result<Option<String>, String> {
    #[cfg(windows)]
    {
        let paths = tauri::async_runtime::spawn_blocking(|| {
            open_dialog(&words::tr("Music"), "*.mp3;*.m4a;*.wav;*.ogg;*.flac;*.aac", &words::tr("Choose music"), env::var_os("USERPROFILE").map(|home| PathBuf::from(home).join("Music")))
        })
        .await
        .map_err(|e| e.to_string())??;
        let list: Vec<PathBuf> = paths.iter().map(PathBuf::from).collect();
        media::allow_dropped(&list);
        let _ = app;
        Ok(paths.into_iter().next())
    }
    #[cfg(unix)]
    {
        Ok(pick_files(app, words::tr("Choose music"), words::tr("Music"), &["mp3", "m4a", "wav", "ogg", "flac", "aac"], false, None).await?.into_iter().next())
    }
}

/// The desktop's own open dialog. Cancelled: no error and no files.
#[cfg(unix)]
async fn pick_files(app: AppHandle, title: String, kind: String, endings: &'static [&'static str], many: bool, folder: Option<PathBuf>) -> Result<Vec<String>, String> {
    use gtk::prelude::*;
    let (sender, answer) = tokio::sync::oneshot::channel::<Vec<PathBuf>>();
    app.run_on_main_thread(move || {
        gtk::glib::MainContext::default().spawn_local(async move {
            let owner = gtk::Window::list_toplevels().into_iter().filter_map(|w| w.downcast::<gtk::Window>().ok()).find(|w| w.is_active());
            let dialog = gtk::FileChooserNative::new(Some(&title), owner.as_ref(), gtk::FileChooserAction::Open, None, None);
            dialog.set_select_multiple(many);
            if let Some(folder) = folder {
                dialog.set_current_folder(folder);
            }
            let chosen = gtk::FileFilter::new();
            chosen.set_name(Some(&kind));
            for ending in endings {
                chosen.add_pattern(&format!("*.{ending}"));
                chosen.add_pattern(&format!("*.{}", ending.to_uppercase()));
            }
            let all = gtk::FileFilter::new();
            all.set_name(Some(&words::tr("All files")));
            all.add_pattern("*");
            dialog.add_filter(chosen);
            dialog.add_filter(all);
            let picked = dialog.run_future().await == gtk::ResponseType::Accept;
            let _ = sender.send(if picked { dialog.filenames() } else { Vec::new() });
        });
    })
    .map_err(|e| e.to_string())?;
    let files = answer.await.map_err(|_| "the file picker went away".to_string())?;
    media::allow_dropped(&files);
    Ok(files.iter().map(|path| path.to_string_lossy().into_owned()).collect())
}

/// `OPENFILENAMEW`, in the order the SDK declares it: `repr(C)` gives it the same layout.
#[cfg(windows)]
#[repr(C)]
struct OpenFileNameW {
    l_struct_size: u32,
    hwnd_owner: *mut core::ffi::c_void,
    h_instance: *mut core::ffi::c_void,
    lpstr_filter: *const u16,
    lpstr_custom_filter: *mut u16,
    n_max_cust_filter: u32,
    n_filter_index: u32,
    lpstr_file: *mut u16,
    n_max_file: u32,
    lpstr_file_title: *mut u16,
    n_max_file_title: u32,
    lpstr_initial_dir: *const u16,
    lpstr_title: *const u16,
    flags: u32,
    n_file_offset: u16,
    n_file_extension: u16,
    lpstr_def_ext: *const u16,
    l_cust_data: isize,
    lpfn_hook: *mut core::ffi::c_void,
    lp_template_name: *const u16,
    pv_reserved: *mut core::ffi::c_void,
    dw_reserved: u32,
    flags_ex: u32,
}

/// The open dialog itself, on its own thread with its own message loop, as the dialog requires.
#[cfg(windows)]
fn open_clips_dialog() -> Result<Vec<String>, String> {
    // Videos first, because that is what the editor joins; "All files" is there for a container the
    // filter forgot, and the page decides what it can read.
    open_dialog(&words::tr("Videos and pictures"), "*.mp4;*.mkv;*.mov;*.webm;*.m4v;*.avi;*.png;*.jpg;*.jpeg", &words::tr("Choose files"), media::import_folder(&data_root()))
}

#[cfg(windows)]
fn open_dialog(kind: &str, endings: &str, title: &str, folder: Option<PathBuf>) -> Result<Vec<String>, String> {
    #[link(name = "comdlg32")]
    extern "system" {
        fn GetOpenFileNameW(ofn: *mut OpenFileNameW) -> i32;
        fn CommDlgExtendedError() -> u32;
    }
    #[link(name = "user32")]
    extern "system" {
        fn GetForegroundWindow() -> isize;
    }
    const OFN_ALLOWMULTISELECT: u32 = 0x0000_0200;
    const OFN_EXPLORER: u32 = 0x0008_0000;
    const OFN_FILEMUSTEXIST: u32 = 0x0000_1000;
    const OFN_PATHMUSTEXIST: u32 = 0x0000_0800;
    const OFN_NOCHANGEDIR: u32 = 0x0000_0008;
    const OFN_HIDEREADONLY: u32 = 0x0000_0004;
    let filter: Vec<u16> = format!("{kind}\0{endings}\0{}\0*.*\0\0", words::tr("All files")).encode_utf16().collect();
    let title: Vec<u16> = format!("{title}\0").encode_utf16().collect();
    // Start in the folder the person chose for their clips (or their music folder), not wherever the last dialog left off.
    let start_dir: Option<Vec<u16>> = folder
        .filter(|dir| dir.is_dir())
        .map(|dir| dir.to_string_lossy().encode_utf16().chain(std::iter::once(0)).collect());
    // The dialog writes a folder and then one name a file, so the buffer holds many paths.
    let mut buffer = vec![0u16; 65_536];
    let mut ofn = OpenFileNameW {
        l_struct_size: std::mem::size_of::<OpenFileNameW>() as u32,
        hwnd_owner: unsafe { GetForegroundWindow() } as *mut core::ffi::c_void,
        h_instance: std::ptr::null_mut(),
        lpstr_filter: filter.as_ptr(),
        lpstr_custom_filter: std::ptr::null_mut(),
        n_max_cust_filter: 0,
        n_filter_index: 1,
        lpstr_file: buffer.as_mut_ptr(),
        n_max_file: buffer.len() as u32,
        lpstr_file_title: std::ptr::null_mut(),
        n_max_file_title: 0,
        lpstr_initial_dir: start_dir.as_ref().map_or(std::ptr::null(), |dir| dir.as_ptr()),
        lpstr_title: title.as_ptr(),
        flags: OFN_ALLOWMULTISELECT | OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR
            | OFN_HIDEREADONLY,
        n_file_offset: 0,
        n_file_extension: 0,
        lpstr_def_ext: std::ptr::null(),
        l_cust_data: 0,
        lpfn_hook: std::ptr::null_mut(),
        lp_template_name: std::ptr::null(),
        pv_reserved: std::ptr::null_mut(),
        dw_reserved: 0,
        flags_ex: 0,
    };
    let picked = unsafe { GetOpenFileNameW(&mut ofn) };
    if picked == 0 {
        let code = unsafe { CommDlgExtendedError() };
        // Cancelled: no error and no files. Anything else is the dialog failing, said out loud.
        return if code == 0 { Ok(Vec::new()) } else { Err(format!("the file picker failed ({code})")) };
    }
    // One file is its whole path; several are a folder followed by one name each.
    let mut parts: Vec<String> = Vec::new();
    let mut start = 0;
    for i in 0..buffer.len() {
        if buffer[i] != 0 {
            continue;
        }
        if i == start {
            break;
        }
        parts.push(String::from_utf16_lossy(&buffer[start..i]));
        start = i + 1;
    }
    if parts.len() <= 1 {
        return Ok(parts);
    }
    let folder = parts.remove(0);
    Ok(parts.iter().map(|name| format!("{folder}\\{name}")).collect())
}

/// Strict base64 for the screenshot editor's picture: one string, not one JSON number per byte.
fn decode_base64(text: &str) -> Result<Vec<u8>, String> {
    let mut out = Vec::with_capacity(text.len() * 3 / 4);
    let mut buffer = 0u32;
    let mut bits = 0u32;
    for byte in text.bytes() {
        let value = match byte {
            b'A'..=b'Z' => byte - b'A',
            b'a'..=b'z' => byte - b'a' + 26,
            b'0'..=b'9' => byte - b'0' + 52,
            b'+' => 62,
            b'/' => 63,
            b'=' => break,
            b'\r' | b'\n' => continue,
            _ => return Err("the image data is not valid base64".into()),
        };
        buffer = (buffer << 6) | value as u32;
        bits += 6;
        if bits >= 8 {
            bits -= 8;
            out.push((buffer >> bits) as u8);
        }
    }
    Ok(out)
}

/// Writes an edited image (PNG or JPEG) into the allowed folders only.
#[tauri::command]
fn write_image(path: String, bytes_base64: String, replace: bool, shared: tauri::State<'_, Arc<Shared>>) -> Result<String, String> {
    // A page-chosen image has no business being unbounded: the editor encodes a 4K/8K picture, but a
    // runaway payload must not allocate twice its size on the IPC thread.
    const MAX_IMAGE_BYTES: usize = 128 * 1024 * 1024;
    if bytes_base64.len() > MAX_IMAGE_BYTES * 4 / 3 + 8 {
        return Err("the image is too large to write".into());
    }
    let bytes = decode_base64(&bytes_base64)?;
    let target = std::path::Path::new(&path);
    let image = matches!(
        target.extension().and_then(|e| e.to_str()).map(|e| e.to_ascii_lowercase()).as_deref(),
        Some("png") | Some("jpg") | Some("jpeg")
    );
    if !image || !media::is_allowed(&shared.data_root, target) {
        return Err("images can only be written inside the BuffrX folders".into());
    }
    media::publish_image(target, &bytes, replace).map(|saved| saved.to_string_lossy().into_owned())
}

/// Copies an edited screenshot PNG to the system clipboard through the engine, so the image works on
/// Linux WebKitGTK (where navigator.clipboard.write rejects image/png) and survives closing the editor.
#[tauri::command]
fn copy_image(bytes_base64: String, shared: tauri::State<'_, Arc<Shared>>) -> Result<(), String> {
    const MAX_IMAGE_BYTES: usize = 64 * 1024 * 1024;
    if bytes_base64.len() > MAX_IMAGE_BYTES * 4 / 3 + 8 {
        return Err("the image is too large to copy".into());
    }
    let bytes = decode_base64(&bytes_base64)?;
    let cache = shared.data_root.join("cache");
    fs::create_dir_all(&cache).map_err(|e| format!("could not prepare clipboard cache: {e}"))?;
    let target = cache.join("clipboard.png");
    let temp = cache.join(format!("clipboard-{}.part", std::process::id()));
    fs::write(&temp, &bytes).map_err(|e| format!("could not write clipboard image: {e}"))?;
    fs::rename(&temp, &target).map_err(|e| {
        let _ = fs::remove_file(&temp);
        format!("could not stage clipboard image: {e}")
    })?;
    if !engine_once("clips.copy_image", serde_json::json!({"file": target.to_string_lossy()})) {
        return Err("the engine could not copy the image to the clipboard".into());
    }
    Ok(())
}

/// A thumbnail by name, confined to the engine's thumbnails folder.
fn resolve_thumbnail(data: &std::path::Path, name: &str) -> Option<PathBuf> {
    if name.is_empty() || name.contains('/') || name.contains('\\') || name.contains(':') || name.contains("..") {
        return None;
    }
    if std::path::Path::new(name).components().count() != 1 {
        return None;
    }
    let path = data.join("thumbnails").join(name);
    path.exists().then_some(path)
}

/// Windows 11 rounds every window's corners; BuffrX is square, and the preview's accent line has to
/// meet the window edge without a second rounded border under it. No-op before Windows 11.
#[cfg(windows)]
fn square_window_corners(hwnd: isize) {
    #[link(name = "dwmapi")]
    extern "system" {
        fn DwmSetWindowAttribute(hwnd: isize, attribute: u32, value: *const core::ffi::c_void, size: u32) -> i32;
    }
    const DWMWA_WINDOW_CORNER_PREFERENCE: u32 = 33;
    const DWMWCP_DONOTROUND: i32 = 1;
    unsafe {
        DwmSetWindowAttribute(
            hwnd,
            DWMWA_WINDOW_CORNER_PREFERENCE,
            &DWMWCP_DONOTROUND as *const _ as *const core::ffi::c_void,
            std::mem::size_of::<i32>() as u32,
        );
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn launch_args(list: &[&str]) -> Vec<String> {
        std::iter::once("buffrx-ui.exe").chain(list.iter().copied()).map(str::to_string).collect()
    }

    #[test]
    fn embedded_parent_is_not_treated_as_a_file() {
        let launch = parse_launch(&launch_args(&["--editor", "--parent", "12345", "clip.mp4"]));
        assert_eq!(launch.parent, 12345);
        assert_eq!(launch.files, vec!["clip.mp4"]);
    }

    #[test]
    fn the_language_file_is_not_treated_as_a_file_to_open() {
        let launch = parse_launch(&launch_args(&["--editor", "clip.mp4", "--language", "C:\\words\\de.json", "other.mp4"]));
        assert_eq!(launch.language, "C:\\words\\de.json");
        assert_eq!(launch.files, vec!["clip.mp4", "other.mp4"]);
        assert_eq!(parse_launch(&launch_args(&["--timeline", "--language", "de.json"])).timeline_session, "");
    }

    #[test]
    fn parse_launch_reads_a_timeline_session() {
        let launch = parse_launch(&launch_args(&["--timeline", "abc"]));
        assert!(launch.timeline, "a --timeline launch is the Timeline preview");
        assert_eq!(launch.timeline_session, "abc");
        assert!(!launch.editor, "it is not the editor");
    }

    #[test]
    fn a_timeline_launch_without_a_session_opens_the_empty_state() {
        let launch = parse_launch(&launch_args(&["--timeline"]));
        assert!(launch.timeline, "the preview still starts");
        assert!(launch.timeline_session.is_empty(), "and has no session to show");
    }

    #[test]
    fn the_editor_opens_inside_the_monitor_it_is_on() {
        // A big desktop at 100%: its own size, and its own minimum and maximum.
        assert_eq!(editor_sizes((2560, 1400), 1.0, 1.0), (EDITOR_SIZE, EDITOR_MIN, EDITOR_MAX));
        // 1080p at 100%: the work area is 1920x1040, shorter than the editor's own height, so every height is clamped.
        assert_eq!(editor_sizes((1920, 1040), 1.0, 1.0), ((1555.2, 1040.0), (1270.08, 816.48), (1920.0, 1040.0)));
        // 1080p at 200%: the work area is 960x520 logical; the minimum is clamped too, or
        // the window could not shrink back inside the screen.
        assert_eq!(editor_sizes((1920, 1040), 2.0, 1.0), ((960.0, 520.0), (960.0, 520.0), (960.0, 520.0)));
        // 4K at 100% is 3840x2080: the editor's own size.
        assert_eq!(editor_sizes((3840, 2080), 1.0, 1.0), (EDITOR_SIZE, EDITOR_MIN, EDITOR_MAX));
        // A 4K screen with text at 200%: twice the size, inside the screen. Smaller text never makes the maximum smaller.
        assert_eq!(editor_sizes((3840, 2160), 1.0, 2.0).2, (3840.0, 2160.0));
        assert_eq!(editor_sizes((5120, 2880), 1.0, 2.0).2, (EDITOR_MAX.0 * 2.0, EDITOR_MAX.1 * 2.0));
        assert_eq!(editor_sizes((3840, 2160), 1.0, 0.8).2, EDITOR_MAX);
        // The page's scale: the desktop's text size where there is room for it, and never a control cut off where there is not.
        let zoom = |text, window| page_zoom(text, window, (1400.0, 880.0), EDITOR_MIN);
        assert_eq!(zoom(1.0, (1728.0, 1080.0)), 1.0);
        assert!((zoom(1.64, (1728.0, 1080.0)) - 1080.0 / 880.0).abs() < 1e-9);
        assert_eq!(zoom(1.64, (1300.0, 820.0)), 1.0);
        assert!((zoom(1.64, (941.0, 1133.0)) - 941.0 / 1270.08).abs() < 1e-9);
        // A small screen: the editor fits it exactly instead of hanging past its edges.
        assert_eq!(editor_sizes((1024, 560), 1.0, 1.0), ((1024.0, 560.0), (1024.0, 560.0), (1024.0, 560.0)));
    }

    #[test]
    fn a_scale_factor_of_zero_does_not_divide_by_it() {
        assert_eq!(editor_sizes((1920, 1040), 0.0, 1.0), editor_sizes((1920, 1040), 1.0, 1.0));
        assert_eq!(editor_sizes((1920, 1040), f64::NAN, 1.0), editor_sizes((1920, 1040), 1.0, 1.0));
    }

    #[test]
    fn dmabuf_renderer_is_off_on_nvidia_and_x11_but_kept_on_intel_wayland() {
        assert!(needs_dmabuf_off(true, Some("wayland"), Some("wayland-1"), Some(":0")));
        assert!(needs_dmabuf_off(false, Some("x11"), None, Some(":0")));
        assert!(needs_dmabuf_off(false, None, None, Some(":7")));
        assert!(!needs_dmabuf_off(false, Some("wayland"), Some("wayland-1"), Some(":0")));
        assert!(nvidia_offload_env(Some("1"), None, None));
        assert!(nvidia_offload_env(None, Some("nvidia"), None));
        assert!(nvidia_offload_env(None, None, Some("nvidia-drm")));
        assert!(!nvidia_offload_env(Some("0"), Some("mesa"), None));
    }
}
