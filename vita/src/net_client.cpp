#include "net_client.h"
#include "platform.h"
#include <stdlib.h>
#include <string.h>

// Ring sizes. rx must hold a burst of chunk sections between two poll() calls;
// 1 MB is ~250 worst-case sections and is cheap next to the renderer's budget.
static const uint32_t RX_RING = 1u << 20;
static const uint32_t TX_RING = 1u << 15;
static const int CONNECT_TIMEOUT_MS = 5000;
static const int NET_THREAD_STACK = 64 * 1024;

// ------------------------------------------------------------------ ByteRing
bool ByteRing::init(uint32_t cap) {
    if (cap & (cap - 1)) return false;
    buf_ = (uint8_t*)malloc(cap);
    if (!buf_) return false;
    cap_ = cap; mask_ = cap - 1;
    reset();
    return true;
}
void ByteRing::free_mem() { free(buf_); buf_ = nullptr; cap_ = 0; }

static void ring_copy_in(uint8_t* buf, uint32_t mask, uint32_t pos, const void* src, uint32_t n) {
    uint32_t i = pos & mask, first = mask + 1 - i;
    if (first > n) first = n;
    memcpy(buf + i, src, first);
    memcpy(buf, (const uint8_t*)src + first, n - first);
}

bool ByteRing::write2(const void* a, uint32_t na, const void* b, uint32_t nb) {
    if (space() < na + nb) return false;
    uint32_t h = head_.load(std::memory_order_relaxed);
    ring_copy_in(buf_, mask_, h, a, na);
    if (nb) ring_copy_in(buf_, mask_, h + na, b, nb);
    head_.store(h + na + nb, std::memory_order_release);
    return true;
}

void ByteRing::peek(uint32_t off, void* dst, uint32_t n) const {
    uint32_t i = (tail_.load(std::memory_order_relaxed) + off) & mask_, first = cap_ - i;
    if (first > n) first = n;
    memcpy(dst, buf_ + i, first);
    memcpy((uint8_t*)dst + first, buf_, n - first);
}

const uint8_t* ByteRing::contiguous(uint32_t* n) const {
    uint32_t t = tail_.load(std::memory_order_relaxed);
    uint32_t u = head_.load(std::memory_order_acquire) - t;
    uint32_t i = t & mask_, first = cap_ - i;
    *n = u < first ? u : first;
    return buf_ + i;
}

// ------------------------------------------------------------------ NetClient
bool NetClient::start(const char* ip, uint16_t port, const char* name, uint8_t radius) {
    if (running_.load()) return false;
    strncpy(ip_, ip, sizeof(ip_) - 1);
    port_ = port;
    memset(name_, 0, sizeof(name_));
    size_t nl = strlen(name);               // fixed 16 bytes on the wire, need not be NUL-terminated
    memcpy(name_, name, nl < sizeof(name_) ? nl : sizeof(name_));
    radius_ = radius;
    kick_reason[0] = 0;
    error_.store((int)NetError::None);
    if (!rx_.init(RX_RING) || !tx_.init(TX_RING)) { fail(NetError::ConnectFailed, -1); return false; }

    // HELLO is queued first so it is the first thing on the wire.
    uint8_t hello[3 + VBP_NAME_LEN];
    uint16_t ver = VBP_VERSION;
    memcpy(hello, &ver, 2);
    hello[2] = radius_;
    memcpy(hello + 3, name_, VBP_NAME_LEN);
    queue(VBP_C_HELLO, hello, sizeof(hello));

    running_.store(true);
    state_.store((int)NetState::Connecting);
    thread_ = plat::thread_start("vbp_net", &NetClient::thread_main, this, NET_THREAD_STACK);
    if (thread_ < 0) { running_.store(false); fail(NetError::ConnectFailed, thread_); return false; }
    return true;
}

void NetClient::stop() {
    if (state() == NetState::Connected) {
        queue(VBP_C_BYE, nullptr, 0);
        plat::sleep_ms(30);                // let the net thread flush BYE
    }
    running_.store(false);
    plat::thread_join(thread_);
    thread_ = -1;
    rx_.free_mem();
    tx_.free_mem();
    if (state() == NetState::Connected || state() == NetState::Connecting)
        state_.store((int)NetState::Disconnected);
}

void NetClient::fail(NetError e, int code) {
    // Keep the first error; later ones are usually consequences of it.
    int expected = (int)NetError::None;
    error_.compare_exchange_strong(expected, (int)e);
    error_code_.store(code);
    state_.store((int)(e == NetError::PeerClosed || e == NetError::Kicked ? NetState::Disconnected
                                                                         : NetState::Failed));
    running_.store(false);
}

const char* NetClient::error_text() const {
    switch (error()) {
        case NetError::None:          return "ok";
        case NetError::NoWifi:        return "Wi-Fi not connected";
        case NetError::ConnectFailed: return "could not reach proxy (check IP/port/firewall)";
        case NetError::PeerClosed:    return "proxy closed the connection";
        case NetError::RecvError:     return "network receive error";
        case NetError::SendError:     return "network send error";
        case NetError::BadFrame:      return "corrupt data from proxy (protocol mismatch?)";
        case NetError::Kicked:        return kick_reason[0] ? kick_reason : "kicked";
        case NetError::Timeout:       return "proxy stopped responding";
    }
    return "?";
}

bool NetClient::queue(uint8_t type, const void* payload, uint16_t len) {
    uint8_t hdr[VBP_HEADER_SIZE];
    uint16_t flen = (uint16_t)(len + 1);
    memcpy(hdr, &flen, 2);
    hdr[2] = type;
    if (!tx_.write2(hdr, sizeof(hdr), payload, len)) return false;
    stats.frames_out++;
    return true;
}

bool NetClient::send_input(const vbp_input_t& in) {
    if (state() != NetState::Connected) return false;
    if (!queue(VBP_C_INPUT, &in, sizeof(in))) { stats.inputs_dropped++; return false; }
    return true;
}
bool NetClient::send_action(const vbp_action_t& a) {
    return state() == NetState::Connected && queue(VBP_C_ACTION, &a, sizeof(a));
}
bool NetClient::send_ping(uint32_t ms) {
    return state() == NetState::Connected && queue(VBP_C_PING, &ms, 4);
}
bool NetClient::send_chat(const char* s) {
    uint8_t buf[256];
    size_t n = strlen(s);
    if (n > 255) n = 255;
    buf[0] = (uint8_t)n;
    memcpy(buf + 1, s, n);
    return state() == NetState::Connected && queue(VBP_C_CHAT, buf, (uint16_t)(n + 1));
}

void NetClient::thread_main(void* self) { ((NetClient*)self)->run(); }

void NetClient::run() {
    if (!plat::net_link_up()) { fail(NetError::NoWifi, 0); return; }
    sock_ = plat::tcp_connect(ip_, port_, CONNECT_TIMEOUT_MS);
    if (sock_ < 0) { fail(NetError::ConnectFailed, sock_); return; }
    state_.store((int)NetState::Connected);
    last_rx_us_.store(plat::time_us());

    // Stream reassembly: TCP gives arbitrary chunks; frames can straddle recv()s.
    static const uint32_t STAGE = 32 * 1024 + VBP_MAX_FRAME + 2;
    uint8_t* stage = (uint8_t*)malloc(STAGE);
    uint32_t have = 0;
    if (!stage) { fail(NetError::RecvError, -1); plat::tcp_close(sock_); return; }

    // Move complete frames from stage into the rx ring. Returns false on corrupt data.
    auto drain_stage = [&]() -> bool {
        uint32_t off = 0;
        while (have - off >= 2) {
            uint16_t flen;
            memcpy(&flen, stage + off, 2);
            if (flen == 0 || flen > VBP_MAX_FRAME) { fail(NetError::BadFrame, flen); return false; }
            if (have - off < 2u + flen) break;
            if (!rx_.write2(stage + off, 2u + flen, nullptr, 0)) break;   // ring full: retry later
            stats.frames_in++;
            off += 2u + flen;
        }
        memmove(stage, stage + off, have - off);
        have -= off;
        return true;
    };

    while (running_.load()) {
        // 1) flush outgoing
        uint32_t n;
        const uint8_t* p = tx_.contiguous(&n);
        while (n > 0) {
            int w = plat::tcp_send(sock_, p, n);
            if (w == plat::PLAT_WOULDBLOCK) break;
            if (w <= 0) { fail(NetError::SendError, w); goto out; }
            tx_.consume((uint32_t)w);
            stats.bytes_out += (uint32_t)w;
            p = tx_.contiguous(&n);
        }

        // 2) push any frames left over from last time (ring may have had no room)
        if (!drain_stage()) goto out;

        // 3) backpressure: stop reading while the main thread is behind. TCP's
        //    window then fills and the proxy sees a growing send buffer and throttles.
        if (rx_.space() < VBP_MAX_FRAME + 2 || have > STAGE - (VBP_MAX_FRAME + 2)) {
            stats.recv_stalls++;
            plat::sleep_ms(2);
            continue;
        }
        int r = plat::tcp_recv(sock_, stage + have, STAGE - have);
        if (r == plat::PLAT_WOULDBLOCK) continue;           // 10 ms timeout; loop to flush tx
        if (r == 0) { fail(NetError::PeerClosed, 0); break; }
        if (r < 0) { fail(NetError::RecvError, r); break; }
        have += (uint32_t)r;
        stats.bytes_in += (uint32_t)r;
        last_rx_us_.store(plat::time_us());
        if (!drain_stage()) goto out;
    }
out:
    free(stage);
    plat::tcp_close(sock_);
    sock_ = -1;
    if (state() == NetState::Connected) state_.store((int)NetState::Disconnected);
}

int NetClient::poll(FrameHandler fn, void* user, uint32_t max_bytes) {
    int count = 0;
    uint32_t spent = 0;
    while (spent < max_bytes && rx_.used() >= 3) {
        uint16_t flen;
        rx_.peek(0, &flen, 2);
        rx_.peek(2, frame_buf_, flen);       // type + payload
        rx_.consume(2u + flen);
        spent += 2u + flen;
        uint8_t type = frame_buf_[0];
        if (type == VBP_S_KICK) {
            uint8_t n = flen > 1 ? frame_buf_[1] : 0;
            if (n > flen - 2) n = (uint8_t)(flen - 2);
            memcpy(kick_reason, frame_buf_ + 2, n);
            kick_reason[n] = 0;
            fail(NetError::Kicked, 0);
        }
        fn(user, type, frame_buf_ + 1, (uint16_t)(flen - 1));
        count++;
    }
    // Watchdog: proxy sends PLAYER_STATE every tick, so 5 s of silence = dead link
    // (catches Wi-Fi drops where TCP never reports an error).
    if (state() == NetState::Connected && plat::time_us() - last_rx_us_.load() > 5000000ull)
        fail(NetError::Timeout, 0);
    return count;
}
