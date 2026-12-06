//! Writing a WebAssembly app for RPCortex in Rust.
//!
//! The same "rpc" import module as `wasm-sdk/c/rpc.h`, with safe wrappers. No
//! allocator and no standard library: an app on a Pico has a few tens of
//! kilobytes for its module, memory and stack together, and `alloc` would grow
//! memory 64 KB at a time. Formatting works without it, through
//! [`core::fmt::Write`] on [`Out`]:
//!
//! ```ignore
//! #![no_std]
//! #![no_main]
//! use core::fmt::Write;
//!
//! rpc::app!("hello", "1.0", "say hello from Rust");
//!
//! #[no_mangle]
//! pub extern "C" fn rpc_main() -> i32 {
//!     let _ = writeln!(rpc::Out, "hello, {} arguments", rpc::arg_count());
//!     0
//! }
//! ```
//!
//! PACKAGES.md ("WebAssembly apps") describes every call; this crate follows it
//! name for name. API version 1.0.
#![no_std]

pub mod sys {
    //! The imports as the OS defines them: pointers and lengths.
    #[link(wasm_import_module = "rpc")]
    extern "C" {
        pub fn api_version() -> i32;
        pub fn write(buf: *const u8, len: i32) -> i32;
        pub fn read_line(buf: *mut u8, cap: i32) -> i32;
        pub fn log(level: i32, text: *const u8, len: i32) -> i32;
        pub fn arg_count() -> i32;
        pub fn arg(i: i32, buf: *mut u8, cap: i32) -> i32;
        pub fn millis() -> u32;
        pub fn micros() -> u32;
        pub fn sleep_ms(ms: u32) -> i32;
        pub fn should_stop() -> i32;
        pub fn r#yield();
        pub fn exit(code: i32) -> !;
        pub fn time(out: *mut i32) -> i32;
        pub fn random() -> u32;
        pub fn board(buf: *mut u8, cap: i32) -> i32;
        pub fn file_read(path: *const u8, plen: i32, offset: u32, buf: *mut u8, cap: i32) -> i32;
        pub fn file_write(path: *const u8, plen: i32, buf: *const u8, len: i32) -> i32;
        pub fn file_append(path: *const u8, plen: i32, buf: *const u8, len: i32) -> i32;
        pub fn file_size(path: *const u8, plen: i32) -> i32;
        pub fn file_remove(path: *const u8, plen: i32) -> i32;
        pub fn file_rename(from: *const u8, flen: i32, to: *const u8, tlen: i32) -> i32;
        pub fn mkdir(path: *const u8, plen: i32) -> i32;
        pub fn dir_count(path: *const u8, plen: i32) -> i32;
        pub fn dir_entry(path: *const u8, plen: i32, index: i32, name: *mut u8, cap: i32,
                         info: *mut u32) -> i32;
        pub fn tui_begin() -> i32;
        pub fn tui_end();
        pub fn tui_size() -> i32;
        pub fn tui_clear();
        pub fn tui_text(x: i32, y: i32, s: *const u8, len: i32, attr: i32, fg: i32);
        pub fn tui_box(x: i32, y: i32, w: i32, h: i32, title: *const u8, tlen: i32, attr: i32, fg: i32);
        pub fn tui_fill(x: i32, y: i32, w: i32, h: i32, ch: i32, attr: i32, fg: i32);
        pub fn tui_present();
        pub fn tui_poll(ev: *mut u8) -> i32;
        pub fn tui_refresh() -> i32;
        pub fn http_get(url: *const u8, ulen: i32, buf: *mut u8, cap: i32) -> i32;
        pub fn reg_get(key: *const u8, klen: i32, buf: *mut u8, cap: i32) -> i32;
        pub fn reg_set(key: *const u8, klen: i32, val: *const u8, vlen: i32) -> i32;
        pub fn gpio_usable(pin: i32) -> i32;
        pub fn gpio_init(pin: i32, dir: i32) -> i32;
        pub fn gpio_pull(pin: i32, mode: i32) -> i32;
        pub fn gpio_put(pin: i32, value: i32) -> i32;
        pub fn gpio_get(pin: i32) -> i32;
    }
}

/// Names the app, for `pkg install` and `pkg list`: its command name (lower
/// case, up to 19 characters), its version (up to 11) and a one-line help (up
/// to 47). It becomes the module's "rpc_app" custom section.
#[macro_export]
macro_rules! app {
    ($name:expr, $version:expr, $help:expr) => {
        #[link_section = "rpc_app"]
        #[used]
        static RPC_APP_INFO: [u8; $crate::app_info_len($name, $version, $help)] =
            $crate::app_info($name, $version, $help);
    };
}

#[doc(hidden)]
pub const fn app_info_len(name: &str, version: &str, help: &str) -> usize {
    1 + name.len() + 1 + version.len() + 1 + help.len() + 1
}

#[doc(hidden)]
pub const fn app_info<const N: usize>(name: &str, version: &str, help: &str) -> [u8; N] {
    let mut out = [0u8; N];
    out[0] = 1; // the format
    let mut at = 1;
    let parts = [name.as_bytes(), version.as_bytes(), help.as_bytes()];
    let mut p = 0;
    while p < 3 {
        let s = parts[p];
        let mut i = 0;
        while i < s.len() {
            out[at] = s[i];
            at += 1;
            i += 1;
        }
        at += 1; // the NUL
        p += 1;
    }
    out
}

/// The console, for `write!`/`writeln!`.
pub struct Out;

impl core::fmt::Write for Out {
    fn write_str(&mut self, s: &str) -> core::fmt::Result {
        print(s);
        Ok(())
    }
}

pub fn print(s: &str) {
    unsafe { sys::write(s.as_ptr(), s.len() as i32) };
}

/// A line typed at the console, without its newline, or `None` on Ctrl+C.
pub fn read_line(buf: &mut [u8]) -> Option<&str> {
    let n = unsafe { sys::read_line(buf.as_mut_ptr(), buf.len() as i32) };
    if n < 0 {
        return None;
    }
    let n = (n as usize).min(buf.len());
    core::str::from_utf8(&buf[..n]).ok()
}

pub fn log(level: i32, text: &str) {
    unsafe { sys::log(level, text.as_ptr(), text.len() as i32) };
}

pub fn arg_count() -> usize {
    unsafe { sys::arg_count() as usize }
}

/// Argument `i` (0 is the command's name), copied into `buf`.
pub fn arg(i: usize, buf: &mut [u8]) -> Option<&str> {
    let n = unsafe { sys::arg(i as i32, buf.as_mut_ptr(), buf.len() as i32) };
    if n < 0 {
        return None;
    }
    let n = (n as usize).min(buf.len());
    core::str::from_utf8(&buf[..n]).ok()
}

pub fn millis() -> u32 { unsafe { sys::millis() } }
pub fn micros() -> u32 { unsafe { sys::micros() } }
/// True when the sleep was cut short because the app was asked to stop.
pub fn sleep_ms(ms: u32) -> bool { unsafe { sys::sleep_ms(ms) != 0 } }
pub fn should_stop() -> bool { unsafe { sys::should_stop() != 0 } }
pub fn yield_now() { unsafe { sys::r#yield() } }
pub fn exit(code: i32) -> ! { unsafe { sys::exit(code) } }
pub fn random() -> u32 { unsafe { sys::random() } }
pub fn api_version() -> (u16, u16) {
    let v = unsafe { sys::api_version() } as u32;
    ((v >> 16) as u16, v as u16)
}

pub fn board(buf: &mut [u8]) -> &str {
    let n = unsafe { sys::board(buf.as_mut_ptr(), buf.len() as i32) };
    let n = (n.max(0) as usize).min(buf.len());
    core::str::from_utf8(&buf[..n]).unwrap_or("")
}

/// Wall-clock time: (year, month, day, hour, minute, second, weekday) and
/// whether the clock has been set.
pub fn time() -> ([i32; 7], bool) {
    let mut t = [0i32; 7];
    let set = unsafe { sys::time(t.as_mut_ptr()) } != 0;
    (t, set)
}

pub mod file {
    //! Files, by absolute path, with the rights of whoever runs the app.
    use super::sys;

    /// Up to `buf.len()` bytes from `offset`; the count, or `None`.
    pub fn read(path: &str, offset: u32, buf: &mut [u8]) -> Option<usize> {
        let n = unsafe {
            sys::file_read(path.as_ptr(), path.len() as i32, offset, buf.as_mut_ptr(), buf.len() as i32)
        };
        if n < 0 { None } else { Some(n as usize) }
    }
    pub fn write(path: &str, data: &[u8]) -> bool {
        unsafe { sys::file_write(path.as_ptr(), path.len() as i32, data.as_ptr(), data.len() as i32) == 0 }
    }
    pub fn append(path: &str, data: &[u8]) -> bool {
        unsafe { sys::file_append(path.as_ptr(), path.len() as i32, data.as_ptr(), data.len() as i32) == 0 }
    }
    pub fn size(path: &str) -> Option<u32> {
        let n = unsafe { sys::file_size(path.as_ptr(), path.len() as i32) };
        if n < 0 { None } else { Some(n as u32) }
    }
    pub fn remove(path: &str) -> bool {
        unsafe { sys::file_remove(path.as_ptr(), path.len() as i32) == 0 }
    }
}

pub mod tui {
    //! The full-screen terminal: the same grid native packages draw on.
    use super::sys;

    pub const NORMAL: i32 = 0;
    pub const BOLD: i32 = 1;
    pub const REVERSE: i32 = 2;
    pub const DIM: i32 = 4;
    pub const UNDER: i32 = 8;

    pub const KEY_UP: i32 = 256;
    pub const KEY_DOWN: i32 = 257;
    pub const KEY_LEFT: i32 = 258;
    pub const KEY_RIGHT: i32 = 259;
    pub const KEY_ESC: i32 = 282;

    pub enum Event {
        Key(i32),
        Mouse { button: u8, x: u16, y: u16 },
        Resize,
    }

    /// Takes the screen; false when there is none (the reason is printed).
    /// The OS gives it back if the app ends without calling [`end`].
    pub fn begin() -> bool { unsafe { sys::tui_begin() != 0 } }
    pub fn end() { unsafe { sys::tui_end() } }
    pub fn size() -> (i32, i32) {
        let v = unsafe { sys::tui_size() };
        (v >> 16, v & 0xffff)
    }
    pub fn clear() { unsafe { sys::tui_clear() } }
    pub fn text(x: i32, y: i32, s: &str, attr: i32) {
        unsafe { sys::tui_text(x, y, s.as_ptr(), s.len() as i32, attr, 0) }
    }
    pub fn boxed(x: i32, y: i32, w: i32, h: i32, title: &str, attr: i32) {
        unsafe { sys::tui_box(x, y, w, h, title.as_ptr(), title.len() as i32, attr, 0) }
    }
    pub fn fill(x: i32, y: i32, w: i32, h: i32, ch: char, attr: i32) {
        unsafe { sys::tui_fill(x, y, w, h, ch as i32, attr, 0) }
    }
    pub fn present() { unsafe { sys::tui_present() } }
    pub fn refresh() -> bool { unsafe { sys::tui_refresh() != 0 } }

    /// One event, or `None` when nothing is waiting. Never blocks.
    pub fn poll() -> Option<Event> {
        let mut ev = [0u8; 16];
        let kind = unsafe { sys::tui_poll(ev.as_mut_ptr()) };
        let key = i32::from_le_bytes([ev[8], ev[9], ev[10], ev[11]]);
        let x = u16::from_le_bytes([ev[12], ev[13]]);
        let y = u16::from_le_bytes([ev[14], ev[15]]);
        match kind {
            1 => Some(Event::Key(key)),
            2 => Some(Event::Mouse { button: ev[1], x, y }),
            3 => Some(Event::Resize),
            _ => None,
        }
    }
}

/// Settings, kept as Wasm.<app>.<key>: an app sees only its own.
pub mod settings {
    use super::sys;
    pub fn get<'a>(key: &str, buf: &'a mut [u8]) -> Option<&'a str> {
        let n = unsafe { sys::reg_get(key.as_ptr(), key.len() as i32, buf.as_mut_ptr(), buf.len() as i32) };
        if n < 0 {
            return None;
        }
        let n = (n as usize).min(buf.len());
        core::str::from_utf8(&buf[..n]).ok()
    }
    pub fn set(key: &str, value: &str) -> bool {
        unsafe { sys::reg_set(key.as_ptr(), key.len() as i32, value.as_ptr(), value.len() as i32) == 0 }
    }
}

/// A panic prints where it happened and ends the app with status 101, the way
/// a Rust program's does. Leave the "panic-handler" feature off to supply one
/// of your own.
#[cfg(feature = "panic-handler")]
#[panic_handler]
fn panic(info: &core::panic::PanicInfo) -> ! {
    use core::fmt::Write;
    let _ = write!(Out, "panic");
    if let Some(loc) = info.location() {
        let _ = write!(Out, " at {}:{}", loc.file(), loc.line());
    }
    let _ = writeln!(Out, ": {}", info.message());
    exit(101)
}
