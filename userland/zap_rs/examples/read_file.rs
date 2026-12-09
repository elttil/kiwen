// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// Reads /bin/minibox with AsyncOpen/AsyncRead and writes a summary to fd 1 with AsyncWrite.

async fn read_whole_file(path: &str) -> std::io::Result<Vec<u8>> {
    const O_RDONLY: i32 = 2; // include/fcntl.h's O_READ
    let file = zap_rs::fs::AsyncOpen::new(path, O_RDONLY)?.await?;

    let mut contents = Vec::new();
    let mut offset = 0u64;
    let mut buf = vec![0u8; zap_rs::fsproto::FS_DATA_MAX];
    loop {
        let n = file.read(&mut buf, offset).await?;
        if n == 0 {
            break; // EOF
        }
        offset += n as u64;
        contents.extend_from_slice(&buf[..n]);
    }
    Ok(contents)
}

#[zap_rs::main]
async fn main() {
    let path = "/bin/minibox";
    match read_whole_file(path).await {
        Ok(contents) => {
            let summary = format!("read {} bytes from {path} asynchronously\n", contents.len());
            let write_result = zap_rs::fs::AsyncWrite::new(1, summary.as_bytes(), zap_rs::fsproto::FS_OFFSET_CURSOR).await;
            if let Err(e) = write_result {
                println!("async write of the summary failed: {e}");
            }
        }
        Err(e) => println!("read_whole_file({path}) failed: {e}"),
    }
}
