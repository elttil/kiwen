// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#[zap_rs::main]
async fn main() {
    zap_rs::Readable::new(0).await;
    println!("fd 0 became readable");
}
