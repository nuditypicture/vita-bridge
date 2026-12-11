#!/usr/bin/env python3
"""Vita Bridge proxy: neoLegacy server  <->  PS Vita clients (VBP protocol).

    python3 proxy.py --mock                       # fake world, no server needed
    python3 proxy.py --server 127.0.0.1:25565     # real neoLegacy (needs LCEUpstream finished)

One Session per Vita. Each session owns one upstream connection to the server
and three coroutines:
    client_reader  - Vita -> server  (input, actions, chat, ping)
    upstream_pump  - server -> cache (translate ids, apply filters, update caches)
    tick_loop      - 20 Hz: decide what the Vita gets this tick and write it
Nothing is written to the Vita outside tick_loop (except PONG/KICK), so all
rate limiting and backpressure lives in one place.
"""
from __future__ import annotations

import argparse
import asyncio
import logging
import time
from pathlib import Path

import upstream as up
import vbp
from blockmap import BlockMap
from filters import ChunkStreamer, EntityFilter, FilterConfig, Stats, TrackedEntity

log = logging.getLogger("vbridge")
DEBUG_ROT = False                      # --debug-rot: log other players' rotation as the server reports it
_rot_log_at: dict = {}
TICK_S = 1.0 / vbp.TICK_RATE
HELLO_TIMEOUT_S = 5.0
CLIENT_IDLE_TIMEOUT_S = 15.0


class Session:
    _next_id = 1

    def __init__(self, reader, writer, cfg: FilterConfig, bmap: BlockMap, make_upstream):
        self.id = Session._next_id
        Session._next_id += 1
        self.reader, self.writer = reader, writer
        self.cfg, self.bmap = cfg, bmap
        peer = writer.get_extra_info("peername")
        self.upstream: up.Upstream = make_upstream(peer[0] if peer else None)
        self.stats = Stats()
        self.name = "?"
        self.tick = 0
        self.ack_seq = 0
        self.pos = [0.0, 0.0, 0.0]
        self.rot = [0.0, 0.0]
        self.on_ground = True
        self.health, self.food = 20, 20
        self.eid = 0
        self.teleport_pending = False   # send teleport flag on next PLAYER_STATE
        self.teleport_target = None     # ignore client moves until it reaches this
        self.day_time = -1
        self.time_dirty = False
        self.hotbar, self.hotbar_dirty = [None] * 9, False
        self.pending_events: list = []
        self.view, self.view_dirty = None, False
        self.chat_out: list[str] = []
        self.chunks: ChunkStreamer | None = None
        self.entities = EntityFilter(cfg)
        self.last_client_msg = time.monotonic()
        self.closed = asyncio.Event()

    # ------------------------------------------------------------ lifecycle
    async def run(self) -> None:
        peer = self.writer.get_extra_info("peername")
        try:
            hello = await self._handshake()
            self.name = hello.name or f"vita{self.id}"
            radius = self.cfg.clamp_radius(hello.view_radius)
            self.chunks = ChunkStreamer(self.cfg, radius)
            log.info("[%d] %s from %s, radius %d (requested %d)", self.id, self.name, peer,
                     radius, hello.view_radius)

            await self.upstream.connect(self.name)
            join = await asyncio.wait_for(self._wait_join(), 10.0)
            self.eid, self.pos = join.eid, [join.x, join.y, join.z]
            self._write(vbp.welcome(join.eid, self.tick, join.x, join.y, join.z, radius, join.gamemode))

            tasks = [asyncio.create_task(c) for c in
                     (self._client_reader(), self._upstream_pump(), self._tick_loop())]
            done, pending = await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
            for t in pending:
                t.cancel()
            for t in done:
                if t.exception() and not isinstance(t.exception(), (ConnectionError, asyncio.IncompleteReadError)):
                    log.warning("[%d] task ended: %r", self.id, t.exception())
        except vbp.ProtocolError as e:
            await self._kick(f"protocol error: {e}")
        except asyncio.TimeoutError:
            await self._kick("timed out during login")
        except NotImplementedError as e:
            await self._kick(f"proxy upstream not ready: {e}")
        except ConnectionError as e:
            if self.chunks is not None and str(e):
                await self._kick(str(e))       # e.g. "server login failed: server full"
        except asyncio.IncompleteReadError:
            pass
        finally:
            await self.upstream.close()
            self.writer.close()
            log.info("[%d] %s disconnected. %s", self.id, self.name, self.stats)

    async def _handshake(self) -> vbp.Hello:
        fr = vbp.FrameReader()
        deadline = time.monotonic() + HELLO_TIMEOUT_S
        while True:
            data = await asyncio.wait_for(self.reader.read(4096), max(0.1, deadline - time.monotonic()))
            if not data:
                raise ConnectionError("closed before hello")
            frames = fr.feed(data)
            if frames:
                t, p = frames[0]
                if t != vbp.C_HELLO:
                    raise vbp.ProtocolError("first message must be HELLO")
                hello = vbp.decode_hello(p)
                if hello.version != vbp.VERSION:
                    raise vbp.ProtocolError(f"client protocol v{hello.version}, proxy v{vbp.VERSION}")
                self._frames = fr          # keep any bytes after HELLO
                self._early = frames[1:]
                return hello

    async def _wait_join(self) -> up.JoinOk:
        while True:
            ev = await self.upstream.events.get()
            if isinstance(ev, up.JoinOk):
                return ev
            if isinstance(ev, up.Disconnect):
                raise vbp.ProtocolError(f"server refused: {ev.reason}")
            self._apply_event(ev)          # chunks may arrive before login completes

    # ------------------------------------------------------------ Vita -> server
    async def _client_reader(self) -> None:
        for t, p in self._early:
            await self._handle_client(t, p)
        while True:
            try:
                data = await asyncio.wait_for(self.reader.read(8192), CLIENT_IDLE_TIMEOUT_S)
            except asyncio.TimeoutError:
                await self._kick("no data from client for 15 s")
                return
            if not data:
                return
            self.last_client_msg = time.monotonic()
            for t, p in self._frames.feed(data):
                if not await self._handle_client(t, p):
                    return

    async def _handle_client(self, t: int, p: bytes) -> bool:
        if t == vbp.C_INPUT:
            i = vbp.decode_input(p)
            if self.teleport_target is not None:
                # Ignore moves the Vita sent before it saw the snap; resume once it reports
                # a position near the teleport target.
                tx, ty, tz = self.teleport_target
                if max(abs(i.x - tx), abs(i.y - ty), abs(i.z - tz)) > 1.5:
                    return True
                self.teleport_target = None
            self.ack_seq = i.seq
            self.pos = [i.x, i.y, i.z]
            self.rot = [i.yaw, max(-90.0, min(90.0, i.pitch))]
            self.on_ground = bool(i.on_ground)
            if hasattr(self.upstream, "send_buttons"):
                await self.upstream.send_buttons(i.buttons)
            await self.upstream.send_move(i.x, i.y, i.z, i.yaw, self.rot[1], self.on_ground)
        elif t == vbp.C_ACTION:
            await self.upstream.send_action(vbp.decode_action(p))
        elif t == vbp.C_PING:
            self._write(vbp.pong(int.from_bytes(p[:4], "little"), self.tick))
        elif t == vbp.C_CHAT:
            await self.upstream.send_chat(p[1:1 + p[0]].decode("utf-8", "replace"))
        elif t == vbp.C_BYE:
            return False
        else:
            raise vbp.ProtocolError(f"unknown client message 0x{t:02x}")
        return True

    # ------------------------------------------------------------ server -> cache
    async def _upstream_pump(self) -> None:
        while True:
            ev = await self.upstream.events.get()
            if isinstance(ev, up.Disconnect):
                await self._kick(ev.reason)
                return
            self._apply_event(ev)

    def _apply_event(self, ev) -> None:
        s = self.stats
        if isinstance(ev, up.Particle):
            s.particles_dropped += ev.count
        elif isinstance(ev, up.Sound):
            s.sounds_dropped += 1
        elif isinstance(ev, up.ChunkData):
            self.chunks.store(ev.cx, ev.cz, {sy: self.bmap.section(ids) for sy, ids in ev.sections.items()})
            s.sections_cached += len(ev.sections)
        elif isinstance(ev, up.ChunkUnload):
            self.chunks.forget(ev.cx, ev.cz)
        elif isinstance(ev, up.BlockChange):
            vid = self.bmap.block(ev.block_id)
            self.chunks.set_block(ev.x, ev.y, ev.z, vid)
            if self.chunks.is_loaded(ev.x >> 4, ev.z >> 4):
                self._write(vbp.block_set(ev.x, ev.y, ev.z, vid, ev.meta & 0xFF))
        elif isinstance(ev, up.EntitySpawn):
            self.entities.all[ev.eid] = TrackedEntity(ev.eid, self.bmap.entity(ev.pc_type),
                                                      ev.x, ev.y, ev.z, ev.yaw, ev.pitch)
        elif isinstance(ev, up.EntityItem):
            e = self.entities.all.get(ev.eid)
            if e:
                e.item, e.item_sent = (ev.item_id, ev.damage), False
        elif isinstance(ev, up.EntityMove):
            e = self.entities.all.get(ev.eid)
            if e:
                e.x, e.y, e.z, e.yaw, e.pitch, e.dirty = ev.x, ev.y, ev.z, ev.yaw, ev.pitch, True
                if DEBUG_ROT and e.vita_type == 21 and time.monotonic() - _rot_log_at.get(ev.eid, 0) > 0.5:
                    _rot_log_at[ev.eid] = time.monotonic()
                    log.info("player eid=%d server says yaw=%.1f pitch=%.1f at %.1f %.1f %.1f",
                             ev.eid, ev.yaw, ev.pitch, ev.x, ev.y, ev.z)
        elif isinstance(ev, up.EntityRemove):
            self.entities.all.pop(ev.eid, None)
        elif isinstance(ev, up.PlayerTeleport):
            self.pos, self.rot = [ev.x, ev.y, ev.z], [ev.yaw, ev.pitch]
            self.teleport_pending = True
            self.teleport_target = (ev.x, ev.y, ev.z)
        elif isinstance(ev, up.WorldReset):
            for cx, cz in list(self.chunks.loaded):
                self._write(vbp.chunk_unload(cx, cz))
            self.chunks.loaded.clear()
            self.chunks.cache.clear()
            for eid in list(self.entities.visible):
                self._write(vbp.entity_remove(eid))
            self.entities.visible.clear()
            self.entities.all.clear()
        elif isinstance(ev, up.Health):
            self.health, self.food = ev.health, ev.food
        elif isinstance(ev, up.ContainerView):
            self.view, self.view_dirty = ev, True
        elif isinstance(ev, up.EntityEvent):
            self.pending_events.append((ev.eid, ev.event))
        elif isinstance(ev, up.Hotbar):
            self.hotbar, self.hotbar_dirty = ev.slots, True
        elif isinstance(ev, up.Time):
            self.day_time, self.time_dirty = ev.day_time, True
        elif isinstance(ev, up.Chat):
            self.chat_out.append(ev.text)

    # ------------------------------------------------------------ 20 Hz output
    async def _tick_loop(self) -> None:
        next_t = time.monotonic()
        while True:
            next_t += TICK_S
            delay = next_t - time.monotonic()
            if delay > 0:
                await asyncio.sleep(delay)
            else:
                next_t = time.monotonic()     # fell behind: don't burst to catch up
            self.tick += 1
            self._emit_tick()
            await self.writer.drain()

    def _emit_tick(self) -> None:
        buffered = self.writer.transport.get_write_buffer_size()
        if buffered > self.cfg.hard_buffer_limit:
            raise ConnectionError("client not reading (send buffer over hard limit)")
        congested = buffered > self.cfg.soft_buffer_limit

        tp = self.teleport_pending
        self._write(vbp.player_state(self.tick, self.ack_seq, *self.pos, *self.rot,
                                     self.health, self.food, self.on_ground, teleport=tp))
        self.teleport_pending = False

        if self.view_dirty and self.view is not None:
            v = self.view
            self._write(vbp.container(v.window, v.type, v.title, v.cursor, v.slots))
            self.view_dirty = False
        for eid, event in self.pending_events:
            if eid in self.entities.visible:
                self._write(vbp.entity_event(eid, event))
        self.pending_events.clear()
        if self.hotbar_dirty:
            self._write(vbp.hotbar(self.hotbar))
            self.hotbar_dirty = False
        if self.time_dirty and self.tick % 20 == 0:
            self._write(vbp.time_msg(self.tick, self.day_time))
            self.time_dirty = False
        while self.chat_out:
            self._write(vbp.text(vbp.S_CHAT, self.chat_out.pop(0)))

        spawn, move, remove, skipped = self.entities.plan(*self.pos, self.tick)
        for eid in remove:
            self._write(vbp.entity_remove(eid))
        for e in spawn:
            self._write(vbp.entity_spawn(e.eid, e.vita_type, e.x, e.y, e.z, e.yaw, e.pitch))
            e.item_sent = False
        for eid in self.entities.visible:
            e = self.entities.all.get(eid)
            if e and e.item and not e.item_sent:
                self._write(vbp.entity_item(e.eid, *e.item))
                e.item_sent = True
        if congested:
            self.stats.entity_moves_skipped += len(move) + skipped
        else:
            for e in move:
                self._write(vbp.entity_move(e.eid, self.tick, e.x, e.y, e.z, e.yaw, e.pitch))
            self.stats.entity_moves_sent += len(move)
            self.stats.entity_moves_skipped += skipped

        center = (int(self.pos[0]) >> 4, int(self.pos[2]) >> 4)
        if not congested:
            sends, unloads = self.chunks.plan(center)
            for cx, cz in unloads:
                self._write(vbp.chunk_unload(cx, cz))
            for cx, cz, sy in sends:
                self._write(vbp.chunk_section(cx, cz, sy, self.chunks.cache[(cx, cz)][sy]))
            self.stats.sections_sent += len(sends)
        self.stats.chunks_outside_radius = sum(
            1 for c in self.chunks.cache if not self.chunks.in_radius(c, center, self.chunks.radius))

    # ------------------------------------------------------------ helpers
    def _write(self, data: bytes) -> None:
        self.stats.bytes_sent += len(data)
        self.writer.write(data)

    async def _kick(self, reason: str) -> None:
        log.info("[%d] kick: %s", self.id, reason)
        try:
            self._write(vbp.text(vbp.S_KICK, reason))
            await asyncio.wait_for(self.writer.drain(), 1.0)
        except Exception:
            pass


async def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--listen", default="0.0.0.0")
    ap.add_argument("--port", type=int, default=vbp.DEFAULT_PORT)
    ap.add_argument("--mock", action="store_true", help="use the built-in fake world")
    ap.add_argument("--server", help="neoLegacy dedicated server host:port (default port 25565)")
    ap.add_argument("--net-version", type=int,
                    help="server's MINECRAFT_NET_VERSION; auto-detected from LAN broadcast if omitted")
    ap.add_argument("--large-worlds", choices=["auto", "yes", "no"], default="auto",
                    help="server built with _LARGE_WORLDS packet layouts (auto tries both)")
    ap.add_argument("--proxy-protocol", action="store_true",
                    help="send PROXY v1 headers so the server sees each Vita's real IP "
                         "(needs proxy-protocol=true in server.properties)")
    ap.add_argument("--min-radius", type=int, default=4)
    ap.add_argument("--max-radius", type=int, default=6)
    ap.add_argument("--max-entities", type=int, default=48)
    ap.add_argument("--blockmap", default=str(Path(__file__).with_name("blockmap.json")))
    ap.add_argument("-v", "--verbose", action="store_true")
    ap.add_argument("--debug-rot", action="store_true", help="log the rotation the server reports for other players")
    a = ap.parse_args()
    global DEBUG_ROT
    DEBUG_ROT = a.debug_rot
    logging.basicConfig(level=logging.DEBUG if a.verbose else logging.INFO,
                        format="%(asctime)s %(levelname)s %(message)s")

    if a.mock:
        make_upstream = lambda vita_ip: up.MockUpstream()
    elif a.server:
        import lce_upstream
        host, _, port = a.server.rpartition(":") if ":" in a.server else (a.server, "", "25565")
        net_version = a.net_version
        if net_version is None:
            log.info("detecting server netcode version from LAN broadcast (UDP 25566)...")
            net_version = await lce_upstream.detect_net_version()
            if net_version is None:
                ap.error("could not detect the server's netcode version. Make sure lan-advertise=true "
                         "in server.properties and the server is running, or pass --net-version N")
            log.info("server netcode version: %d", net_version)
        lw = {"auto": None, "yes": True, "no": False}[a.large_worlds]
        pp = a.proxy_protocol
        make_upstream = lambda vita_ip: lce_upstream.LCEUpstream(
            host, int(port), net_version, large_worlds=lw, proxy_protocol_ip=vita_ip if pp else None)
    else:
        ap.error("pass --mock or --server host:port")

    cfg = FilterConfig(min_radius=a.min_radius, max_radius=a.max_radius, max_entities=a.max_entities)
    bmap = BlockMap(a.blockmap)

    async def on_client(reader, writer):
        sock = writer.get_extra_info("socket")
        if sock is not None:
            import socket
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        await Session(reader, writer, cfg, bmap, make_upstream).run()

    server = await asyncio.start_server(on_client, a.listen, a.port)
    log.info("Vita Bridge listening on %s:%d (%s), radius %d-%d", a.listen, a.port,
             "mock world" if a.mock else a.server, cfg.min_radius, cfg.max_radius)
    async with server:
        await server.serve_forever()


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        pass
