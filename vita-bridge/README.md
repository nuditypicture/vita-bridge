# Vita Bridge: neoLegacy server ⇄ PS Vita relay

A server-side protocol relay that lets a PS Vita homebrew client join a neoLegacy
(Minecraft: Legacy Console Edition) PC server. The heavy work happens on the PC:
it parses the server protocol, caches the world, and filters what gets sent. The
Vita only gets a small, fixed-format stream sized for its memory budget.

```
 ┌──────────────────────┐   LCE protocol    ┌──────────────────────────────────────────┐   VBP (TCP 25570)   ┌───────────────────────────┐
 │  neoLegacy server    │◀────────────────▶│ PC proxy  (proxy/)                        │◀──────────────────▶│ PS Vita client  (vita/)   │
 │  (unmodified)        │  1 conn / player  │                                          │  ~20-40 KB/s steady │                           │
 │                      │                   │  upstream.py   LCE packets → events      │                     │  net thread: socket,      │
 │  view distance 8-16  │                   │  blockmap.py   PC ids → Vita ids (LUT)   │                     │   frame split, rx/tx rings│
 │  particles, sounds,  │                   │  filters.py    drop particles/sounds,    │                     │  World: fixed 12 MB       │
 │  every entity        │                   │                clamp radius 4-6, entity  │                     │   section pool            │
 └──────────────────────┘                   │                cap 48, chunk budget/tick │                     │  Game: 20 Hz physics,     │
                                            │  proxy.py      20 Hz tick loop,          │                     │   inputs, raycast actions │
                                            │                backpressure, sessions    │                     │  tick_sync: clock + entity│
                                            └──────────────────────────────────────────┘                     │   interpolation           │
                                                                                                             └───────────────────────────┘
```

## What's done and what isn't

| Piece | Status |
|---|---|
| VBP wire protocol (`protocol/vbp.h`, `proxy/vbp.py`) | Done |
| Proxy: sessions, 20 Hz loop, filters, block map, backpressure | Done, unit tested |
| Mock upstream (fake world, 80 mobs, particle spam) | Done, so you can develop the Vita side now |
| Vita net layer, world store, tick sync, local physics | Done. End-to-end tested on Linux with the same source files |
| **Real neoLegacy upstream (`proxy/lce_upstream.py`, `lce_protocol.py`)** | Written from the neoLegacy source (login, ~80 packet types, chunks, entities, keep-alive). Tested only against `tests/fake_lce_server.py`, not a real server yet |
| **Vita renderer (chunk mesher, textures, entity models, UI)** | **Not included.** This is the biggest remaining job |

Test results from the build environment: `pytest tests/` gives 8 passed. `tests/host_client.cpp`
(built with ASan and UBSan) connects to the mock proxy, gets radius clamped from 9 to 6, loads
686 sections with 0 dropped, walks across chunk borders (11 unloads), breaks a block and sees the
echo, stays at or under the entity cap, and sees no malformed frames. Ping on localhost is 16 ms.
On the proxy side, 14,200 particles were dropped and 304 out-of-radius chunks were held on the PC.
The Vita build itself (`vita/CMakeLists.txt`) **has not been compiled against VitaSDK yet**
because the SDK download was blocked in the build environment. Expect possible small fixes on the
first `make` (see compile notes).

## Quick start

```bash
# 1. Proxy with the fake world (Python 3.9+, no dependencies)
cd proxy && python3 proxy.py --mock
#    real neoLegacy dedicated server (set lan-advertise=true so the netcode version is auto-detected,
#    or pass --net-version N):
#    python3 proxy.py --server 127.0.0.1:25565 --min-radius 4 --max-radius 6
#    test without the game:  python3 tests/fake_lce_server.py --port 25599 & python3 proxy.py --server 127.0.0.1:25599 --net-version 560

# 2. Test the client code on your PC first (Linux/macOS/WSL)
g++ -std=c++17 -O2 -pthread -o host_client tests/host_client.cpp \
    vita/src/game.cpp vita/src/world.cpp vita/src/net_client.cpp vita/src/platform.cpp
./host_client 127.0.0.1 25570 8

# 3. Build the Vita VPK
cd vita && mkdir build && cd build && cmake .. && make      # -> VitaBridge.vpk
```

On the Vita, install the VPK with VitaShell. Then create `ux0:data/vitabridge/config.txt`:
```
192.168.1.50 25570 YourName 5
```
That's the proxy's LAN IP, the port, your name (16 bytes max), and the view radius you request.
To see logs, install PrincessLog (or use vitacompanion) and run `nc -kl 9999` on your PC.
Press START to quit.

Firewall: open TCP 25570 on the PC running the proxy. The Vita's Wi-Fi only does 802.11n
2.4 GHz, so keep it close to the router. Chunk bursts are where you'll feel it.

---

## 1. PC-side proxy

**Session model.** Each Vita gets one `Session`, which opens its own upstream login to the
server, so to the server the Vita player is just another client. Three coroutines run per session:

```
 Vita ──► client_reader ──► upstream.send_move / send_action / send_chat ──► server
 server ──► upstream.events ──► upstream_pump ──► caches (chunks, entities, player)
                                                     │
                         tick_loop (every 50 ms) ◀───┘  decides what the Vita gets → socket
```

Only `tick_loop` writes bulk data to the Vita. Rate limits, budgets and backpressure therefore
all live in one function (`Session._emit_tick`).

**Filtering rules** (`filters.py`, tune them with `FilterConfig` or CLI flags):

| Rule | Default | Why |
|---|---|---|
| Particles, sounds | dropped | Pure bandwidth and CPU. The Vita can make local dig and step sounds from block events |
| View radius | clamped to 4-6 chunks | The server may stream 8-16. The proxy caches all of it on the PC and gives the Vita a moving window, so walking doesn't wait on the server |
| Chunk streaming | ≤12 sections per tick, nearest first | A teleport can't dump ~2 MB into the Vita at once |
| Unload hysteresis | radius + 1 | No load/unload thrash on chunk borders |
| Entities | nearest 48 within 48 blocks | Bounded entity memory and draw calls |
| Entity rate | 20 Hz within 24 blocks, 10 Hz beyond, skip moves < 0.03 blocks / 2° | Roughly halves entity traffic in the test |
| Decorative blocks | tall grass, flowers, fire → air (`blockmap.json`) | Fewer vertices for the Vita mesher. Remove the entries if you want them back |
| Congestion | over 256 KB unsent: pause chunks and entity moves. Over 2 MB: kick | The Vita's TCP window fills when it falls behind. The proxy notices and backs off |

**Block mapping.** `blockmap.json` → `BlockMap` compiles a 256-byte lookup table, so a whole
4096-block section is translated with one `bytes.translate()` call. Unknown ids map to
`fallback_block` (stone), never to air, so a Vita player never falls through terrain the
client doesn't have art for. Entity types map the same way through `"entities"`.

## 2. Vita client network layer

```
 net thread (vbp_net, 64 KB stack)                 main thread (render loop)
 ┌──────────────────────────────────────┐          ┌──────────────────────────────┐
 │ sceNetConnect (5 s timeout)          │          │ Game::frame()                │
 │ loop:                                │  rx ring │   net.poll() → World::handle │
 │   flush tx ring → sceNetSend         │  (1 MB)  │   FixedStep → 20 Hz physics  │
 │   sceNetRecv (10 ms RCVTIMEO)        │ ───────▶ │   send_input() per tick      │
 │   split stream into frames → rx ring │          │   raycast → send_action()    │
 │   rx ring full? stop reading         │ ◀─────── │   ping every 1 s             │
 └──────────────────────────────────────┘  tx ring └──────────────────────────────┘
                                            (32 KB)
```

* **Socket setup** (`platform.cpp`): `sceSysmoduleLoadModule(SCE_SYSMODULE_NET)`, then
  `sceNetInit` with a 1 MB pool, then `sceNetCtlInit`. The socket is
  `sceNetSocket(..., SCE_NET_SOCK_STREAM, SCE_NET_IPPROTO_TCP)` with `TCP_NODELAY`,
  `SO_RCVTIMEO` = 10 ms and `SO_RCVBUF` = 128 KB. Wi-Fi state is checked with
  `sceNetCtlInetGetState` before connecting.
* **Why TCP, not UDP.** Chunk data has to arrive complete and in order. Input is tiny
  (35 bytes at 20 Hz), and with `TCP_NODELAY` the latency on LAN is the same. UDP only
  starts paying off over lossy WAN links, and would also need its own reliability layer
  for chunks. Revisit that if you play over the internet.
* **Buffers and overflow** (`net_client.h` has the full policy): lock-free SPSC byte rings
  between the threads. A frame length of 0 or above 16 KB means a protocol error and a clean
  disconnect. A full rx ring pauses `recv`, and TCP backpressure then reaches the proxy's
  congestion rule. A full tx ring drops input samples (the next one replaces it), while
  actions return `false` so the caller can retry. `poll()` caps work at 256 KB per frame so a
  chunk burst can't stall rendering.
* **Disconnect handling.** Peer close, recv/send errors, a KICK with its reason, and a
  5-second silence watchdog (catches Wi-Fi drops where TCP never reports) all end up as
  `NetState::Disconnected` or `Failed`, with readable text from `error_text()`. Both paths
  were tested: killing the proxy mid-session gives "proxy closed the connection", and no proxy
  at all gives "could not reach proxy".
* **World memory** (`world.cpp`): one up-front allocation of 3072 sections × 4 KB = 12 MB, a
  free list, and no malloc during play. Radius 6 needs about 2.5k sections in the worst case.
  RLE and RAW decoding are bounds-checked, so a corrupt frame can't write past a section.

## 3. Tick sync and block mapping

**Who is authoritative.** Legacy-era servers trust the client for movement: the client sends
absolute positions and the server checks them. So the Vita runs its own 20 Hz physics against
its local chunk copy (`Game::physics_tick`) and sends position, look and on-ground status every
tick. When the server forces a position (respawn, anti-cheat, `/tp`), the proxy sets
`teleport=1` in `PLAYER_STATE`. The Vita snaps to it, and the proxy ignores stale moves until
the Vita reports a position near the target.

**Timing** (`tick_sync.h`):

```
 server ticks:   |  t   | t+1  | t+2  | t+3  |       (50 ms each)
 Vita physics:   |  p   | p+1  | p+2  | p+3  |       FixedStep accumulator, exactly 20 Hz
 Vita frames:    | f f f| f f f| f f f| f f f|       30/60 fps, local player blended by step.alpha()
 remote entities drawn at  ServerClock.now() − 2 ticks  (100 ms of interpolation buffer)
```

* `ServerClock` fits `server_tick ≈ local_time/50ms + offset` from the `PLAYER_STATE` sent
  every tick. It moves toward early samples fast and late ones slowly, so Wi-Fi jitter doesn't
  make the clock jump.
* `EntityInterp` keeps the last 4 snapshots per entity and interpolates at the render tick. It
  extrapolates at most 1 tick on packet loss, then holds, so entities never fly off.
* `FixedStep` runs at most 4 catch-up steps per frame, then drops the backlog (for example
  after suspend/resume), which avoids a spiral of death.

**Block and item IDs.** The PC side is authoritative. Vita ids are a dense `u8` space that
your texture atlas indexes directly. To keep them in sync:
1. Generate `blockmap.json` from neoLegacy's tile registry (`Tile::` static ids in
   `Minecraft.World`) with a small script, so new title-update blocks show up as entries
   instead of silently falling back.
2. Keep the Vita's atlas index = Vita id, so the mesher looks up `atlas[id]` with no
   indirection.
3. Bump `VBP_VERSION` whenever the mapping changes incompatibly. The proxy rejects
   mismatched clients with a readable kick message.
4. Block metadata (wool colours, slab halves) travels in `BLOCK_SET.meta`. Chunk sections
   currently send ids only, so add a parallel 4-bit nibble array (2 KB per section) when your
   renderer needs metadata in bulk.

## Connecting to a real server (the main TODO)

`LCEUpstream` in `proxy/upstream.py` explains this in detail. In short: LCE packets are a
1-byte id followed by fields with **no length prefix**. The proxy therefore has to parse every
packet type the server can send, including the ones it discards, or it loses its place in the
stream. The packet ids in `PACKET_IDS` are TU-era assumptions and must be checked against
`Minecraft.World/Packet.cpp` in your neoLegacy checkout.

The recommended way to do this is a small C++ **headless client** built from neoLegacy's own
source. It reuses their `Packet::read()` implementations and forwards the normalized events in
`upstream.py` to this proxy over localhost. That keeps you in sync automatically as neoLegacy
ports new title updates (TU31 is in progress), instead of re-implementing every packet in Python.

## VitaSDK compile notes

* Install VitaSDK (vdpm) and `export VITASDK=/usr/local/vitasdk`, then add
  `$VITASDK/bin` to `PATH`.
* Untested here, so check these if the first build complains: the error constants used in
  `platform.cpp` (`SCE_NET_ERROR_EAGAIN`, `SCE_NET_ERROR_ETIMEDOUT`,
  `SCE_NETCTL_ERROR_NOT_TERMINATED`) and the stub library names in `CMakeLists.txt`. Both
  can differ slightly between VitaSDK versions. `grep` your `$VITASDK/arm-vita-eabi/include/psp2/net/`
  headers if one is missing.
* **Packed structs.** Never take `&struct.field` of a `vbp_*` struct and dereference it as
  `float*`. Unaligned VFP loads fault on the Vita's ARM CPU. Copy by value or `memcpy`
  (`game.cpp` shows the pattern).
* **Memory.** `_newlib_heap_size_user` in `main_vita.cpp` reserves 192 MB of heap up front,
  and `ATTRIBUTE2=12` asks for the extended application memory budget. Budget it roughly as:
  world 12 MB, net 2 MB, textures ~16-32 MB, chunk meshes the rest. C2-12828-1 is a general
  application crash code, and a failed allocation dereferenced as NULL is a common cause. So
  check every big allocation and size pools at startup, as `World` does.
* Compiled with `-fno-exceptions -fno-rtti`. The code doesn't use either.
* `scePowerSetArmClockFrequency(444)` raises the CPU clock for chunk meshing. Lower it if
  you care about battery.

## Files

```
protocol/vbp.h        wire format (source of truth, mirrored by proxy/vbp.py)
proxy/proxy.py        server entry point, Session, 20 Hz tick loop
proxy/upstream.py     server adapters: MockUpstream (works), LCEUpstream (TODO)
proxy/filters.py      chunk streamer, entity filter, config, stats
proxy/blockmap.py/.json  id translation
vita/src/platform.*   sceNet / threads / time  (POSIX fallback for host tests)
vita/src/net_client.* socket thread, rings, framing, error handling
vita/src/world.*      section pool, message handling, entity store
vita/src/tick_sync.h  server clock, entity interpolation, fixed timestep
vita/src/game.*       local physics, inputs, actions
vita/src/main_vita.cpp  Vita entry point (controller → Game, logging)
tests/                pytest for proxy, host_client.cpp end-to-end test
```
