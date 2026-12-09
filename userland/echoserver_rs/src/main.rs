// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// Port 7001, so it runs beside the C userland/echoserver on 7000.

use zap_rs::net::{TcpListener, TcpStream};

const LISTEN_ADDR: &str = "0.0.0.0:7001";
const BUF_SIZE: usize = 4096;

async fn handle_connection(stream: TcpStream) {
    let mut buf = [0u8; BUF_SIZE];
    loop {
        match stream.read(&mut buf).await {
            Ok(0) => break, // EOF
            Ok(n) => {
                if stream.write_all(&buf[..n]).await.is_err() {
                    break;
                }
            }
            Err(_) => break,
        }
    }
}

#[zap_rs::main]
async fn main() {
    let listener = match TcpListener::bind(LISTEN_ADDR).await {
        Ok(listener) => listener,
        Err(e) => {
            println!("echoserver_rs: bind({LISTEN_ADDR}) failed: {e}");
            return;
        }
    };
    println!("echoserver_rs listening on {LISTEN_ADDR}");

    loop {
        match listener.accept().await {
            Ok((stream, peer)) => {
                println!("echoserver_rs: accepted connection from {peer}");
                zap_rs::spawn(handle_connection(stream));
            }
            Err(e) => println!("echoserver_rs: accept error: {e}"),
        }
    }
}
