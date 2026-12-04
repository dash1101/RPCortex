// network off: the switch that stops every way data leaves the board.
//
// Wi-Fi and Bluetooth (through the radio lock), the console's network bridge and
// the USB network port, and with them SSH, the Bluetooth link and anything that
// would use them later (the fleet connection). Persistent across restarts. Turned
// off from anywhere with sudo; turned back on only at the board's own USB console,
// with sudo: a switch the network could turn back on would not be an off switch.
// While it is off there is no network to come in by anyway.
#ifndef RPC_NETLOCK_H
#define RPC_NETLOCK_H

// Cheap and safe from any task or the USB task: a cached flag, not a registry read.
bool network_locked(void);
// Read the setting (System.NetworkLock). Once, at boot, after the registry loads
// and before anything can bring a network up.
void network_lock_boot(void);
void network_register(void);

#endif
