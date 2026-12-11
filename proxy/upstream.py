"""Upstream side of the proxy: the connection *to* the neoLegacy server.

The proxy logs into the neoLegacy server as an ordinary client (one upstream
connection per Vita player) and converts everything it receives into the small
set of normalized events below. The rest of the proxy only sees these events,
so the server's wire format is isolated in one adapter class.

Two adapters:
  * MockUpstream - a fake world (terrain, 80 wandering mobs, particle spam).
    Lets you develop and test the Vita client with no server.
  * LCEUpstream  - the real neoLegacy protocol, in lce_upstream.py.
"""
from __future__ import annotations

import asyncio
import math
import random
import struct
from dataclasses import dataclass, field

# ---------------------------------------------------------------- events
@dataclass
class JoinOk:
    eid: int
    x: float
    y: float
    z: float
    gamemode: int = 0


@dataclass
class ChunkData:
    cx: int
    cz: int
    sections: dict[int, bytes] = field(default_factory=dict)  # sy -> 4096 PC ids (YZX)


@dataclass
class ChunkUnload:
    cx: int
    cz: int


@dataclass
class BlockChange:
    x: int
    y: int
    z: int
    block_id: int
    meta: int = 0


@dataclass
class Hotbar:
    slots: list            # 9 x (item_id, count, damage) or None


@dataclass
class EntityItem:
    eid: int
    item_id: int
    damage: int = 0


@dataclass
class EntitySpawn:
    eid: int
    pc_type: int
    x: float
    y: float
    z: float
    yaw: float = 0.0
    pitch: float = 0.0


@dataclass
class EntityMove:
    eid: int
    x: float
    y: float
    z: float
    yaw: float = 0.0
    pitch: float = 0.0


@dataclass
class ContainerView:
    window: int
    type: int          # ContainerOpenPacket type; 254 = player inventory, 255 = closed
    title: str
    slots: list        # (item_id, count, damage) or None per slot
    cursor: object     # item held on the cursor or None


@dataclass
class EntityEvent:
    eid: int
    event: int       # 2 = hurt, 3 = death


@dataclass
class EntityRemove:
    eid: int


@dataclass
class PlayerTeleport:   # server-forced position (respawn, anti-cheat correction, /tp)
    x: float
    y: float
    z: float
    yaw: float
    pitch: float


@dataclass
class Health:
    health: int
    food: int


@dataclass
class Time:
    day_time: int


@dataclass
class Chat:
    text: str


@dataclass
class Particle:   # always dropped by the filter; exists so we can count what we saved
    kind: int
    count: int


@dataclass
class Sound:
    sound_id: int


@dataclass
class Disconnect:
    reason: str


@dataclass
class WorldReset:   # dimension change / respawn: drop every chunk and entity
    pass


# ---------------------------------------------------------------- interface
class Upstream:
    def __init__(self) -> None:
        self.events: asyncio.Queue = asyncio.Queue(maxsize=4096)

    async def connect(self, username: str) -> None:
        raise NotImplementedError

    async def send_move(self, x, y, z, yaw, pitch, on_ground) -> None:
        raise NotImplementedError

    async def send_action(self, action) -> None:
        raise NotImplementedError

    async def send_chat(self, text: str) -> None:
        raise NotImplementedError

    async def close(self) -> None:
        pass


# ---------------------------------------------------------------- mock
class MockUpstream(Upstream):
    """Deterministic fake server. Simulates a server view distance of 10 chunks,
    so the proxy's clamp to 4-6 is actually exercised."""

    SERVER_VIEW = 10
    MOBS = 80

    def __init__(self, seed: int = 1234) -> None:
        super().__init__()
        self._rng = random.Random(seed)
        self._sent: set[tuple[int, int]] = set()
        self._task: asyncio.Task | None = None
        self._pos = (8.0, 70.0, 8.0)
        self._mobs: dict[int, list[float]] = {}
        self._day = 0

    async def connect(self, username: str) -> None:
        await self.events.put(JoinOk(eid=1, x=8.5, y=float(self._height(8, 8) + 1), z=8.5))
        await self.events.put(Chat(f"[mock] welcome {username}"))
        self._stream_chunks()
        for i in range(self.MOBS):
            eid = 1000 + i
            a = self._rng.random() * math.tau
            r = 4 + self._rng.random() * 120
            self._mobs[eid] = [8 + math.cos(a) * r, 8 + math.sin(a) * r, a,
                               self._rng.choice([50, 51, 52, 54, 90, 91, 92, 93])]
            mx, mz, _, t = self._mobs[eid]
            self.events.put_nowait(EntitySpawn(eid, t, mx, self._height(int(mx), int(mz)) + 1, mz))
        self._task = asyncio.create_task(self._tick_loop())

    async def send_move(self, x, y, z, yaw, pitch, on_ground) -> None:
        old = (int(self._pos[0]) >> 4, int(self._pos[2]) >> 4)
        self._pos = (x, y, z)
        if (int(x) >> 4, int(z) >> 4) != old:
            self._stream_chunks()

    async def send_action(self, action) -> None:
        if action.type == 2:      # DIG_FINISH -> server confirms block is now air
            await self.events.put(BlockChange(action.x, action.y, action.z, 0))
        elif action.type == 3:    # PLACE -> cobblestone on the clicked face
            dx, dy, dz = [(0, -1, 0), (0, 1, 0), (0, 0, -1), (0, 0, 1), (-1, 0, 0), (1, 0, 0)][action.face % 6]
            await self.events.put(BlockChange(action.x + dx, action.y + dy, action.z + dz, 4))

    async def send_chat(self, text: str) -> None:
        await self.events.put(Chat(f"<vita> {text}"))

    async def close(self) -> None:
        if self._task:
            self._task.cancel()

    # -- world generation
    @staticmethod
    def _height(x: int, z: int) -> int:
        return 60 + int(6 * math.sin(x / 23.0) + 5 * math.cos(z / 17.0))

    def _gen_chunk(self, cx: int, cz: int) -> ChunkData:
        heights = [[self._height(cx * 16 + x, cz * 16 + z) for x in range(16)] for z in range(16)]
        top = max(max(r) for r in heights)
        sections = {}
        for sy in range((top + 2) // 16 + 1):
            buf = bytearray(4096)
            for y in range(16):
                wy = sy * 16 + y
                for z in range(16):
                    for x in range(16):
                        h = heights[z][x]
                        if wy == 0:
                            b = 7                      # bedrock
                        elif wy < h - 3:
                            b = 1                      # stone
                        elif wy < h:
                            b = 3                      # dirt
                        elif wy == h:
                            b = 2                      # grass
                        elif wy == h + 1 and (x * 7 + z * 13 + cx + cz) % 11 == 0:
                            b = 31                     # tall grass (decorative)
                        else:
                            b = 0
                        buf[(y * 16 + z) * 16 + x] = b
            sections[sy] = bytes(buf)
        return ChunkData(cx, cz, sections)

    def _stream_chunks(self) -> None:
        pcx, pcz = int(self._pos[0]) >> 4, int(self._pos[2]) >> 4
        want = {(pcx + dx, pcz + dz) for dx in range(-self.SERVER_VIEW, self.SERVER_VIEW + 1)
                for dz in range(-self.SERVER_VIEW, self.SERVER_VIEW + 1)}
        for c in sorted(want - self._sent, key=lambda c: (c[0] - pcx) ** 2 + (c[1] - pcz) ** 2):
            self.events.put_nowait(self._gen_chunk(*c))
        for c in self._sent - want:
            self.events.put_nowait(ChunkUnload(*c))
        self._sent = want

    async def _tick_loop(self) -> None:
        while True:
            await asyncio.sleep(0.05)
            self._day = (self._day + 1) % 24000
            if self._day % 20 == 0:
                await self.events.put(Time(self._day))
            for eid, m in self._mobs.items():
                m[2] += 0.02
                m[0] += math.cos(m[2]) * 0.1
                m[1] += math.sin(m[2]) * 0.1
                await self.events.put(EntityMove(eid, m[0], self._height(int(m[0]), int(m[1])) + 1,
                                                 m[1], math.degrees(m[2])))
            for _ in range(5):                         # particle spam the filter must eat
                await self.events.put(Particle(kind=1, count=20))


