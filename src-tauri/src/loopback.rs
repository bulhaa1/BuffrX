//! WebKitGTK plays video from http and blob addresses only, never from an app's own scheme (tried on 2.54, 2026-12-27). So on
//! Linux the page gets its files from this server: 127.0.0.1 only, a port the system picks, a secret in the address that is new
//! with every start, and gone with the window's process. Which files it may read is media.rs's decision, as for the scheme.

use crate::media;
use std::io::{Read, Seek, SeekFrom, Write};
use std::net::{TcpListener, TcpStream};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::Arc;
use std::time::Duration;

// A clip of sixteen audio tracks holds a connection each, beside the picture, the waveform and the thumbnails.
const MAX_CONNECTIONS: usize = 128;
const MAX_HEAD: usize = 16 * 1024;

/// Starts the server and returns the address the page puts a file's encoded path behind.
pub fn start(data_root: PathBuf) -> std::io::Result<String> {
    let mut secret = [0u8; 16];
    std::fs::File::open("/dev/urandom")?.read_exact(&mut secret)?;
    let secret: String = secret.iter().map(|byte| format!("{byte:02x}")).collect();
    let listener = TcpListener::bind(("127.0.0.1", 0))?;
    let base = format!("http://127.0.0.1:{}/{secret}/", listener.local_addr()?.port());
    let open = Arc::new(AtomicUsize::new(0));
    std::thread::Builder::new().name("page files".into()).spawn(move || {
        for stream in listener.incoming() {
            let Ok(stream) = stream else {
                std::thread::sleep(Duration::from_millis(100)); // out of file handles: not a reason to spin
                continue;
            };
            if open.fetch_add(1, Ordering::Relaxed) >= MAX_CONNECTIONS {
                open.fetch_sub(1, Ordering::Relaxed);
                continue;
            }
            let (root, secret, count) = (data_root.clone(), secret.clone(), open.clone());
            let started = std::thread::Builder::new().name("page file".into()).spawn(move || {
                let _ = answer_all(&root, &secret, stream);
                count.fetch_sub(1, Ordering::Relaxed);
            });
            if started.is_err() {
                open.fetch_sub(1, Ordering::Relaxed);
            }
        }
    })?;
    Ok(base)
}

fn answer_all(root: &Path, secret: &str, mut stream: TcpStream) -> std::io::Result<()> {
    // A paused video leaves its answer half read for as long as the person likes: only a silent request is given up on.
    stream.set_read_timeout(Some(Duration::from_secs(60)))?;
    let mut waiting = Vec::new();
    while let Some(head) = read_head(&mut stream, &mut waiting)? {
        answer(root, secret, &head, &mut stream)?;
    }
    Ok(())
}

/// One request's head. `waiting` keeps what came after it.
fn read_head(stream: &mut TcpStream, waiting: &mut Vec<u8>) -> std::io::Result<Option<String>> {
    loop {
        if let Some(end) = waiting.windows(4).position(|four| four == b"\r\n\r\n") {
            let rest = waiting.split_off(end + 4);
            let head = std::mem::replace(waiting, rest);
            return Ok(Some(String::from_utf8_lossy(&head).into_owned()));
        }
        if waiting.len() > MAX_HEAD {
            return Ok(None);
        }
        let mut part = [0u8; 4096];
        match stream.read(&mut part)? {
            0 => return Ok(None),
            count => waiting.extend_from_slice(&part[..count]),
        }
    }
}

fn answer(root: &Path, secret: &str, head: &str, out: &mut impl Write) -> std::io::Result<()> {
    let mut lines = head.split("\r\n");
    let mut first = lines.next().unwrap_or("").split(' ');
    let (method, target) = (first.next().unwrap_or(""), first.next().unwrap_or(""));
    let range = lines
        .filter_map(|line| line.split_once(':'))
        .find(|(name, _)| name.eq_ignore_ascii_case("range"))
        .map(|(_, value)| value.trim().to_string());
    let Some(named) = target.strip_prefix('/').and_then(|rest| rest.strip_prefix(secret)).and_then(|rest| rest.strip_prefix('/')) else {
        return refuse(out, 404);
    };
    if method != "GET" && method != "HEAD" {
        return refuse(out, 405);
    }
    // The Timeline's reader asks for pieces of a growing file by query: the scheme's own answer, as it is.
    if named.contains('?') {
        let Ok(request) = tauri::http::Request::builder().uri(format!("/{named}")).body(Vec::new()) else { return refuse(out, 400) };
        let answer = media::serve(root, &request);
        write!(out, "HTTP/1.1 {} \r\n", answer.status().as_u16())?;
        for (name, value) in answer.headers().iter().filter(|(name, _)| *name != "content-length") {
            write!(out, "{name}: {}\r\n", value.to_str().unwrap_or(""))?;
        }
        write!(out, "Content-Length: {}\r\n\r\n", answer.body().len())?;
        if method == "HEAD" {
            return Ok(());
        }
        return out.write_all(answer.body());
    }
    let (mut file, path) = match media::open_for_page(root, named) {
        Ok(opened) => opened,
        Err(status) => return refuse(out, status),
    };
    let size = file.metadata()?.len();
    let (start, end, partial) = match range.as_deref().and_then(|value| media::wanted_range(value, size)) {
        Some((start, _)) if start >= size => {
            return write!(out, "HTTP/1.1 416 \r\nContent-Range: bytes */{size}\r\nAccess-Control-Allow-Origin: *\r\nContent-Length: 0\r\n\r\n");
        }
        Some((start, end)) => (start, end.max(start).min(size - 1), true),
        None => (0, size.saturating_sub(1), false),
    };
    let length = if size == 0 { 0 } else { end - start + 1 };
    write!(out, "HTTP/1.1 {} \r\nContent-Type: {}\r\nAccept-Ranges: bytes\r\nCache-Control: no-store\r\nAccess-Control-Allow-Origin: *\r\n\
                 Access-Control-Expose-Headers: Content-Range, Content-Length\r\nContent-Length: {length}\r\n",
           if partial { 206 } else { 200 }, media::content_type(&path))?;
    if partial {
        write!(out, "Content-Range: bytes {start}-{end}/{size}\r\n")?;
    }
    out.write_all(b"\r\n")?;
    if method == "HEAD" {
        return Ok(());
    }
    // As much as was asked for, a little at a time: the player reads ahead as far as it wants and leaves the rest waiting.
    file.seek(SeekFrom::Start(start))?;
    let sent = std::io::copy(&mut file.take(length), out)?;
    if sent < length { Err(std::io::ErrorKind::UnexpectedEof.into()) } else { Ok(()) }
}

fn refuse(out: &mut impl Write, status: u16) -> std::io::Result<()> {
    write!(out, "HTTP/1.1 {status} \r\nAccess-Control-Allow-Origin: *\r\nContent-Length: 0\r\n\r\n")
}

#[cfg(test)]
mod tests {
    use super::*;

    fn ask_with(base: &str, method: &str, path: &str, more: &str) -> (String, Vec<u8>) {
        let address = base.trim_start_matches("http://").split('/').next().unwrap();
        let mut stream = TcpStream::connect(address).unwrap();
        write!(stream, "{method} {path} HTTP/1.1\r\nHost: x\r\n{more}\r\n").unwrap();
        stream.shutdown(std::net::Shutdown::Write).unwrap();
        let mut all = Vec::new();
        stream.read_to_end(&mut all).unwrap();
        let cut = all.windows(4).position(|four| four == b"\r\n\r\n").unwrap() + 4;
        let body = all.split_off(cut);
        (String::from_utf8(all).unwrap(), body)
    }

    fn ask(base: &str, path: &str, more: &str) -> (String, Vec<u8>) {
        ask_with(base, "GET", path, more)
    }

    #[test]
    fn it_gives_the_pages_files_and_nothing_else() {
        let root = std::env::temp_dir().join(format!("buffrx-loopback-{}", std::process::id()));
        std::fs::create_dir_all(root.join("clips")).unwrap();
        let clip = root.join("clips/a clip.mp4");
        std::fs::write(&clip, (0..=255u8).collect::<Vec<_>>()).unwrap();
        std::fs::write(root.join("config.json"), format!("{{\"clips_dir\":\"{}\"}}", root.join("clips").display())).unwrap();
        let base = start(root.clone()).unwrap();
        let secret = format!("/{}", base.splitn(4, '/').nth(3).unwrap());
        let named = format!("{secret}{}", clip.display().to_string().replace('/', "%2F").replace(' ', "%20"));

        let (head, body) = ask(&base, &named, "");
        assert!(head.starts_with("HTTP/1.1 200") && body.len() == 256, "{head}");
        let (head, body) = ask(&base, &named, "Range: bytes=10-19\r\n");
        assert!(head.starts_with("HTTP/1.1 206") && head.contains("bytes 10-19/256"), "{head}");
        assert_eq!(body, (10..20u8).collect::<Vec<_>>());
        assert_eq!(ask(&base, &named, "range: bytes=250-\r\n").1.len(), 6);
        assert!(ask(&base, &named, "Range: bytes=256-\r\n").0.starts_with("HTTP/1.1 416"));
        let (head, body) = ask(&base, &named, "Range: bytes=bogus\r\n");
        assert!(head.starts_with("HTTP/1.1 200") && !head.contains("Content-Range:") && body.len() == 256, "{head}");
        assert_eq!(ask(&base, &format!("{named}?piece=200"), "").1.len(), 56);
        // A HEAD request keeps the headers, Content-Length included, and sends no body in either branch.
        let (head, body) = ask_with(&base, "HEAD", &format!("{named}?piece=200"), "");
        assert!(head.starts_with("HTTP/1.1 206") && head.contains("Content-Length: 56"), "{head}");
        assert!(body.is_empty(), "a HEAD reply has no body: {body:?}");
        let (head, body) = ask_with(&base, "HEAD", &named, "");
        assert!(head.starts_with("HTTP/1.1 200") && head.contains("Content-Length: 256"), "{head}");
        assert!(body.is_empty(), "a HEAD reply has no body: {body:?}");
        assert!(ask(&base, &format!("{secret}%2Fetc%2Fpasswd"), "").0.starts_with("HTTP/1.1 403"));
        assert!(ask(&base, &named.replacen(&secret, "/0123456789abcdef0123456789abcdef/", 1), "").0.starts_with("HTTP/1.1 404"));
        assert!(ask(&base, "/", "").0.starts_with("HTTP/1.1 404"));
        let _ = std::fs::remove_dir_all(&root);
    }
}
