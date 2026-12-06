//! keys: a small full-screen app. A marker moves with the arrow keys inside a
//! box; the last key and the time it has been running are shown; q or Escape
//! leaves.
#![no_std]

use core::fmt::Write;
use rpc::tui;

rpc::app!("keys", "1.0", "move a marker with the arrow keys (TUI demo)");

/// A line of text without an allocator.
struct Line {
    buf: [u8; 64],
    len: usize,
}

impl Line {
    fn new() -> Self { Line { buf: [0; 64], len: 0 } }
    fn as_str(&self) -> &str { core::str::from_utf8(&self.buf[..self.len]).unwrap_or("") }
}

impl Write for Line {
    fn write_str(&mut self, s: &str) -> core::fmt::Result {
        let n = s.len().min(self.buf.len() - self.len);
        self.buf[self.len..self.len + n].copy_from_slice(&s.as_bytes()[..n]);
        self.len += n;
        Ok(())
    }
}

#[no_mangle]
pub extern "C" fn rpc_main() -> i32 {
    if !tui::begin() {
        return 1;
    }
    let (mut x, mut y) = (2i32, 2i32);
    let mut last = 0i32;
    let start = rpc::millis();
    loop {
        let (w, h) = tui::size();
        let (bw, bh) = ((w - 4).min(40), (h - 4).min(12));
        tui::clear();
        tui::boxed(2, 1, bw, bh, " keys ", tui::BOLD);
        x = x.clamp(1, bw - 2);
        y = y.clamp(1, bh - 2);
        tui::text(2 + x, 1 + y, "@", tui::REVERSE);
        let mut l = Line::new();
        let _ = write!(l, "last key {}   up {} s   q quits", last, (rpc::millis() - start) / 1000);
        tui::text(2, 1 + bh, l.as_str(), tui::DIM);
        tui::present();

        match tui::poll() {
            Some(tui::Event::Key(k)) => {
                last = k;
                match k {
                    tui::KEY_UP => y -= 1,
                    tui::KEY_DOWN => y += 1,
                    tui::KEY_LEFT => x -= 1,
                    tui::KEY_RIGHT => x += 1,
                    tui::KEY_ESC => break,
                    k if k == 'q' as i32 => break,
                    _ => {}
                }
            }
            Some(tui::Event::Resize) => {}
            _ => {
                if rpc::sleep_ms(30) {
                    break;
                }
            }
        }
    }
    tui::end();
    0
}
