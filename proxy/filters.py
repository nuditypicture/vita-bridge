"""Memory/bandwidth filtering rules applied between the PC server and the Vita.

Everything here is pure logic over a per-session cache (no sockets), so it can be
unit-tested and tuned without a Vita attached.

Rules:
  1. Particles and sounds are dropped outright (the Vita can synthesize footstep /
     dig sounds locally from block events if wanted).
  2. View distance is clamped to [min_radius, max_radius] chunks (default 4..6),
     regardless of what the server streams. The proxy keeps the server's larger
     radius cached on the PC and feeds the Vita a moving window from it, so
     walking around doesn't need a server round trip.
  3. Chunk sections are streamed nearest-first with a per-tick section budget,
     so a teleport can't dump 1-2 MB into the Vita's socket buffer at once.
  4. Chunks unload at radius + 1 (hysteresis) so walking along a chunk border
     doesn't thrash load/unload.
  5. Entities: only the nearest max_entities inside entity_radius exist on the
     Vita. Far entities update at 10 Hz instead of 20 Hz; tiny moves are skipped.
  6. Decorative blocks (tall grass, flowers, fire...) can be mapped to air in
     blockmap.json, which cuts vertex count on the Vita's mesher.
"""
from __future__ import annotations

import math
from dataclasses import dataclass, field


@dataclass
class FilterConfig:
    min_radius: int = 4
    max_radius: int = 6
    sections_per_tick: int = 12          # ~12 * <=4 KB = <=48 KB/tick worst case
    max_entities: int = 48
    entity_radius: float = 48.0
    near_entity_radius: float = 24.0     # inside this: 20 Hz, outside: 10 Hz
    move_epsilon: float = 0.03           # blocks
    rot_epsilon: float = 2.0             # degrees
    soft_buffer_limit: int = 256 * 1024  # pause chunks + far entities above this
    hard_buffer_limit: int = 2 * 1024 * 1024  # kick client above this

    def clamp_radius(self, requested: int) -> int:
        return max(self.min_radius, min(self.max_radius, requested))


@dataclass
class Stats:
    particles_dropped: int = 0
    sounds_dropped: int = 0
    sections_sent: int = 0
    sections_cached: int = 0
    chunks_outside_radius: int = 0
    entity_moves_sent: int = 0
    entity_moves_skipped: int = 0
    bytes_sent: int = 0


class ChunkStreamer:
    """Tracks what the Vita has loaded and decides what to send/unload each tick."""

    def __init__(self, cfg: FilterConfig, radius: int) -> None:
        self.cfg = cfg
        self.radius = radius
        self.cache: dict[tuple[int, int], dict[int, bytes]] = {}   # vita ids, all server chunks
        self.loaded: dict[tuple[int, int], set[int]] = {}          # sections on the Vita

    def store(self, cx: int, cz: int, sections: dict[int, bytes]) -> None:
        self.cache[(cx, cz)] = sections
        self.loaded.pop((cx, cz), None)        # resend if the server re-sent the chunk

    def forget(self, cx: int, cz: int) -> None:
        self.cache.pop((cx, cz), None)

    def in_radius(self, c: tuple[int, int], center: tuple[int, int], r: float) -> bool:
        dx, dz = c[0] - center[0], c[1] - center[1]
        return dx * dx + dz * dz <= r * r + r   # rounded circle

    def plan(self, center: tuple[int, int]) -> tuple[list[tuple[int, int, int]], list[tuple[int, int]]]:
        """Returns (sections_to_send[(cx,cz,sy)], chunks_to_unload[(cx,cz)])."""
        unload = [c for c in self.loaded if not self.in_radius(c, center, self.radius + 1)]
        for c in unload:
            del self.loaded[c]

        budget = self.cfg.sections_per_tick
        send: list[tuple[int, int, int]] = []
        r = self.radius
        ring = sorted(((center[0] + dx, center[1] + dz) for dx in range(-r, r + 1)
                       for dz in range(-r, r + 1)),
                      key=lambda c: (c[0] - center[0]) ** 2 + (c[1] - center[1]) ** 2)
        for c in ring:
            if budget <= 0:
                break
            if not self.in_radius(c, center, r) or c not in self.cache:
                continue
            have = self.loaded.setdefault(c, set())
            for sy in sorted(self.cache[c]):
                if sy in have:
                    continue
                send.append((c[0], c[1], sy))
                have.add(sy)
                budget -= 1
                if budget <= 0:
                    break
        return send, unload

    def is_loaded(self, cx: int, cz: int) -> bool:
        return (cx, cz) in self.loaded

    def set_block(self, x: int, y: int, z: int, vita_id: int) -> None:
        sec = self.cache.get((x >> 4, z >> 4), {}).get(y >> 4)
        if sec is None:
            return
        i = ((y & 15) * 16 + (z & 15)) * 16 + (x & 15)
        b = bytearray(sec)
        b[i] = vita_id
        self.cache[(x >> 4, z >> 4)][y >> 4] = bytes(b)


@dataclass
class TrackedEntity:
    eid: int
    vita_type: int
    x: float
    y: float
    z: float
    yaw: float = 0.0
    pitch: float = 0.0
    sent: tuple[float, float, float, float, float] | None = None   # last state sent to Vita
    dirty: bool = True


class EntityFilter:
    def __init__(self, cfg: FilterConfig) -> None:
        self.cfg = cfg
        self.all: dict[int, TrackedEntity] = {}
        self.visible: set[int] = set()

    def plan(self, px: float, py: float, pz: float, tick: int):
        """Returns (spawn[TrackedEntity], move[TrackedEntity], remove[eid], skipped)."""
        cfg = self.cfg
        r2 = cfg.entity_radius ** 2
        near2 = cfg.near_entity_radius ** 2
        dist = {}
        for e in self.all.values():
            d = (e.x - px) ** 2 + (e.y - py) ** 2 + (e.z - pz) ** 2
            if d <= r2:
                dist[e.eid] = d
        want = set(sorted(dist, key=dist.get)[:cfg.max_entities])

        remove = sorted(self.visible - want)
        spawn = [self.all[eid] for eid in sorted(want - self.visible)]
        for e in spawn:
            e.sent = (e.x, e.y, e.z, e.yaw, e.pitch)
            e.dirty = False

        move, skipped = [], 0
        for eid in want & self.visible:
            e = self.all[eid]
            if not e.dirty:
                continue
            if dist[eid] > near2 and tick % 2:      # far entities: 10 Hz
                skipped += 1
                continue
            sx, sy, sz, syaw, spitch = e.sent
            moved = max(abs(e.x - sx), abs(e.y - sy), abs(e.z - sz)) > cfg.move_epsilon
            turned = abs(_angle_diff(e.yaw, syaw)) > cfg.rot_epsilon or abs(e.pitch - spitch) > cfg.rot_epsilon
            e.dirty = False
            if moved or turned:
                e.sent = (e.x, e.y, e.z, e.yaw, e.pitch)
                move.append(e)
            else:
                skipped += 1
        self.visible = want
        return spawn, move, remove, skipped


def _angle_diff(a: float, b: float) -> float:
    return (a - b + 180.0) % 360.0 - 180.0


def section_memory_estimate(radius: int, sections_per_chunk: int = 8) -> int:
    """Rough Vita-side bytes for raw block storage at a given radius (1 byte/block)."""
    chunks = sum(1 for dx in range(-radius, radius + 1) for dz in range(-radius, radius + 1)
                 if dx * dx + dz * dz <= radius * radius + radius)
    return chunks * sections_per_chunk * 4096
