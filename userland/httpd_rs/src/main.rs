// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
use std::sync::atomic::{AtomicUsize, Ordering};

use zap_rs::fs::{AsyncOpen, File};
use zap_rs::net::{TcpListener, TcpStream};

const LISTEN_ADDR: &str = "0.0.0.0:7002";
const BUF_SIZE: usize = 4096;
const O_RDONLY: i32 = 2; // include/fcntl.h's O_READ

const builtin_404: &str = "404 - File not found";

async fn read_request_head(stream: &TcpStream, id: u64) -> std::io::Result<Vec<u8>> {
    let mut data = Vec::new();
    let mut buf = [0u8; BUF_SIZE];
    loop {
        if data.windows(4).any(|w| w == b"\r\n\r\n") {
            return Ok(data);
        }
        let n = stream.read(&mut buf).await?;
        if n == 0 {
            return Ok(data); // peer closed before finishing the headers
        }
        data.extend_from_slice(&buf[..n]);
    }
}

async fn send_file(stream: &TcpStream, file: &File) -> std::io::Result<()> {
    let mut buf = vec![0u8; zap_rs::fsproto::FS_DATA_MAX];
    let mut offset = 0u64;
    loop {
        let n = file.read(&mut buf, offset).await?;
        if n == 0 {
            break; // EOF
        }
        offset += n as u64;

        if stream.write_all(&buf[..n]).await.is_err() {
            break;
        }
    }
    Ok(())
}

async fn send_header(stream: &TcpStream, code: u32, length: u64) -> std::io::Result<()> {
    stream
        .write_all(
            format!(
                "HTTP/1.1 {code}\r\n\
                 Content-Length: {length}\r\n\
                 Keep-Alive: timeout=5, max=1000\r\n\
                 \r\n"
            )
            .as_bytes(),
        )
        .await
}

async fn open_file(path: &str) -> std::io::Result<File> {
    AsyncOpen::new(path, O_RDONLY)?.await
}

/// As httpd does: the directory's index.html if it has one, else an HTML list of its entries.
async fn send_directory(stream: &TcpStream, path: &str, dir: &File) {
    let base = path.trim_end_matches('/');
    if let Ok(index) = open_file(&format!("{base}/index.html")).await {
        let length = match index.stat().await {
            Ok(metadata) => metadata.len(),
            Err(e) => {
                println!("httpd_rs: stat({base}/index.html) failed: {e}");
                0
            }
        };
        let _ = send_header(stream, 200, length).await;
        let _ = send_file(stream, &index).await;
        return;
    }

    let mut body = format!("<!DOCTYPE html><html>List of {path}");
    let mut cookie = 0;
    loop {
        match dir.read_dir(cookie).await {
            Ok(Some((names, next))) => {
                for name in names {
                    body.push_str(&format!("<br><a href=\"{base}/{name}\">{name}</a>"));
                }
                cookie = next;
            }
            Ok(None) => break,
            Err(e) => {
                println!("httpd_rs: listing {path} failed: {e}");
                let _ = send_header(stream, 500, 0).await;
                return;
            }
        }
    }
    body.push_str("</html>");
    let _ = send_header(stream, 200, body.len() as u64).await;
    let _ = stream.write_all(body.as_bytes()).await;
}

async fn handle_request(stream: &TcpStream, head: Vec<u8>) {
    let request_line = head.split(|&b| b == b'\n').next().unwrap_or(&[]);
    let mut parts = request_line
        .split(|&b| b == b' ' || b == b'\r')
        .filter(|p| !p.is_empty());
    let path = parts.nth(1).unwrap_or(&[]);
    let path = path.split(|&b| b == b'?').next().unwrap_or(&[]);

    let path = String::from_utf8_lossy(path).into_owned();
    match open_file(&path).await {
        Ok(file) => {
            let length = match file.stat().await {
                Ok(metadata) if metadata.is_dir() => {
                    send_directory(&stream, &path, &file).await;
                    return;
                }
                Ok(metadata) => metadata.len(),
                Err(e) => {
                    println!("httpd_rs: stat({path}) failed: {e}");
                    0
                }
            };
            let _ = send_header(&stream, 200, length).await;
            let _ = send_file(&stream, &file).await;
        }
        Err(_) => {
            let _ = send_header(&stream, 404, builtin_404.len() as u64).await;
            let _ = stream.write_all(builtin_404.as_bytes()).await;
        }
    }
}

async fn handle_connection(stream: TcpStream, id: u64) {
    // Keep-alive. An empty head is the peer closing between requests and must end the loop:
    // a closed stream reads 0 at once, so looping on it spins.
    loop {
        let head = match read_request_head(&stream, id).await {
            Ok(head) => head,
            Err(e) => {
                return;
            }
        };
        if head.is_empty() {
            return;
        }
        handle_request(&stream, head).await;
    }
}

// Past the cap a connection is rejected, not queued: each holds several ~32KB reply buffers,
// and unbounded concurrency exhausts memory.
const MAX_CONNECTIONS: usize = 48;
static ACTIVE_CONNECTIONS: AtomicUsize = AtomicUsize::new(0);

async fn handle_connection_tracked(stream: TcpStream, id: u64) {
    handle_connection(stream, id).await;
    let left = ACTIVE_CONNECTIONS.fetch_sub(1, Ordering::Relaxed) - 1;
}

#[zap_rs::main]
async fn main() {
    let listener = match TcpListener::bind(LISTEN_ADDR).await {
        Ok(listener) => listener,
        Err(e) => {
            println!("httpd_rs: bind({LISTEN_ADDR}) failed: {e}");
            return;
        }
    };
    println!("httpd_rs listening on {LISTEN_ADDR}");

    let mut next_id = 0u64;
    loop {
        match listener.accept().await {
            Ok((stream, peer)) => {
                let prior = ACTIVE_CONNECTIONS.fetch_add(1, Ordering::Relaxed);
                if prior >= MAX_CONNECTIONS {
                    ACTIVE_CONNECTIONS.fetch_sub(1, Ordering::Relaxed);
                    println!("httpd_rs: rejecting connection from {peer} - at capacity ({MAX_CONNECTIONS})");
                    continue; // dropping `stream` closes it
                }
                next_id += 1;
                zap_rs::spawn(handle_connection_tracked(stream, next_id));
            }
            Err(e) => println!("httpd_rs: accept error: {e}"),
        }
    }
}
