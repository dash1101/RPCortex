// drvpause: letting a system download stop a running driver for want of memory,
// and starting it again afterwards.
//
// A cold HTTPS handshake needs about 50 KB of heap at once (the 16 KB record
// buffer, the parsed chain, and the bignum work of an RSA-4096 signature check).
// On a Pico W media image with the OLED driver running there are 39 KB. The
// transport first gives back what nobody is using (apps_make_room_step); when that
// is not enough, and only inside one of these scopes, it may stop a running driver
// and try again. The driver starts again, with the words it was started with, when
// the scope ends. A firmware update that installs restarts the board before then,
// and the board's own boot starts the driver.
//
// Only `update` and `pkg` open a scope. A package's own fw_http_* call never stops
// the display it may be drawing on.
#pragma once

// The calling task may let drivers be paused until the matching end. Nests.
void driver_pause_begin(void);
// Starts again every driver paused since the outermost begin. One that does not
// start is reported, and the board restarts so that everything comes back as it
// was at boot.
void driver_pause_end(void);
// Stops one running driver, if a scope is open on THIS task and one is running.
// True when one was stopped.
bool driver_pause_one(void);

struct DriverPauseScope {
    DriverPauseScope() { driver_pause_begin(); }
    ~DriverPauseScope() { driver_pause_end(); }
    DriverPauseScope(const DriverPauseScope &) = delete;
    DriverPauseScope &operator=(const DriverPauseScope &) = delete;
};
