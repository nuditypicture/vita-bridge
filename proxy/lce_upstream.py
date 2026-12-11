"""LCEUpstream: logs into a real neoLegacy dedicated server as a normal player and
turns its packet stream into the proxy's normalized events (see upstream.py).

Login sequence (from WinsockNetLayer.cpp / GameNetworkManager.cpp / PendingConnection.cpp):
  1. TCP connect. [optional PROXY v1 header if the server has proxy-protocol=true]
  2. server -> 1 byte smallId (0xFF = rejected + 5 bytes reason)
  3. client -> PreLoginPacket(netcode version, name)
  4. server -> PreLoginPacket (we need its ugcPlayersVersion)
  5. client -> LoginPacket(protocol 79, name, xuid, ugcPlayersVersion, ...)
  6. server -> LoginPacket (first int = our entity id), then chunks, entities...
  7. server -> MovePlayerPacket with our spawn position; client must echo it back.
"""
from __future__ import annotations

import asyncio
import hashlib
import math
import logging
import struct
import time

import lce_protocol as P
import re
from blockmap import VARIANT_SOURCE_IDS, variant_id
_VAR_RE = re.compile(b"[" + b"".join(b"\\x%02x" % i for i in VARIANT_SOURCE_IDS) + b"]")
from upstream import (BlockChange, Chat, ChunkData, ChunkUnload, Disconnect, ContainerView, EntityEvent, EntityItem, EntityMove, Hotbar,
                      EntityRemove, EntitySpawn, Health, JoinOk, Particle, PlayerTeleport,
                      Sound, Time, Upstream, WorldReset)

log = logging.getLogger("vbridge.lce")

CHAT_TEMPLATES = {7: "{0} left the game", 8: "{0} joined the game", 9: "{0} was kicked"}


def xuid_for(name: str) -> int:
    """Stable, non-zero 63-bit id per player name (the server rejects duplicate XUIDs)."""
    v = int.from_bytes(hashlib.sha1(("vita-bridge:" + name).encode()).digest()[:8], "big")
    return (v & 0x7FFFFFFFFFFFFFFF) or 1


class LoginFailed(Exception):
    def __init__(self, reason: str, layout_suspect: bool = False):
        super().__init__(reason)
        self.layout_suspect = layout_suspect


class LCEUpstream(Upstream):
    # Learned once per proxy process: does this server build use _LARGE_WORLDS layouts?
    large_worlds_known: bool | None = None

    def __init__(self, host: str, port: int, net_version: int, proxy_protocol_ip: str | None = None,
                 large_worlds: bool | None = None) -> None:
        super().__init__()
        self.host, self.port = host, port
        self.net_version = net_version
        self.proxy_ip = proxy_protocol_ip
        self.forced_lw = large_worlds
        self._w: asyncio.StreamWriter | None = None
        self._task: asyncio.Task | None = None
        self._ents: dict[int, list] = {}
        self._players: set[int] = set()
        self._wins: dict[int, list] = {}
        self._cursor = None
        self._open_id = None
        self._open_type = 0
        self._open_title = ""
        self._uid = 0
        self._moved_at: dict[int, float] = {}
        self._my_eid = -1
        self._level_idx = 0
        self._joined = False
        self._pos = (0.0, 0.0, 0.0)
        self._dead_since = 0.0
        self._early: list = []
        self._gamemode = 0
        self.stats = {"packets": 0, "bytes": 0, "unknown": 0}

    # ---------------------------------------------------------------- public API
    async def connect(self, username: str) -> None:
        if self.forced_lw is not None:
            order = [self.forced_lw]
        elif LCEUpstream.large_worlds_known is not None:
            order = [LCEUpstream.large_worlds_known]
        else:
            order = [True, False]
        last = None
        for lw in order:
            try:
                await self._login(username, lw)
                LCEUpstream.large_worlds_known = lw
                log.info("logged in %s (large_worlds=%s)", username, lw)
                return
            except LoginFailed as e:
                last = e
                await self._close_socket()
                if not e.layout_suspect:
                    break
                log.info("login with large_worlds=%s failed (%s), trying the other layout", lw, e)
                await asyncio.sleep(0.5)
        raise ConnectionError(f"server login failed: {last}")

    async def send_move(self, x, y, z, yaw, pitch, on_ground) -> None:
        self._pos = (x, y, z)
        await self._send(P.pkt_move_posrot(x, y, z, yaw, pitch, on_ground))

    async def _emit_view(self) -> None:
        cid = self._open_id
        if cid is None:
            return
        if cid == 0:
            await self._emit(ContainerView(0, 254, "Inventory", list(self._wins.get(0, [])), self._cursor))
        else:
            await self._emit(ContainerView(cid, self._open_type, self._open_title, list(self._wins.get(cid, [])), self._cursor))

    async def send_buttons(self, buttons: int) -> None:
        """Tell the server when sprint/sneak change, otherwise it sees us moving too fast and snaps us back."""
        prev = getattr(self, "_buttons", 0)
        self._buttons = buttons
        if self._my_eid < 0:
            return
        for bit, start, stop in ((4, 4, 5), (2, 1, 2)):
            if (buttons ^ prev) & bit:
                await self._send(P.pkt_player_command(self._my_eid, start if buttons & bit else stop))

    async def send_action(self, a) -> None:
        if a.type == 0:      # DIG_START
            await self._send(P.pkt_player_action(0, a.x, a.y, a.z, a.face))
        elif a.type == 1:    # DIG_CANCEL
            await self._send(P.pkt_player_action(1, a.x, a.y, a.z, a.face))
        elif a.type == 2:    # DIG_FINISH (instant in creative; survival needs START first + time)
            await self._send(P.pkt_player_action(0, a.x, a.y, a.z, a.face))
            await self._send(P.pkt_player_action(2, a.x, a.y, a.z, a.face))
        elif a.type == 3:    # PLACE / use
            await self._send(P.pkt_animate_swing(self._my_eid))
            await self._send(P.pkt_use_item(a.x, a.y, a.z, a.face))
        elif a.type == 4:
            await self._send(P.pkt_carried(a.slot))
        elif a.type == 8:    # CLICK a container slot: x = slot, slot field = button, face = mode
            cid = self._open_id
            if cid is None:
                return
            w = self._wins.get(cid, [])
            item = w[a.x] if 0 <= a.x < len(w) else None
            self._uid = (self._uid + 1) & 0x7FFF
            await self._send(P.pkt_container_click(cid, a.x, a.slot, self._uid, a.face, item))
        elif a.type == 9:    # CLOSE the open container
            if self._open_id is not None:
                await self._send(P.pkt_container_close(self._open_id))
                self._open_id = None
        elif a.type == 10:   # OPEN the player inventory (the server never announces window 0)
            self._open_id, self._open_type, self._open_title = 0, 254, "Inventory"
            await self._emit_view()
        elif a.type == 11:   # USE the held item in the air (eat, throw, drink)
            await self._send(P.pkt_use_item(-1, 255, -1, 255))
        elif a.type == 7:    # ATTACK entity (a.x = target id)
            await self._send(P.pkt_animate_swing(self._my_eid))
            await self._send(P.pkt_use_entity(self._my_eid, a.x, 1))
        elif a.type == 6:    # DROP (slot 0 = one item, 1 = whole stack)
            await self._send(P.pkt_player_action(3 if a.slot else 4, 0, 0, 0, 0))
        elif a.type == 5:    # RESPAWN
            await self._send(P.pkt_client_command(1))

    async def send_chat(self, text: str) -> None:
        await self._send(P.pkt_chat(text))

    async def close(self) -> None:
        if self._task:
            self._task.cancel()
        try:
            await self._send(P.pkt_disconnect())
        except Exception:
            pass
        await self._close_socket()

    # ---------------------------------------------------------------- login
    async def _login(self, name: str, lw: bool) -> None:
        self._ctx = P.Ctx(lw)
        self._buf = bytearray()
        self._early = []
        try:
            r, self._w = await asyncio.wait_for(asyncio.open_connection(self.host, self.port), 6)
        except (OSError, asyncio.TimeoutError) as e:
            raise LoginFailed(f"cannot reach {self.host}:{self.port} ({e})")
        self._r = r
        sock = self._w.get_extra_info("socket")
        if sock is not None:
            import socket
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        if self.proxy_ip:
            lip, lport = sock.getsockname()[:2]
            self._w.write(f"PROXY TCP4 {self.proxy_ip} {lip} 1 {lport}\r\n".encode())

        try:
            sid = (await asyncio.wait_for(r.readexactly(1), 6))[0]
        except (asyncio.IncompleteReadError, asyncio.TimeoutError, OSError):
            raise LoginFailed("server closed the connection before assigning a slot "
                              "(game not ready, rate-limited, or not a neoLegacy server)")
        if sid == P.SMALLID_REJECT:
            rej = await r.readexactly(5)
            raise LoginFailed("server rejected: " + P.reason_text(struct.unpack(">i", rej[1:])[0]))

        await self._send(P.pkt_prelogin(name, self.net_version))
        pre = await self._expect("prelogin", lw)
        await self._send(P.pkt_login(name, xuid_for(name), pre[3], lw))
        login = await self._expect("login", lw)
        self._my_eid = login[1]
        self._set_dimension(login[3])
        log.info("server accepted login: entity %d, dimension %d, gamemode %d",
                 login[1], login[3], login[2])
        self._gamemode = login[2]
        self._task = asyncio.create_task(self._read_loop())

    async def _expect(self, kind: str, lw: bool):
        """Read until an event of `kind` arrives; buffer everything else for later."""
        deadline = time.monotonic() + 10
        while True:
            for ev in self._parse_available():
                if ev[0] == kind:
                    return ev
                if ev[0] == "disconnect":
                    code = ev[1]
                    raise LoginFailed("server disconnected: " + P.reason_text(code),
                                      layout_suspect=code in (11, 15))
                self._early.append(ev)
            if time.monotonic() > deadline:
                raise LoginFailed(f"timed out waiting for {kind}", layout_suspect=True)
            try:
                await asyncio.wait_for(self._read_frame(), deadline - time.monotonic())
            except P.Desync as e:
                raise LoginFailed(f"could not parse server data ({e})", layout_suspect=True)
            except (asyncio.IncompleteReadError, ConnectionError, asyncio.TimeoutError):
                raise LoginFailed(f"connection closed while waiting for {kind}", layout_suspect=True)

    # ---------------------------------------------------------------- stream
    async def _read_frame(self) -> None:
        hdr = await self._r.readexactly(4)
        n = struct.unpack(">I", hdr)[0]
        if n == 0 or n > P.MAX_FRAME:
            raise P.Desync(f"bad frame length {n}")
        self._buf += await self._r.readexactly(n)
        self.stats["bytes"] += n + 4

    def _parse_available(self) -> list:
        out, pos, buf = [], 0, self._buf
        while pos < len(buf):
            try:
                pid, ev, pos2 = P.parse_one(buf, pos, self._ctx)
            except P.Incomplete:
                break
            pos = pos2
            self.stats["packets"] += 1
            if ev is not None:
                out.append(ev)
        if pos:
            del buf[:pos]
        return out

    async def _send(self, pkt: bytes) -> None:
        if self._w is None:
            return
        self._w.write(P.frame(pkt))
        await self._w.drain()

    async def _close_socket(self) -> None:
        if self._w:
            try:
                self._w.close()
            except Exception:
                pass
        self._w = None

    async def _read_loop(self) -> None:
        early, self._early = self._early, []
        try:
            for ev in early:
                await self._handle(ev)
            while True:
                for ev in self._parse_available():
                    await self._handle(ev)
                await self._read_frame()
        except P.Desync as e:
            log.error("protocol desync: %s (last bytes: %s)", e, bytes(self._buf[:32]).hex())
            await self.events.put(Disconnect(f"proxy could not parse server data: {e}"))
        except (asyncio.IncompleteReadError, ConnectionError, OSError):
            await self.events.put(Disconnect("server closed the connection"))
        except asyncio.CancelledError:
            pass

    # ---------------------------------------------------------------- events
    def _set_dimension(self, dim: int) -> None:
        self._level_idx = {0: 0, -1: 1, 1: 2}.get(dim, 0)

    async def _emit(self, ev) -> None:
        await self.events.put(ev)

    async def _handle(self, ev) -> None:
        kind = ev[0]
        if kind == "keepalive":
            await self._send(P.pkt_keepalive(ev[1]))
        elif kind == "teleport":
            await self._on_teleport(ev)
        elif kind == "region":
            await self._on_region(ev)
        elif kind == "tiles":
            if ev[1] in (-1, self._level_idx):
                for x, y, z, b, d in ev[2]:
                    await self._emit(BlockChange(x, y, z, variant_id(b, d), d))
        elif kind == "unload":
            await self._emit(ChunkUnload(ev[1], ev[2]))
        elif kind == "spawn":
            _, eid, t, x, y, z, yaw, pitch, _name = ev
            if eid == self._my_eid:
                return
            self._ents[eid] = [x, y, z, yaw, pitch]
            if t == 2000:
                self._players.add(eid)
            await self._emit(EntitySpawn(eid, t, x, y, z, yaw, pitch))
        elif kind == "rel":
            e = self._ents.get(ev[1])
            if e:
                e[0] += ev[2]; e[1] += ev[3]; e[2] += ev[4]
                if ev[5] is not None: e[3] = ev[5]
                if ev[6] is not None: e[4] = ev[6]
                if ev[1] not in self._players and (ev[2] * ev[2] + ev[4] * ev[4]) > 0.0009:
                    # mobs walk facing where they go; the server's body yaw for them is unreliable here
                    e[3] = math.degrees(math.atan2(-ev[2], ev[4]))
                    self._moved_at[ev[1]] = time.monotonic()
                await self._emit(EntityMove(ev[1], *e))
        elif kind in ("slot", "content"):
            cid = ev[1]
            if kind == "content":
                self._wins[cid] = list(ev[2])
            elif cid == -1:
                self._cursor = ev[3]
            else:
                w = self._wins.setdefault(cid, [])
                while len(w) <= ev[2]:
                    w.append(None)
                w[ev[2]] = ev[3] if ev[3] else None
            if cid == 0:   # hotbar = slots 36..44 of the player inventory window
                w0 = self._wins.get(0, [])
                await self._emit(Hotbar([w0[36 + i] if 36 + i < len(w0) else None for i in range(9)]))
            if self._open_id is not None and cid in (self._open_id, -1):
                await self._emit_view()
        elif kind == "open":
            self._open_id, self._open_type, self._open_title = ev[1], ev[2], ev[4]
            self._wins[ev[1]] = []
            await self._emit_view()
        elif kind == "close":
            if ev[1] == self._open_id:
                self._open_id = None
                await self._emit(ContainerView(ev[1], 255, "", [], None))
        elif kind == "ack":
            if not ev[3]:       # server rejected a click: acknowledge so it resyncs the slots
                await self._send(P.pkt_container_ack(ev[1], ev[2], True))
        elif kind == "event":
            if ev[1] in self._ents and ev[2] in (2, 3):
                await self._emit(EntityEvent(ev[1], ev[2]))
        elif kind == "edata":
            it = ev[2].get(10)          # dropped item entities keep their ItemInstance in data slot 10
            if it and ev[1] in self._ents:
                await self._emit(EntityItem(ev[1], it[0], it[2]))
        elif kind == "head":
            # Players: the head-yaw packet is the live look direction; turn the body with it.
            e = self._ents.get(ev[1])
            if e and (ev[1] in self._players or time.monotonic() - self._moved_at.get(ev[1], 0.0) > 0.6):
                e[3] = ev[2]       # players always; mobs only while standing still (then they look around)
                await self._emit(EntityMove(ev[1], *e))
        elif kind == "abs":
            e = self._ents.get(ev[1])
            if e:
                e[:] = list(ev[2:7])
                await self._emit(EntityMove(ev[1], *e))
        elif kind == "remove":
            for eid in ev[1]:
                self._players.discard(eid)
                if self._ents.pop(eid, None) is not None:
                    await self._emit(EntityRemove(eid))
        elif kind == "health":
            health, food = ev[1], ev[2]
            await self._emit(Health(max(0, int(math.ceil(health))) if health > 0 else 0, max(0, int(food))))
            if health <= 0 and not self._dead_since:
                self._dead_since = time.monotonic()
                await self._emit(Chat("You died! Respawning..."))
                asyncio.get_running_loop().call_later(2.0, lambda: asyncio.ensure_future(
                    self._send(P.pkt_respawn())))
            elif health > 0:
                self._dead_since = 0.0
        elif kind == "respawn":
            self._set_dimension(ev[1])
            self._my_eid = ev[3] if ev[3] else self._my_eid
            self._ents.clear(); self._players.clear()
            await self._emit(WorldReset())
        elif kind == "time":
            await self._emit(Time(ev[2] % 24000))
        elif kind == "chat":
            _, mtype, strings, ints = ev
            if mtype == 0 and strings:
                text = strings[0]
            elif mtype in CHAT_TEMPLATES and strings:
                text = CHAT_TEMPLATES[mtype].format(*strings)
            else:
                return      # localised system message the Vita has no strings for
            await self._emit(Chat(text))
        elif kind == "particle":
            await self._emit(Particle(0, ev[1]))
        elif kind == "sound":
            await self._emit(Sound(0))
        elif kind == "disconnect":
            await self._emit(Disconnect("server: " + P.reason_text(ev[1])))

    async def _on_teleport(self, ev) -> None:
        _, x, y, yv, z, yaw, pitch, ground = ev
        px, py, pz = self._pos
        if x is not None:
            # Server sends (y, yView) = (eye, feet) or the reverse depending on direction;
            # the lower of the two is always the feet position.
            px, py, pz = x, min(y, yv), z
        yaw = 0.0 if yaw is None else yaw
        pitch = 0.0 if pitch is None else pitch
        self._pos = (px, py, pz)
        # The real client echoes every server move straight back (ClientConnection::handleMovePlayer).
        await self._send(P.pkt_move_posrot(px, py, pz, yaw, pitch, ground))
        if not self._joined:
            self._joined = True
            await self._emit(JoinOk(self._my_eid, px, py, pz, self._gamemode))
        else:
            await self._emit(PlayerTeleport(px, py, pz, yaw, pitch))

    @staticmethod
    def _apply_variants(blocks: bytearray, raw: bytes, n: int, ys: int) -> None:
        """Fold metadata nibbles into variant ids. The nibbles are NOT reordered like the blocks:
        for each (x, z) column, ys/2 bytes, low nibble = even y (SparseDataStorage::getDataRegion);
        y < 128 and y >= 128 are two separate passes over all columns."""
        lower = min(128, ys)
        upper = ys - lower
        up_base = n + 256 * (lower // 2)
        for m in _VAR_RE.finditer(bytes(blocks)):
            i = m.start()
            y, z, x = i >> 8, (i >> 4) & 15, i & 15
            col = x * 16 + z
            if y < 128:
                k = n + col * (lower // 2) + (y >> 1)
            else:
                k = up_base + col * (upper // 2) + ((y - 128) >> 1)
            if k >= len(raw):
                continue
            meta = (raw[k] >> 4) if (y & 1) else (raw[k] & 15)
            blocks[i] = variant_id(blocks[i], meta)

    async def _on_region(self, ev) -> None:
        _, x, y, z, xs, ys, zs, full, level_idx, comp = ev
        if level_idx != self._level_idx:
            return
        if full:
            cx, cz = x >> 4, z >> 4
            if ys == 0 or not comp:
                await self._emit(ChunkData(cx, cz, {}))
                return
            n = 16 * ys * 16
            raw = P.decompress_chunk(comp, n * 5 // 2 + 256)
            blocks = bytearray(raw[:n])              # already YZX: (y*16 + z)*16 + x
            self._apply_variants(blocks, raw, n, ys)
            sections = {}
            for sy in range((ys + 15) // 16):
                sec = blocks[sy * 4096:(sy + 1) * 4096]
                if len(sec) < 4096:
                    sec = sec + bytes(4096 - len(sec))
                if sec.count(0) != 4096:
                    sections[sy] = sec
            await self._emit(ChunkData(cx, cz, sections))
            return
        # Partial region: Level::getBlocksAndData(includeLighting=false) layout
        if not comp:
            return
        raw = P.decompress_chunk(comp, xs * ys * zs * 5 // 2)
        y0, y1 = max(y, 0), min(y + ys, 256)
        p = 0
        for xc in range(x >> 4, ((x + xs - 1) >> 4) + 1):
            x0, x1 = max(x - xc * 16, 0), min(x + xs - xc * 16, 16)
            for zc in range(z >> 4, ((z + zs - 1) >> 4) + 1):
                z0, z1 = max(z - zc * 16, 0), min(z + zs - zc * 16, 16)
                ranges = []
                if y0 < 128:
                    ranges.append((y0, min(128, y1)))
                if y1 > 128:
                    ranges.append((max(y0, 128), y1))
                for ya, yb in ranges:
                    for bx in range(x0, x1):
                        for bz in range(z0, z1):
                            for by in range(ya, yb):
                                if p >= len(raw):
                                    return
                                await self._emit(BlockChange(xc * 16 + bx, by, zc * 16 + bz, raw[p]))
                                p += 1
                for ya, yb in ranges:            # data nibbles: skipped, only advance
                    p += (x1 - x0) * (z1 - z0) * ((yb - ya) // 2)


async def detect_net_version(timeout: float = 4.0) -> int | None:
    """Listen for the server's LAN broadcast (UDP 25566) and read its netcode version.
    Works when server.properties has lan-advertise=true and the proxy is on the same LAN."""
    import socket
    loop = asyncio.get_running_loop()
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    try:
        s.bind(("", 25566))
    except OSError:
        return None
    s.setblocking(False)
    try:
        end = loop.time() + timeout
        while loop.time() < end:
            try:
                data = await asyncio.wait_for(loop.sock_recv(s, 512), end - loop.time())
            except asyncio.TimeoutError:
                break
            if len(data) >= 6 and struct.unpack_from("<I", data, 0)[0] == 0x4D434C4E:
                return struct.unpack_from("<H", data, 4)[0]
    finally:
        s.close()
    return None
