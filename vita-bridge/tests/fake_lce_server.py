#!/usr/bin/env python3
"""Fake neoLegacy dedicated server for testing the proxy without Windows.

Writes every packet exactly the way the neoLegacy C++ write() functions do
(see proxy/lce_protocol.py for the source files), including:
  * WinsockNetLayer transport: smallId byte, then u32-length frames. Frames are
    split at RANDOM byte offsets so packets straddle frames, like the real thing.
  * strict LoginPacket parsing, so a proxy using the wrong _LARGE_WORLDS layout
    is rejected (tests the proxy's auto-fallback)
  * full chunks in LevelChunk::getReorderedBlocksAndData layout, zlib + 4J RLE
  * a broad mix of packets the proxy must skip correctly (items with NBT,
    entity metadata, skins, teams, scores, particles, sounds, explosions...)

    python3 fake_lce_server.py --port 25599 --net-version 560 [--large-worlds]
"""
from __future__ import annotations

import argparse
import asyncio
import math
import os
import random
import struct
import sys
import zlib

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "proxy"))
from lce_protocol import Reader, Writer, frame, rle_encode, Incomplete  # noqa: E402

A = None
STATS = {"logins": 0, "rejected_layout": 0, "keepalive_ok": 0, "moves": 0, "teleport_echo": 0,
         "digs": 0, "places": 0, "chats": 0, "max_move_dist": 0.0}


def height(x, z):
    return 62 + int(5 * math.sin(x / 19.0) + 4 * math.cos(z / 13.0))


def full_chunk(cx, cz, lw: bool) -> bytes:
    hs = [[height(cx * 16 + x, cz * 16 + z) for x in range(16)] for z in range(16)]
    ys = max(max(r) for r in hs) + 2           # highest non-empty + 1 (like getHighestNonEmptyY)
    n = 16 * ys * 16
    blocks = bytearray(n)
    for y in range(ys):
        for z in range(16):
            for x in range(16):
                h = hs[z][x]
                b = 7 if y == 0 else 1 if y < h - 3 else 3 if y < h else 2 if y == h else 0
                if y == h + 1 and (x * 3 + z * 5 + cx) % 13 == 0:
                    b = 31                     # tall grass
                if y == h + 1 and (x + z * 7 + cz) % 29 == 0:
                    b = 50                     # torch
                blocks[(y * 16 + z) * 16 + x] = b
    data = bytes(n // 2) + bytes(n // 2) + bytes([0xF0]) * (n // 2)   # meta, blocklight, skylight
    raw = bytes(blocks) + data + bytes(256)    # + biomes
    comp = zlib.compress(rle_encode(raw))
    w = Writer().ubyte(51).byte(0x01).int(cx * 16).short(0).int(cz * 16)
    w.ubyte(15).ubyte(ys - 1).ubyte(15)
    w.int(len(comp) | (0 << 30)).raw(comp)
    return w.done()


def partial_region(x, y, z, xs, ys, zs, tile) -> bytes:
    """Level::getBlocksAndData(includeLighting=false) for a region inside one chunk, y < 128."""
    blocks = bytes([tile]) * (xs * ys * zs)        # x, z, y order
    data = bytes(xs * zs * (ys // 2))
    comp = zlib.compress(rle_encode(blocks + data))
    w = Writer().ubyte(51).byte(0).int(x).short(y).int(z).ubyte(xs - 1).ubyte(ys - 1).ubyte(zs - 1)
    w.int(len(comp)).raw(comp)
    return w.done()


def item(w: Writer, item_id=1, count=64, dmg=0, nbt=True):
    w.short(item_id).byte(count).short(dmg)
    if nbt:
        blob = zlib.compress(b"\x0a\x00\x00\x00")
        w.short(len(blob)).raw(blob)
    else:
        w.short(-1)


def entity_data(w: Writer):
    w.byte((0 << 5) | 0).byte(0)                  # byte flags
    w.byte((1 << 5) | 1).short(300)               # short air
    w.byte((4 << 5) | 2).utf("Steve")             # string name
    w.byte((3 << 5) | 6).float(20.0)              # float health
    w.byte((5 << 5) | 10); item(w)                # item
    w.byte((7 << 5) | 11).float(0).float(1).float(2)   # rotations
    w.byte(0x7F)


def pos3(w: Writer, lw, x, y, z):
    if lw:
        w.int(int(x * 32)).int(int(y * 32)).int(int(z * 32))
    else:
        w.short(int(x * 32)).short(int(y * 32)).short(int(z * 32))


def noise_packets(lw) -> list[bytes]:
    """One of everything the proxy must parse and (mostly) throw away."""
    p = []
    w = Writer().ubyte(5).int(7).short(0); item(w); p.append(w.done())          # SetEquippedItem
    p.append(Writer().ubyte(4).long(1000).long(6000).done())                    # SetTime
    p.append(Writer().ubyte(6).int(8).int(70).int(8).done())                    # SetSpawnPosition
    p.append(Writer().ubyte(8).float(20).short(20).float(5).byte(0).done())     # SetHealth
    p.append(Writer().ubyte(202).byte(0x0F).float(0.05).float(0.1).done())      # Abilities
    p.append(Writer().ubyte(201).byte(3).short(2).int(0).int(42).done())        # PlayerInfo
    w = Writer().ubyte(104).byte(0).short(3); item(w); w.short(-1); item(w, 276, 1, 5, False)
    p.append(w.done())                                                           # ContainerSetContent
    w = Writer().ubyte(103).byte(0).short(36); item(w); p.append(w.done())       # SetSlot
    p.append(Writer().ubyte(44).int(42).int(1).short(0).double(20).short(1).int(5).double(1.5).byte(0).done())
    p.append(Writer().ubyte(206).utf("kills").utf("Kills").byte(0).done())      # SetObjective
    p.append(Writer().ubyte(207).utf("Steve").byte(0).utf("kills").int(3).done())
    p.append(Writer().ubyte(207).utf("Alex").byte(1).done())                    # score remove
    p.append(Writer().ubyte(208).byte(1).utf("kills").done())
    w = Writer().ubyte(209).utf("red").byte(0).utf("Red").utf("[R]").utf("").byte(1).short(2).utf("A").utf("B")
    p.append(w.done())                                                           # Team ADD
    p.append(Writer().ubyte(250).utf("MC|Brand").short(4).raw(b"neo!").done()) # CustomPayload
    p.append(Writer().ubyte(154).short(5).raw(b"skin1").short(3).raw(b"abc").done())  # Texture (jutf)
    w = Writer().ubyte(160).short(3).raw(b"geo").int(9).short(2).raw(b"xy").int(0).short(1)
    w.short(0).raw(bytes(44)).short(1).short(0).float(0).float(0)
    p.append(w.done())                                                           # TextureAndGeometry
    p.append(Writer().ubyte(161).int(5).int(9).short(1).raw(b"z").done())
    p.append(Writer().ubyte(157).int(5).byte(0).short(2).raw(b"ab").done())
    p.append(Writer().ubyte(158).int(1).utf("msg").int(2).byte(0).int(0).int(3).raw(b"xyz").done())
    p.append(Writer().ubyte(200).int(5).int(2).raw(b"..").done())               # AwardStat
    p.append(Writer().ubyte(155).int(-8).int(8).int(-8).int(8).done())          # VisibilityArea
    p.append(Writer().ubyte(153).ubyte(1).int(0).done())
    p.append(Writer().ubyte(70).byte(1).byte(0).done())
    p.append(Writer().ubyte(43).float(0.5).short(3).short(40).done())
    p.append(Writer().ubyte(100).ubyte(1).ubyte(11).ubyte(2).bool(True).int(77).utf("Horse").done())
    p.append(Writer().ubyte(131).short(358).short(0).short(3).raw(b"map").done())
    w = Writer().ubyte(130).int(1).short(70).int(1).bool(True).bool(False)
    for s in ("a", "b", "", "d"):
        w.utf(s)
    p.append(w.done())
    blob = zlib.compress(b"tag")
    p.append(Writer().ubyte(132).int(1).short(70).int(1).byte(1).short(len(blob)).raw(blob).done())
    p.append(Writer().ubyte(3).short(0).short(1 << 4).utf("[server] hello from fake neoLegacy").done())
    p.append(Writer().ubyte(3).short(8).short(1 << 4).utf("Alex").done())      # Alex joined
    p.append(Writer().ubyte(3).short(12).short(0).done())                       # localised, skipped
    return p


class Client:
    def __init__(self, r, w):
        self.r, self.w = r, w
        self.out = bytearray()
        self.buf = bytearray()
        self.name = "?"
        self.ka_pending = None
        self.mobs = {}
        self.spawn = (8.5, height(8, 8) + 1.0, 8.5)

    def send(self, pkt: bytes):
        self.out += pkt

    async def flush(self):
        # split at random points so packets straddle frames
        data, self.out = bytes(self.out), bytearray()
        i = 0
        while i < len(data):
            n = random.randint(1, 3000)
            self.w.write(frame(data[i:i + n]))
            i += n
        await self.w.drain()

    async def read_frame(self):
        n = struct.unpack(">I", await self.r.readexactly(4))[0]
        self.buf += await self.r.readexactly(n)

    async def run(self):
        self.w.write(bytes([5]))                                   # smallId
        await self.w.drain()
        lw = A.large_worlds
        # ---- PreLogin
        await self.read_frame()
        rd = Reader(self.buf)
        assert rd.ubyte() == 2, "expected PreLogin"
        ver = rd.short(); self.name = rd.utf()
        rd.byte(); rd.int(); cnt = rd.ubyte(); [rd.uid() for _ in range(cnt)]; rd.raw(14); rd.int(); rd.byte(); rd.int()
        del self.buf[:rd.p]
        if ver != A.net_version:
            self.send(Writer().ubyte(255).int(13 if ver > A.net_version else 14).done())
            await self.flush(); return
        w = Writer().ubyte(2).short(A.net_version).utf("-").byte(0).int(7).byte(1).long(99)
        w.raw(b"FakeWorld\0\0\0\0\0").int(0).byte(0).int(0)
        self.send(w.done()); await self.flush()
        # ---- Login (strict, like the real server reading the wrong layout)
        while True:
            try:
                rd = Reader(self.buf)
                assert rd.ubyte() == 1
                proto = rd.int(); rd.utf(); rd.utf(); rd.long(); rd.int(); rd.byte(); rd.byte(); rd.byte()
                xuid = rd.uid(); rd.uid(); rd.bool(); ugc = rd.int(); rd.byte(); rd.int(); rd.byte()
                rd.int(); rd.int(); rd.bool(); rd.bool(); rd.int()
                if lw:
                    rd.short(); rd.ubyte()
                break
            except Incomplete:
                try:
                    await asyncio.wait_for(self.read_frame(), 2)
                except asyncio.TimeoutError:
                    STATS["rejected_layout"] += 1
                    self.send(Writer().ubyte(255).int(15).done()); await self.flush(); return
        if rd.p != len(self.buf) or proto != 79 or ugc != 7 or xuid == 0:
            STATS["rejected_layout"] += 1
            self.send(Writer().ubyte(255).int(15).done()); await self.flush(); return
        del self.buf[:rd.p]
        STATS["logins"] += 1
        w = Writer().ubyte(1).int(42).utf(self.name).utf("default").long(1234).int(1)
        w.byte(0).byte(128).byte(8).long(0).long(0).bool(False).int(7).byte(2).int(0).byte(0)
        w.int(0).int(0).bool(False).bool(True).int(0)
        if lw:
            w.short(320).ubyte(8)
        self.send(w.done())
        for pk in noise_packets(lw):
            self.send(pk)
        for dx in range(-8, 9):
            for dz in range(-8, 9):
                self.send(Writer().ubyte(50).int(dx).int(dz).ubyte(1).done())
                self.send(full_chunk(dx, dz, lw))
        x, y, z = self.spawn
        self.send(Writer().ubyte(13).double(x).double(y + 1.62).double(y).double(z)
                  .float(0).float(0).ubyte(1).done())             # spawn teleport (eye, feet)
        # mobs + a player
        for i in range(30):
            eid = 500 + i
            mx, mz = 8 + math.cos(i) * (5 + i), 8 + math.sin(i) * (5 + i)
            self.mobs[eid] = [mx, height(int(mx), int(mz)) + 1, mz]
            w = Writer().ubyte(24).int(eid).ubyte([50, 51, 54, 90, 91, 92, 93][i % 7])
            pos3(w, lw, *self.mobs[eid]); w.byte(0).byte(0).byte(0).short(0).short(0).short(0)
            entity_data(w); self.send(w.done())
        w = Writer().ubyte(20).int(77).utf("Alex").int(10 * 32).int(70 * 32).int(10 * 32).byte(0).byte(0).byte(0)
        w.short(0).long(5).long(5).byte(1).int(0).int(0).int(0); entity_data(w); self.send(w.done())
        w = Writer().ubyte(23).int(88).byte(2); pos3(w, lw, 9, 70, 9); w.byte(0).byte(0).int(1).short(1).short(2).short(3)
        self.send(w.done())                                          # dropped item with motion
        await self.flush()

        reader = asyncio.create_task(self.reader_loop())
        tick = 0
        try:
            while not reader.done():
                await asyncio.sleep(0.05)
                tick += 1
                if tick % 20 == 0:
                    if self.ka_pending is not None:
                        print("FAKE: keepalive not answered!", flush=True)
                    self.ka_pending = tick
                    self.send(Writer().ubyte(0).int(tick).done())
                    self.send(Writer().ubyte(4).long(tick).long(6000 + tick).done())
                for i, (eid, m) in enumerate(self.mobs.items()):
                    if (tick + i) % 3:
                        continue
                    k = i % 4
                    if k == 0:   self.send(Writer().ubyte(31).int(eid).byte(2).byte(0).byte(-1).done())
                    elif k == 1: self.send(Writer().ubyte(163).int(eid).short(0).byte((1 << 4) | (0xF & -2)).done())
                    elif k == 2: self.send(Writer().ubyte(165).int(eid).short(64).short((1 << 11) | (2 << 5) | 3).done())
                    else:        self.send(Writer().ubyte(33).int(eid).byte(1).byte(0).byte(1).byte(10).byte(0).done())
                for _ in range(4):
                    w = Writer().ubyte(63).utf("smoke")
                    for v in (8, 70, 8, .5, .5, .5, .1):
                        w.float(v)
                    self.send(w.int(10).done())
                self.send(Writer().ubyte(62).int(3).int(8).int(70).int(8).float(1).float(1).done())
                self.send(Writer().ubyte(61).int(2001).int(8).ubyte(70).int(8).int(0).bool(False).done())
                if tick == 30:
                    tx, ty, tz = 3, height(3, 3) + 1, 3
                    if lw:
                        self.send(Writer().ubyte(53).int(tx).ubyte(ty).int(tz).short(57).ubyte(0).done())
                    else:
                        self.send(Writer().ubyte(53).int(((tx & 0x3FF) << 22) | (ty << 14) | ((tz & 0x3FF) << 4)).short(57).byte(0).done())
                    w = Writer().ubyte(52)
                    (w.short(0).short(0)) if lw else (w.byte(0).byte(0))
                    w.byte(0x80 | 2)                                  # dataAllZero, 2 changes
                    w.short((4 << 12) | (4 << 8) | 0x80).byte(80).ubyte(41)
                    w.short((5 << 12) | (4 << 8)).byte(80)
                    self.send(w.done())
                    self.send(partial_region(12, 66, 12, 2, 4, 2, 89))
                    self.send(Writer().ubyte(60).bool(False).double(-20).double(64).double(-20).float(3)
                              .int(2).byte(0).byte(0).byte(0).byte(1).byte(0).byte(0)
                              .float(0).float(0).float(0).done())
                    self.send(Writer().ubyte(29).byte(1).int(529).done())
                    self.send(Writer().ubyte(22).int(88).int(42).done())
                    w = Writer().ubyte(34).int(77); pos3(w, lw, 12, 70, 12); w.byte(64).byte(0)
                    self.send(w.done())
                if tick == 60:   # server-side correction teleport
                    self.send(Writer().ubyte(13).double(x).double(y + 1.62).double(y).double(z)
                              .float(90).float(0).ubyte(1).done())
                await self.flush()
        finally:
            reader.cancel()

    async def reader_loop(self):
        while True:
            await self.read_frame()
            while self.buf:
                rd = Reader(self.buf)
                try:
                    pid = rd.ubyte()
                    if pid == 0:
                        rd.int(); STATS["keepalive_ok"] += 1; self.ka_pending = None
                    elif pid == 13:
                        x, y, yv, z = rd.double(), rd.double(), rd.double(), rd.double(); rd.float(); rd.float(); rd.ubyte()
                        if abs((yv - y) - 1.62) > 1e-6:
                            print(f"FAKE: illegal stance {yv - y}", flush=True)
                        d = math.dist((x, z), (self.spawn[0], self.spawn[2]))
                        STATS["max_move_dist"] = max(STATS["max_move_dist"], d)
                        if abs(x - self.spawn[0]) < 1e-9 and abs(y - self.spawn[1]) < 1e-9:
                            STATS["teleport_echo"] += 1
                        STATS["moves"] += 1
                    elif pid == 14:
                        a = rd.ubyte(); bx = rd.int(); by = rd.ubyte(); bz = rd.int(); rd.ubyte()
                        if a == 2:
                            STATS["digs"] += 1
                            self.send(Writer().ubyte(53).int(bx).ubyte(by).int(bz).short(0).ubyte(0).done()
                                      if A.large_worlds else
                                      Writer().ubyte(53).int(((bx & 0x3FF) << 22) | (by << 14) | ((bz & 0x3FF) << 4)).short(0).byte(0).done())
                    elif pid == 15:
                        rd.int(); rd.ubyte(); rd.int(); rd.ubyte()
                        if rd.short() >= 0: rd.byte(); rd.short(); n = rd.short(); rd.raw(max(n, 0))
                        rd.ubyte(); rd.ubyte(); rd.ubyte(); STATS["places"] += 1
                    elif pid == 18:
                        rd.int(); rd.byte()
                    elif pid == 16:
                        rd.short()
                    elif pid == 3:
                        rd.short(); pc = rd.short(); s = [rd.utf() for _ in range((pc >> 4) & 15)]
                        [rd.int() for _ in range(pc & 15)]; STATS["chats"] += 1
                        self.send(Writer().ubyte(3).short(0).short(1 << 4).utf(f"<{self.name}> {s[0]}").done())
                    elif pid == 255:
                        rd.int(); return
                    else:
                        print(f"FAKE: unexpected client packet {pid}", flush=True); return
                except Incomplete:
                    break
                del self.buf[:rd.p]


async def main():
    global A
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=25599)
    ap.add_argument("--net-version", type=int, default=560)
    ap.add_argument("--large-worlds", action="store_true")
    ap.add_argument("--seconds", type=float, default=30)
    A = ap.parse_args()
    random.seed(7)

    async def on(r, w):
        try:
            await Client(r, w).run()
        except (asyncio.IncompleteReadError, ConnectionError):
            pass
        finally:
            w.close()

    srv = await asyncio.start_server(on, "127.0.0.1", A.port)
    print(f"FAKE: neoLegacy test server on {A.port} (large_worlds={A.large_worlds})", flush=True)
    async with srv:
        await asyncio.sleep(A.seconds)
    print("FAKE STATS " + " ".join(f"{k}={v:.1f}" if isinstance(v, float) else f"{k}={v}"
                                   for k, v in STATS.items()), flush=True)


if __name__ == "__main__":
    asyncio.run(main())
