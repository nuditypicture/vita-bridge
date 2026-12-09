// VBP network client for the PS Vita.
//
// Threading model:
//   net thread  : owns the socket. Connects, flushes the send ring, recv()s,
//                 splits the TCP stream into frames, pushes them to the recv ring.
//   main thread : calls poll() once per frame to drain frames into a handler,
//                 and send_*() to queue outgoing messages.
// The two rings are lock-free single-producer/single-consumer, so the render
// loop never blocks on the network.
//
// Overflow policy (reliable TCP stream, so nothing is silently dropped mid-stream):
//   * frame length > VBP_MAX_FRAME  -> protocol error, disconnect
//   * recv ring full                -> net thread stops reading; TCP backpressure
//                                      reaches the proxy, which throttles itself
//   * send ring full                -> send_input() drops the sample (next one
//                                      supersedes it); send_action() returns false
//                                      so the caller can retry next frame
#pragma once
#include <atomic>
#include <stdint.h>
#include <stddef.h>
#include "../../protocol/vbp.h"

class ByteRing {
public:
    bool init(uint32_t capacity_pow2);
    void free_mem();
    uint32_t used() const  { return head_.load(std::memory_order_acquire) - tail_.load(std::memory_order_acquire); }
    uint32_t space() const { return cap_ - used(); }
    // Producer: all-or-nothing write of two spans (header + payload).
    bool write2(const void* a, uint32_t na, const void* b, uint32_t nb);
    // Consumer: copy n bytes starting `offset` past tail without consuming.
    void peek(uint32_t offset, void* dst, uint32_t n) const;
    void consume(uint32_t n) { tail_.store(tail_.load(std::memory_order_relaxed) + n, std::memory_order_release); }
    // Consumer: contiguous readable span (for send()).
    const uint8_t* contiguous(uint32_t* n) const;
    void reset() { head_.store(0); tail_.store(0); }
private:
    uint8_t* buf_ = nullptr;
    uint32_t cap_ = 0, mask_ = 0;
    std::atomic<uint32_t> head_{0}, tail_{0};   // free-running counters
};

enum class NetState : int { Idle, Connecting, Connected, Disconnected, Failed };

enum class NetError : int {
    None = 0, NoWifi, ConnectFailed, PeerClosed, RecvError, SendError,
    BadFrame, Kicked, Timeout
};

struct NetStats {
    std::atomic<uint32_t> bytes_in{0}, bytes_out{0}, frames_in{0}, frames_out{0};
    std::atomic<uint32_t> inputs_dropped{0}, recv_stalls{0};
};

class NetClient {
public:
    // Called by poll() for each received frame. payload is valid only during the call.
    typedef void (*FrameHandler)(void* user, uint8_t type, const uint8_t* payload, uint16_t len);

    bool start(const char* ip, uint16_t port, const char* name, uint8_t view_radius);
    void stop();                       // sends BYE if connected, joins thread

    // Drain up to max_bytes of received frames (bounds per-frame CPU spent on network).
    int  poll(FrameHandler fn, void* user, uint32_t max_bytes = 256 * 1024);

    bool send_input(const vbp_input_t& in);
    bool send_action(const vbp_action_t& a);
    bool send_ping(uint32_t client_ms);
    bool send_chat(const char* utf8);

    NetState state() const { return (NetState)state_.load(); }
    NetError error() const { return (NetError)error_.load(); }
    const char* error_text() const;
    uint64_t last_rx_us() const { return last_rx_us_.load(); }
    NetStats stats;

    // Kick reason from the proxy (set by poll() when VBP_S_KICK arrives).
    char kick_reason[256] = {0};

private:
    static void thread_main(void* self);
    void run();
    bool queue(uint8_t type, const void* payload, uint16_t len);
    void fail(NetError e, int code);

    char ip_[16] = {0};
    uint16_t port_ = 0;
    char name_[VBP_NAME_LEN] = {0};
    uint8_t radius_ = 5;

    int sock_ = -1;
    int thread_ = -1;
    std::atomic<bool> running_{false};
    std::atomic<int> state_{(int)NetState::Idle};
    std::atomic<int> error_{(int)NetError::None};
    std::atomic<int> error_code_{0};
    std::atomic<uint64_t> last_rx_us_{0};

    ByteRing rx_, tx_;
    uint8_t  frame_buf_[VBP_MAX_FRAME];   // main-thread scratch for poll()
};
