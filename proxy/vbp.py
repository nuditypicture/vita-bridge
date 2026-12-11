"""VBP (Vita Bridge Protocol) v1 codec. Mirrors protocol/vbp.h - keep them in sync."""
from __future__ import annotations

import struct
from dataclasses import dataclass

VERSION = 1
DEFAULT_PORT = 25570
MAX_FRAME = 16384
SECTION_VOLUME = 4096
TICK_RATE = 20

# Client -> proxy
C_HELLO, C_INPUT, C_ACTION, C_PING, C_CHAT, C_BYE = 0x01, 0x02, 0x03, 0x04, 0x05, 0x06
# Proxy -> client
(S_WELCOME, S_CHUNK_SECTION, S_CHUNK_UNLOAD, S_BLOCK_SET, S_ENTITY_SPAWN, S_ENTITY_MOVE,
 S_ENTITY_REMOVE, S_PLAYER_STATE, S_TIME, S_CHAT, S_KICK, S_PONG, S_ENTITY_ITEM, S_HOTBAR, S_ENTITY_EVENT, S_CONTAINER) = range(0x81, 0x91)

ENC_UNIFORM, ENC_RLE, ENC_RAW = 0, 1, 2

BTN_JUMP, BTN_SNEAK, BTN_SPRINT, BTN_ATTACK, BTN_USE = 1, 2, 4, 8, 16
ACT_DIG_START, ACT_DIG_CANCEL, ACT_DIG_FINISH, ACT_PLACE, ACT_SELECT_SLOT, ACT_RESPAWN, ACT_DROP, ACT_ATTACK, ACT_CLICK, ACT_CLOSE, ACT_OPEN_INV, ACT_USE_ITEM = range(12)

_HELLO = struct.Struct("<HB16s")
_INPUT = struct.Struct("<IIfffffHB")            # 31
_ACTION = struct.Struct("<BihiBB")              # 13
_WELCOME = struct.Struct("<IIfffBB")            # 22
_PLAYER_STATE = struct.Struct("<IIfffffBBBB")   # 32
_SECTION_HDR = struct.Struct("<iiBBH")
_BLOCK_SET = struct.Struct("<ihiBB")
_ENT_SPAWN = struct.Struct("<IHfffbb")
_ENT_MOVE = struct.Struct("<IIfffbb")

assert _INPUT.size == 31 and _ACTION.size == 13 and _WELCOME.size == 22 and _PLAYER_STATE.size == 32


class ProtocolError(Exception):
    pass


def frame(msg_type: int, payload: bytes = b"") -> bytes:
    length = 1 + len(payload)
    if length > MAX_FRAME:
        raise ProtocolError(f"frame too large: {length}")
    return struct.pack("<HB", length, msg_type) + payload


class FrameReader:
    """Incremental stream -> frames decoder (handles partial TCP reads)."""

    def __init__(self) -> None:
        self._buf = bytearray()

    def feed(self, data: bytes) -> list[tuple[int, bytes]]:
        self._buf += data
        out = []
        while len(self._buf) >= 2:
            (length,) = struct.unpack_from("<H", self._buf, 0)
            if length == 0 or length > MAX_FRAME:
                raise ProtocolError(f"bad frame length {length}")
            if len(self._buf) < 2 + length:
                break
            msg_type = self._buf[2]
            payload = bytes(self._buf[3:2 + length])
            del self._buf[:2 + length]
            out.append((msg_type, payload))
        return out


# ---------- client message decoding ----------
@dataclass
class Hello:
    version: int
    view_radius: int
    name: str


@dataclass
class Input:
    seq: int
    client_tick: int
    x: float
    y: float
    z: float
    yaw: float
    pitch: float
    buttons: int
    on_ground: int


@dataclass
class Action:
    type: int
    x: int
    y: int
    z: int
    face: int
    slot: int


def decode_hello(p: bytes) -> Hello:
    v, r, name = _HELLO.unpack(p[:_HELLO.size])
    return Hello(v, r, name.split(b"\0", 1)[0].decode("utf-8", "replace"))


def decode_input(p: bytes) -> Input:
    return Input(*_INPUT.unpack(p[:_INPUT.size]))


def decode_action(p: bytes) -> Action:
    return Action(*_ACTION.unpack(p[:_ACTION.size]))


def encode_hello(name: str, view_radius: int) -> bytes:
    return frame(C_HELLO, _HELLO.pack(VERSION, view_radius, name.encode()[:16]))


# ---------- proxy message encoding ----------
def welcome(eid, tick, x, y, z, radius, gamemode) -> bytes:
    return frame(S_WELCOME, _WELCOME.pack(eid, tick, x, y, z, radius, gamemode))


def player_state(tick, ack_seq, x, y, z, yaw, pitch, health, food, on_ground,
                 teleport=False) -> bytes:
    return frame(S_PLAYER_STATE, _PLAYER_STATE.pack(tick, ack_seq, x, y, z, yaw, pitch,
                                                    health, food, int(on_ground), int(teleport)))


def encode_input(seq, client_tick, x, y, z, yaw, pitch, buttons=0, on_ground=1) -> bytes:
    return frame(C_INPUT, _INPUT.pack(seq, client_tick, x, y, z, yaw, pitch, buttons, on_ground))


def chunk_unload(cx, cz) -> bytes:
    return frame(S_CHUNK_UNLOAD, struct.pack("<ii", cx, cz))


def block_set(x, y, z, vita_id, meta) -> bytes:
    return frame(S_BLOCK_SET, _BLOCK_SET.pack(x, y, z, vita_id, meta))


def entity_spawn(eid, vtype, x, y, z, yaw, pitch) -> bytes:
    return frame(S_ENTITY_SPAWN, _ENT_SPAWN.pack(eid, vtype, x, y, z, _angle(yaw), _angle(pitch)))


def entity_move(eid, tick, x, y, z, yaw, pitch) -> bytes:
    return frame(S_ENTITY_MOVE, _ENT_MOVE.pack(eid, tick, x, y, z, _angle(yaw), _angle(pitch)))


def _item5(s) -> bytes:
    iid, cnt, dmg = (s[0], s[1], s[2]) if s else (0, 0, 0)
    return struct.pack("<HBH", iid & 0xFFFF, cnt & 0xFF, dmg & 0xFFFF)


def container(window, ctype, title, cursor, slots) -> bytes:
    t = title.encode("utf-8", "replace")[:48]
    slots = list(slots)[:255]
    out = struct.pack("<BBBB", window & 0xFF, ctype & 0xFF, len(slots), len(t)) + t + _item5(cursor)
    for s in slots:
        out += _item5(s)
    return frame(S_CONTAINER, out)


def entity_event(eid, event) -> bytes:
    return frame(S_ENTITY_EVENT, struct.pack("<IB", eid, event))


def hotbar(slots) -> bytes:
    out = bytearray()
    for s in slots:
        iid, cnt, dmg = (s[0], s[1], s[2]) if s else (0, 0, 0)
        out += struct.pack("<HBH", iid & 0xFFFF, cnt & 0xFF, dmg & 0xFFFF)
    return frame(S_HOTBAR, bytes(out))


def entity_item(eid, item_id, damage) -> bytes:
    return frame(S_ENTITY_ITEM, struct.pack("<IHH", eid, item_id & 0xFFFF, damage & 0xFFFF))


def entity_remove(eid) -> bytes:
    return frame(S_ENTITY_REMOVE, struct.pack("<I", eid))


def time_msg(tick, day_time) -> bytes:
    return frame(S_TIME, struct.pack("<II", tick, day_time))


def text(msg_type: int, s: str) -> bytes:
    b = s.encode("utf-8")[:255]
    return frame(msg_type, bytes([len(b)]) + b)


def pong(client_ms, tick) -> bytes:
    return frame(S_PONG, struct.pack("<II", client_ms, tick))


def _angle(deg: float) -> int:
    """Pack degrees into a signed byte (256 steps per turn), like the MC protocol."""
    v = int(round(deg * 256.0 / 360.0)) & 0xFF
    return v - 256 if v > 127 else v


def chunk_section(cx: int, cz: int, sy: int, ids: bytes) -> bytes:
    """Encode one 16^3 section of *Vita* block ids, picking the smallest encoding."""
    if len(ids) != SECTION_VOLUME:
        raise ValueError("section must be 4096 ids")
    first = ids[0]
    if ids.count(first) == SECTION_VOLUME:
        enc, data = ENC_UNIFORM, bytes([first])
    else:
        rle = _rle(ids)
        enc, data = (ENC_RLE, rle) if len(rle) < SECTION_VOLUME else (ENC_RAW, bytes(ids))
    return frame(S_CHUNK_SECTION, _SECTION_HDR.pack(cx, cz, sy, enc, len(data)) + data)


def _rle(ids: bytes) -> bytes:
    out = bytearray()
    i, n = 0, len(ids)
    while i < n:
        v = ids[i]
        run = 1
        while i + run < n and run < 255 and ids[i + run] == v:
            run += 1
        out += bytes((run, v))
        i += run
    return bytes(out)


def decode_section(payload: bytes) -> tuple[int, int, int, bytes]:
    """Inverse of chunk_section (used by tests and debug tools)."""
    cx, cz, sy, enc, n = _SECTION_HDR.unpack_from(payload, 0)
    data = payload[_SECTION_HDR.size:_SECTION_HDR.size + n]
    if enc == ENC_UNIFORM:
        ids = bytes([data[0]]) * SECTION_VOLUME
    elif enc == ENC_RAW:
        ids = data
    else:
        out = bytearray()
        for i in range(0, len(data), 2):
            out += bytes([data[i + 1]]) * data[i]
        ids = bytes(out)
    if len(ids) != SECTION_VOLUME:
        raise ProtocolError("section decode size mismatch")
    return cx, cz, sy, ids
