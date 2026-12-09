#include "platform.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#ifdef __vita__
// ============================================================== PS Vita
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/sysmodule.h>

namespace plat {

// sceNet needs a memory pool we own. 1 MB is the common homebrew value; the
// TCP windows come out of this, so don't shrink it below ~512 KB.
static char  s_net_mem[1 * 1024 * 1024] __attribute__((aligned(64)));
static bool  s_net_ok = false;

int net_init() {
    int r = sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
    if (r < 0) return r;
    if ((unsigned)sceNetShowNetstat() == (unsigned)SCE_NET_ERROR_ENOTINIT) {
        SceNetInitParam p;
        p.memory = s_net_mem;
        p.size   = sizeof(s_net_mem);
        p.flags  = 0;
        r = sceNetInit(&p);
        if (r < 0) return r;
    }
    // May return "already initialised" if another module started it; that's fine.
    // A real failure shows up later as NoWifi from net_link_up().
    sceNetCtlInit();
    s_net_ok = true;
    return 0;
}

void net_term() {
    if (!s_net_ok) return;
    sceNetCtlTerm();
    sceNetTerm();
    sceSysmoduleUnloadModule(SCE_SYSMODULE_NET);
    s_net_ok = false;
}

bool net_link_up() {
    int state = 0;
    return sceNetCtlInetGetState(&state) >= 0 && state == SCE_NETCTL_STATE_CONNECTED;
}

int tcp_connect(const char* ip, uint16_t port, int timeout_ms) {
    int s = sceNetSocket("vbridge", SCE_NET_AF_INET, SCE_NET_SOCK_STREAM, SCE_NET_IPPROTO_TCP);
    if (s < 0) return s;

    // Vita socket timeouts are int microseconds. SNDTIMEO also bounds connect().
    int to_us = timeout_ms * 1000;
    sceNetSetsockopt(s, SCE_NET_SOL_SOCKET, SCE_NET_SO_SNDTIMEO, &to_us, sizeof(to_us));

    SceNetSockaddrIn addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_len    = sizeof(addr);
    addr.sin_family = SCE_NET_AF_INET;
    addr.sin_port   = sceNetHtons(port);
    if (sceNetInetPton(SCE_NET_AF_INET, ip, &addr.sin_addr) <= 0) {
        sceNetSocketClose(s);
        return -1;
    }
    int r = sceNetConnect(s, (SceNetSockaddr*)&addr, sizeof(addr));
    if (r < 0) { sceNetSocketClose(s); return r; }

    int one = 1;
    sceNetSetsockopt(s, SCE_NET_IPPROTO_TCP, SCE_NET_TCP_NODELAY, &one, sizeof(one));
    int rcv_us = 10 * 1000;          // 10 ms: net thread wakes to flush sends
    sceNetSetsockopt(s, SCE_NET_SOL_SOCKET, SCE_NET_SO_RCVTIMEO, &rcv_us, sizeof(rcv_us));
    int rcvbuf = 128 * 1024;
    sceNetSetsockopt(s, SCE_NET_SOL_SOCKET, SCE_NET_SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    return s;
}

static inline bool would_block(int r) {
    return r == (int)SCE_NET_ERROR_EAGAIN || r == (int)SCE_NET_ERROR_EWOULDBLOCK ||
           r == -SCE_NET_EAGAIN || r == (int)SCE_NET_ERROR_ETIMEDOUT;
}

int tcp_recv(int s, void* buf, size_t len) {
    int r = sceNetRecv(s, buf, (unsigned)len, 0);
    if (r < 0 && would_block(r)) return PLAT_WOULDBLOCK;
    return r;
}

int tcp_send(int s, const void* buf, size_t len) {
    int r = sceNetSend(s, buf, (unsigned)len, 0);
    if (r < 0 && would_block(r)) return PLAT_WOULDBLOCK;
    return r;
}

void tcp_close(int s) { if (s >= 0) sceNetSocketClose(s); }

struct ThreadBox { thread_fn fn; void* arg; };
static int thread_entry(SceSize, void* argp) {
    ThreadBox* box = *(ThreadBox**)argp;     // argp points at a copy of our pointer
    box->fn(box->arg);
    delete box;
    return sceKernelExitDeleteThread(0);
}

int thread_start(const char* name, thread_fn fn, void* arg, int stack_bytes) {
    // Priority 0x10000100 = normal user priority; any CPU affinity.
    SceUID tid = sceKernelCreateThread(name, thread_entry, 0x10000100, stack_bytes, 0, 0, NULL);
    if (tid < 0) return tid;
    ThreadBox* box = new ThreadBox{fn, arg};
    int r = sceKernelStartThread(tid, sizeof(box), &box);
    if (r < 0) { delete box; sceKernelDeleteThread(tid); return r; }
    return tid;
}

void thread_join(int h) { if (h >= 0) sceKernelWaitThreadEnd(h, NULL, NULL); }
void sleep_ms(int ms) { sceKernelDelayThread((SceUInt)ms * 1000); }
uint64_t time_us() { return sceKernelGetProcessTimeWide(); }

void log(const char* fmt, ...) {
    char buf[512];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
    sceClibPrintf("%s\n", buf);
    // Also append to a file so you can read it on the Vita / over USB.
    FILE* f = fopen("ux0:data/vitabridge/log.txt", "a");
    if (f) { fputs(buf, f); fputc('\n', f); fclose(f); }
}

} // namespace plat

#else
// ============================================================== POSIX host (tests)
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <map>
#include <thread>
#include <mutex>

namespace plat {

int net_init() { return 0; }
void net_term() {}
bool net_link_up() { return true; }

int tcp_connect(const char* ip, uint16_t port, int timeout_ms) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -errno;
    timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (inet_pton(AF_INET, ip, &a.sin_addr) <= 0) { close(s); return -1; }
    if (connect(s, (sockaddr*)&a, sizeof(a)) < 0) { int e = errno; close(s); return -e; }
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    timeval rtv{0, 10 * 1000};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
    return s;
}

int tcp_recv(int s, void* b, size_t n) {
    ssize_t r = recv(s, b, n, 0);
    if (r < 0) return (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? PLAT_WOULDBLOCK : -errno;
    return (int)r;
}
int tcp_send(int s, const void* b, size_t n) {
    ssize_t r = send(s, b, n, MSG_NOSIGNAL);
    if (r < 0) return (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? PLAT_WOULDBLOCK : -errno;
    return (int)r;
}
void tcp_close(int s) { if (s >= 0) close(s); }

static std::mutex s_mu;
static std::map<int, std::thread> s_threads;
static int s_next = 1;
int thread_start(const char*, thread_fn fn, void* arg, int) {
    std::lock_guard<std::mutex> g(s_mu);
    int h = s_next++;
    s_threads.emplace(h, std::thread(fn, arg));
    return h;
}
void thread_join(int h) {
    std::thread t;
    { std::lock_guard<std::mutex> g(s_mu); auto it = s_threads.find(h); if (it == s_threads.end()) return;
      t = std::move(it->second); s_threads.erase(it); }
    if (t.joinable()) t.join();
}
void sleep_ms(int ms) { usleep(ms * 1000); }
uint64_t time_us() { timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1000000ull + ts.tv_nsec / 1000; }
void log(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt); vprintf(fmt, ap); va_end(ap); printf("\n"); fflush(stdout);
}

} // namespace plat
#endif
