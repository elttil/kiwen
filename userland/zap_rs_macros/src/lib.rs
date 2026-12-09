// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
//! `#[zap_rs::main]` or `#[zap_rs::main(workers = 2)]`: wraps `async fn main() { ... }` in a
//! `fn main()` that starts the runtime.
//! Raw `proc_macro` with no crates.io dependency, so only that exact shape is accepted.

use proc_macro::{TokenStream, TokenTree};

#[proc_macro_attribute]
pub fn main(attr: TokenStream, item: TokenStream) -> TokenStream {
    let workers = match attr.into_iter().collect::<Vec<TokenTree>>().as_slice() {
        [] => "::zap_rs::executor::default_workers()".to_string(),
        [TokenTree::Ident(name), TokenTree::Punct(eq), TokenTree::Literal(n)]
            if name.to_string() == "workers" && eq.as_char() == '=' =>
        {
            n.to_string()
        }
        _ => panic!("#[zap_rs::main] takes nothing or `workers = <n>`"),
    };

    let tokens: Vec<TokenTree> = item.into_iter().collect();

    let body = match tokens.last() {
        Some(TokenTree::Group(group)) => group.stream(),
        _ => panic!(
            "#[zap_rs::main] only supports `async fn main() {{ ... }}` - \
             no arguments, no return type"
        ),
    };

    let generated = format!(
        "fn main() {{ \
            ::zap_rs::reactor::init(64).expect(\"zap_rs runtime init failed\"); \
            let (__zap_rs_executor, _) = ::zap_rs::Executor::new({workers}) \
                .expect(\"zap_rs runtime start failed\"); \
            __zap_rs_executor.block_on(async move {{ {body} }}); \
        }}",
        body = body,
    );

    generated.parse().expect("#[zap_rs::main] generated unparseable code - this is a bug in zap_rs_macros")
}
