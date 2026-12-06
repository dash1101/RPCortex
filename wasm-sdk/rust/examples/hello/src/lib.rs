//! hello-rs: the Rust twin of wasm-sdk/c/examples/hello.c.
//!
//!   wasm-sdk/rust/build.sh wasm-sdk/rust/examples/hello
//!   rpc install hello-rs.wasm
//!   hello-rs one two
#![no_std]

use core::fmt::Write;
use rpc::Out;

rpc::app!("hello-rs", "1.0", "say hello from Rust");

#[no_mangle]
pub extern "C" fn rpc_main() -> i32 {
    let mut b = [0u8; 32];
    let _ = writeln!(Out, "Hello from Rust on {}.", rpc::board(&mut b));
    for i in 1..rpc::arg_count() {
        let mut a = [0u8; 64];
        if let Some(s) = rpc::arg(i, &mut a) {
            let _ = writeln!(Out, "  arg {}: {}", i, s);
        }
    }
    0
}
