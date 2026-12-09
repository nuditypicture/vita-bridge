// Thin OS layer: VitaSDK (psp2) on device, POSIX on a PC for host-side testing.
// Everything above this file is platform-independent.
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace plat {

// Network stack bring-up (Vita: SceSysmodule NET + sceNetInit + sceNetCtlInit).
// Returns 0 on success, negative SCE/errno-style code on failure.
int  net_init();
void net_term();
// True if Wi-Fi is associated and has an IP (always true on host).
bool net_link_up();

// Blocking TCP connect. Returns socket handle >= 0, or negative error.
int  tcp_connect(const char* ipv4, uint16_t port, int timeout_ms);
// recv with the socket's receive timeout. Returns bytes (>0), 0 = peer closed,
// PLAT_WOULDBLOCK = timeout with no data, other negative = error.
int  tcp_recv(int s, void* buf, size_t len);
// send; returns bytes sent (may be partial), PLAT_WOULDBLOCK, or negative error.
int  tcp_send(int s, const void* buf, size_t len);
void tcp_close(int s);

constexpr int PLAT_WOULDBLOCK = -11;

// Threads / time
typedef void (*thread_fn)(void* arg);
// Starts a thread; returns opaque handle >= 0, negative on failure.
int      thread_start(const char* name, thread_fn fn, void* arg, int stack_bytes);
void     thread_join(int handle);
void     sleep_ms(int ms);
uint64_t time_us();   // monotonic microseconds

// Debug log (Vita: sceClibPrintf -> visible with PrincessLog / vitacompanion).
void log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

} // namespace plat
