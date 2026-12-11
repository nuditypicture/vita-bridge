"""neoLegacy (Legacy Console Edition, PC) wire protocol, ported from the neoLegacy source.

Sources this file was written against (neoStudiosLCE/neoLegacy, Dec 2026):
  Minecraft.World/Packet.cpp                         packet id table, readItem/readNbt/readUtf
  Minecraft.World/*Packet.cpp                        every read()/write() used below
  Minecraft.World/SynchedEntityData.cpp              entity metadata
  Minecraft.World/compression.cpp                    zlib + 4J RLE chunk compression
  Minecraft.World/LevelChunk.cpp, CompressedTileStorage.cpp, SparseDataStorage.cpp
                                                     chunk block layout
  Minecraft.Client/Windows64/Network/WinsockNetLayer.cpp   TCP transport + handshake
  Minecraft.Client/PendingConnection.cpp, ClientConnection.cpp, GameNetworkManager.cpp
                                                     login sequence

Transport (WinsockNetLayer):
  client connects -> server sends 1 byte "smallId"
                     (0xFF = rejected, followed by 5 bytes: pad + big-endian int reason)
  after that, both directions are frames:  u32 big-endian length, then `length` bytes.
  Frames are just chunks of the packet byte stream: one frame may hold several
  packets or part of one, so packets must be parsed out of a continuous buffer.

Packets: 1-byte id, then fields, big-endian (Java DataOutputStream style). There is
NO length prefix, so every packet the server can send has a parser here, including
ones the proxy throws away. An unknown id is fatal (the stream position is lost).

_LARGE_WORLDS: the PC build may be compiled with it, which changes LoginPacket,
RespawnPacket, AddEntity/AddMob/TeleportEntity and the tile update packets.
LCEConnection tries large-worlds first and falls back automatically.
"""
from __future__ import annotations

import struct
import zlib

NETWORK_PROTOCOL_VERSION = 79     # SharedConstants.h
SMALLID_REJECT = 0xFF
MAX_FRAME = 4 * 1024 * 1024       # WIN64_NET_MAX_PACKET_SIZE
SAVE_NAME_LEN = 14                # PreLoginPacket::m_iSaveNameLen

# DisconnectPacket::eDisconnectReason on Windows64 (no PS3/ORBIS/XBOX_ONE entries)
DISCONNECT_REASONS = [
    "none", "quitting", "closed", "login took too long", "illegal stance", "illegal position",
    "moved too quickly", "flying not allowed", "kicked", "timed out", "overflow",
    "end of stream", "server full", "server is outdated (proxy netcode too new)",
    "proxy netcode too old (server is newer)", "unexpected packet", "connection creation failed",
    "no multiplayer privileges (host)", "no multiplayer privileges (join)", "no UGC (all local)",
    "no UGC (single local)", "content restricted (all local)", "content restricted (single local)",
    "no UGC (remote)", "no friends in game", "banned", "not friends with host", "NAT mismatch",
    "hardcore death",
]


def reason_text(code: int) -> str:
    return DISCONNECT_REASONS[code] if 0 <= code < len(DISCONNECT_REASONS) else f"reason {code}"


class Incomplete(Exception):
    """Not enough bytes buffered yet for a whole packet."""


class Desync(Exception):
    """Stream is corrupt or we don't understand a packet; connection must close."""


# ============================================================ reader
class Reader:
    __slots__ = ("b", "p", "n")

    def __init__(self, buf, pos: int = 0):
        self.b = buf
        self.p = pos
        self.n = len(buf)

    def _take(self, k: int) -> int:
        p = self.p
        if p + k > self.n:
            raise Incomplete
        self.p = p + k
        return p

    def byte(self) -> int:   return struct.unpack_from(">b", self.b, self._take(1))[0]
    def ubyte(self) -> int:  return self.b[self._take(1)]
    def bool(self) -> bool:  return self.ubyte() != 0
    def short(self) -> int:  return struct.unpack_from(">h", self.b, self._take(2))[0]
    def ushort(self) -> int: return struct.unpack_from(">H", self.b, self._take(2))[0]
    def int(self) -> int:    return struct.unpack_from(">i", self.b, self._take(4))[0]
    def long(self) -> int:   return struct.unpack_from(">q", self.b, self._take(8))[0]
    def float(self) -> float: return struct.unpack_from(">f", self.b, self._take(4))[0]
    def double(self) -> float: return struct.unpack_from(">d", self.b, self._take(8))[0]

    def char_low_byte(self) -> int:
        """readChar() of a value written from a signed char: keep the low byte, signed."""
        v = self.ushort() & 0xFF
        return v - 256 if v > 127 else v

    def raw(self, k: int) -> bytes:
        if k < 0:
            raise Desync(f"negative length {k}")
        p = self._take(k)
        return bytes(self.b[p:p + k])

    def utf(self) -> str:
        """Packet::readUtf: i16 char count, UTF-16BE chars. <=0 means empty."""
        n = self.short()
        if n <= 0:
            return ""
        return self.raw(n * 2).decode("utf-16-be", "replace")

    def jutf(self) -> str:
        """DataInputStream::readUTF: u16 byte length, (modified) UTF-8 bytes."""
        n = self.ushort()
        if n > 32767:
            return ""
        return self.raw(n).decode("utf-8", "replace")

    def uid(self) -> int:
        return self.long()      # PlayerUID is a 64-bit int on Windows64

    def nbt(self) -> None:
        size = self.short()      # compressed NBT blob, skipped
        if 0 < size <= 32767:
            self.raw(size)

    def item(self):
        item_id = self.short()
        if 0 <= item_id < 32000:
            count = self.byte()
            damage = self.short()
            self.nbt()
            return (item_id, count, damage)
        return None

    def entity_data(self) -> dict:
        """SynchedEntityData::unpack. Returns {index: value}; only item stacks (type 5) matter to us."""
        out = {}
        header = self.byte()
        items = 0
        while header != 0x7F and items < 256:
            t = (header & 0xE0) >> 5
            idx = header & 0x1F
            if t == 0:   self.byte()
            elif t == 1: self.short()
            elif t == 2: self.int()
            elif t == 3: self.float()
            elif t == 4: self.utf()
            elif t == 5: out[idx] = self.item()
            elif t == 7: self.raw(12)
            else:
                raise Desync(f"entity data type {t}")
            items += 1
            header = self.byte()
        return out


# ============================================================ writer
class Writer:
    def __init__(self) -> None:
        self.b = bytearray()

    def byte(self, v): self.b += struct.pack(">b", ((v + 128) & 0xFF) - 128); return self
    def ubyte(self, v): self.b.append(v & 0xFF); return self
    def bool(self, v): self.b.append(1 if v else 0); return self
    def short(self, v): self.b += struct.pack(">h", ((v + 32768) & 0xFFFF) - 32768); return self
    def int(self, v): self.b += struct.pack(">i", ((v + 2**31) & 0xFFFFFFFF) - 2**31); return self
    def long(self, v): self.b += struct.pack(">q", v); return self
    def float(self, v): self.b += struct.pack(">f", v); return self
    def double(self, v): self.b += struct.pack(">d", v); return self
    def raw(self, data): self.b += data; return self

    def utf(self, s: str):
        enc = s.encode("utf-16-be")
        self.short(len(enc) // 2)
        self.b += enc
        return self

    def done(self) -> bytes:
        return bytes(self.b)


def frame(payload: bytes) -> bytes:
    return struct.pack(">I", len(payload)) + payload


# ============================================================ chunk data
def rle_decode(src: bytes, out_size: int) -> bytes:
    """Compression::DecompressRLE. 0xFF,n<3 -> n+1 x 0xFF ; 0xFF,n>=3,v -> n+1 x v."""
    out = bytearray()
    i, n = 0, len(src)
    while i < n and len(out) < out_size:
        c = src[i]
        i += 1
        if c != 255:
            out.append(c)
            continue
        if i >= n:
            break
        count = src[i]
        i += 1
        if count < 3:
            out += b"\xff" * (count + 1)
        else:
            if i >= n:
                break
            out += bytes([src[i]]) * (count + 1)
            i += 1
    return bytes(out[:out_size])


def rle_encode(data: bytes) -> bytes:
    """Inverse of rle_decode (used by the test server)."""
    out = bytearray()
    i, n = 0, len(data)
    while i < n:
        v = data[i]
        run = 1
        while i + run < n and run < 256 and data[i + run] == v:
            run += 1
        if run >= 4:
            out += bytes((255, run - 1, v))
        elif v == 255:
            out += bytes((255, run - 1))
        else:
            out += bytes([v]) * run
        i += run
    return bytes(out)


def decompress_chunk(comp: bytes, expected: int) -> bytes:
    try:
        rle = zlib.decompress(comp)
    except zlib.error as e:
        raise Desync(f"chunk zlib: {e}")
    return rle_decode(rle, expected)


# ============================================================ packet parsers
# Each parser takes (Reader, ctx) and returns a tuple event or None.
# ctx.large_worlds selects the _LARGE_WORLDS layouts.
class Ctx:
    def __init__(self, large_worlds: bool) -> None:
        self.large_worlds = large_worlds


def _pos3(r: Reader, ctx: Ctx):
    return (r.int(), r.int(), r.int()) if ctx.large_worlds else (r.short(), r.short(), r.short())


def p_keepalive(r, ctx):   return ("keepalive", r.int())


def p_login(r, ctx):
    eid = r.int()
    r.utf(); r.utf()                                   # userName, levelType
    seed = r.long()
    game_type = r.int() & ~0x18
    dimension = r.byte()
    map_height = r.ubyte()
    max_players = r.ubyte()
    r.uid(); r.uid(); r.bool(); r.int()
    difficulty = r.byte()
    r.int(); r.byte(); r.int(); r.int(); r.bool(); r.bool(); r.int()
    if ctx.large_worlds:
        xz = r.short(); hell = r.ubyte()
        if not (16 <= xz <= 4096 and 1 <= hell <= 16):
            raise Desync(f"login large-world fields implausible ({xz}, {hell})")
    return ("login", eid, game_type, dimension, map_height, max_players, difficulty, seed)


def p_prelogin(r, ctx):
    version = r.short()
    key = r.utf()
    r.byte()
    ugc_version = r.int()
    count = r.ubyte()
    for _ in range(min(count, 255)):
        r.uid()
    r.raw(SAVE_NAME_LEN)
    r.int(); r.byte(); r.int()
    return ("prelogin", version, key, ugc_version)


def p_chat(r, ctx):
    mtype = r.short()
    packed = r.short()
    strings = [r.utf() for _ in range((packed >> 4) & 0xF)]
    ints = [r.int() for _ in range(packed & 0xF)]
    return ("chat", mtype, strings, ints)


def p_settime(r, ctx):     return ("time", r.long(), r.long())
def p_equip(r, ctx):       r.int(); r.short(); r.item(); return None
def p_spawnpos(r, ctx):    r.int(); r.int(); r.int(); return None


def p_health(r, ctx):
    health = r.float(); food = r.short(); r.float(); r.byte()
    return ("health", health, food)


def p_respawn(r, ctx):
    dimension = r.byte()
    gt = r.byte() & ~0x18
    r.short(); r.utf(); r.long(); r.byte(); r.bool()
    new_eid = r.int()
    if ctx.large_worlds:
        r.short(); r.ubyte()
    return ("respawn", dimension, gt, new_eid)


def _move_flags(r):
    v = r.ubyte()
    return bool(v & 1), bool(v & 2)


def p_move(r, ctx):        _move_flags(r); return None
def p_move_pos(r, ctx):
    x, y, yv, z = r.double(), r.double(), r.double(), r.double(); g, _ = _move_flags(r)
    return ("teleport", x, y, yv, z, None, None, g)
def p_move_rot(r, ctx):
    yr, xr = r.float(), r.float(); g, _ = _move_flags(r)
    return ("teleport", None, None, None, None, yr, xr, g)
def p_move_posrot(r, ctx):
    x, y, yv, z = r.double(), r.double(), r.double(), r.double()
    yr, xr = r.float(), r.float(); g, _ = _move_flags(r)
    return ("teleport", x, y, yv, z, yr, xr, g)


def p_carried(r, ctx):     r.short(); return None
def p_entity_action_at(r, ctx): r.int(); r.byte(); r.int(); r.byte(); r.int(); return None
def p_animate(r, ctx):     r.int(); r.byte(); return None


def p_add_player(r, ctx):
    eid = r.int(); name = r.utf()
    x, y, z = r.int(), r.int(), r.int()
    yrot = r.byte(); xrot = r.byte(); r.byte(); r.short()
    r.uid(); r.uid(); r.byte(); r.int(); r.int(); r.int()
    r.entity_data()
    return ("spawn", eid, 2000, x / 32, y / 32, z / 32, yrot * 360 / 256, xrot * 360 / 256, name)


def p_take_item(r, ctx):
    item_eid = r.int(); r.int()            # item entity picked up -> gone
    return ("remove", [item_eid])


def p_add_entity(r, ctx):
    eid = r.int(); t = r.byte()
    x, y, z = _pos3(r, ctx)
    yrot = r.byte(); xrot = r.byte()
    data = r.int()
    if data > -1:
        r.short(); r.short(); r.short()
    return ("spawn", eid, 1000 + (t & 0xFF), x / 32, y / 32, z / 32, yrot * 360 / 256, xrot * 360 / 256, None)


def p_add_mob(r, ctx):
    eid = r.int(); t = r.ubyte()
    x, y, z = _pos3(r, ctx)
    yrot = r.byte(); xrot = r.byte(); r.byte()
    r.short(); r.short(); r.short()
    r.entity_data()
    return ("spawn", eid, t, x / 32, y / 32, z / 32, yrot * 360 / 256, xrot * 360 / 256, None)


def p_add_painting(r, ctx):
    r.int(); r.utf(); r.int(); r.int(); r.int(); r.int(); r.byte(); r.byte(); return None


def p_add_xp(r, ctx):      r.int(); r.int(); r.int(); r.int(); r.short(); return None


def p_motion(r, ctx):
    use_bytes = r.bool(); r.int()
    if use_bytes:
        r.byte(); r.byte(); r.byte()
    else:
        r.short(); r.short(); r.short()
    return None


def p_remove(r, ctx):
    n = r.byte()
    return ("remove", [r.int() for _ in range(max(0, n))])


def p_move_entity(r, ctx):  r.int(); return None
def p_move_entity_pos(r, ctx):
    eid = r.int(); dx, dy, dz = r.byte(), r.byte(), r.byte()
    return ("rel", eid, dx / 32, dy / 32, dz / 32, None, None)
def p_move_entity_rot(r, ctx):
    eid = r.int(); yr, xr = r.byte(), r.byte()
    return ("rel", eid, 0, 0, 0, yr * 360 / 256, xr * 360 / 256)
def p_move_entity_posrot(r, ctx):
    eid = r.int(); dx, dy, dz = r.byte(), r.byte(), r.byte(); yr, xr = r.byte(), r.byte()
    return ("rel", eid, dx / 32, dy / 32, dz / 32, yr * 360 / 256, xr * 360 / 256)


def p_teleport_entity(r, ctx):
    eid = r.int(); x, y, z = _pos3(r, ctx); yr, xr = r.byte(), r.byte()
    return ("abs", eid, x / 32, y / 32, z / 32, yr * 360 / 256, xr * 360 / 256)


def p_rotate_head(r, ctx):
    eid = r.int(); yh = r.byte()
    return ("head", eid, yh * 360 / 256)
def p_entity_event(r, ctx):
    eid = r.int(); ev = r.byte()
    return ("event", eid, ev)
def p_entity_link(r, ctx):  r.int(); r.int(); r.ubyte(); return None
def p_entity_data(r, ctx):
    eid = r.int(); d = r.entity_data()
    return ("edata", eid, d) if d else None
def p_mob_effect(r, ctx):   r.int(); r.byte(); r.byte(); r.short(); return None
def p_rm_effect(r, ctx):    r.int(); r.byte(); return None
def p_xp(r, ctx):           r.float(); r.short(); r.short(); return None


def p_attributes(r, ctx):
    r.int()
    for _ in range(max(0, r.int())):
        r.short(); r.double()
        for _ in range(max(0, r.short())):
            r.int(); r.double(); r.byte()
    return None


def p_chunk_visibility(r, ctx):
    x, z, vis = r.int(), r.int(), r.ubyte() != 0
    return None if vis else ("unload", x, z)


def p_block_region(r, ctx):
    flags = r.byte()
    x = r.int(); y = r.short(); z = r.int()
    xs = r.ubyte() + 1; ys = r.ubyte() + 1; zs = r.ubyte() + 1
    full = bool(flags & 0x01)
    if flags & 0x02:
        ys = 0
    size = r.int()
    level_idx = (size >> 30) & 3
    size &= 0x3FFFFFFF
    comp = r.raw(size) if size else b""
    return ("region", x, y, z, xs, ys, zs, full, level_idx, comp)


def p_chunk_tiles(r, ctx):
    if ctx.large_worlds:
        xc, zc = r.short(), r.short()
    else:
        xc = r.byte(); zc = r.byte()
    caf = r.byte()
    all_zero = bool(caf & 0x80)
    level_idx = (caf >> 5) & 3
    count = caf & 0x1F
    changes, cur = [], -1
    for _ in range(count):
        xz = r.short() & 0xFFFF
        yy = r.ubyte()
        if xz & 0x80:
            cur = r.ubyte()
        data = 0 if all_zero else r.ubyte()
        changes.append((xc * 16 + ((xz >> 12) & 15), yy, zc * 16 + ((xz >> 8) & 15), cur & 0xFFFF, data))
    return ("tiles", level_idx, changes)


def p_tile_update(r, ctx):
    if ctx.large_worlds:
        x = r.int(); y = r.ubyte(); z = r.int()
        block = r.short() & 0xFFFF
        dl = r.ubyte(); data = dl & 0xF; level_idx = (dl >> 4) & 0xF
    else:
        v = r.int()
        x = (v >> 22) & 0x3FF; y = (v >> 14) & 0xFF; z = (v >> 4) & 0x3FF
        x = x - 1024 if x & 0x200 else x
        z = z - 1024 if z & 0x200 else z
        data = v & 0xF
        block = r.short() & 0xFFFF
        level_idx = r.byte()
    return ("tiles", level_idx, [(x, y, z, block, data)])


def p_tile_event(r, ctx):   r.int(); r.short(); r.int(); r.ubyte(); r.ubyte(); r.short(); return None
def p_tile_destroy(r, ctx): r.int(); r.int(); r.int(); r.int(); r.ubyte(); return None


def p_explode(r, ctx):
    knockback_only = r.bool()
    blown = []
    if not knockback_only:
        x, y, z = r.double(), r.double(), r.double(); r.float()
        n = max(0, min(r.int(), 1 << 16))
        xp, yp, zp = int(x), int(y), int(z)
        for _ in range(n):
            blown.append((r.byte() + xp, r.byte() + yp, r.byte() + zp, 0, 0))
    r.float(); r.float(); r.float()
    return ("tiles", -1, blown) if blown else None


def p_level_event(r, ctx):  r.int(); r.int(); r.ubyte(); r.int(); r.int(); r.bool(); return ("sound",)
def p_level_sound(r, ctx):  r.int(); r.int(); r.int(); r.int(); r.float(); r.float(); return ("sound",)


def p_particles(r, ctx):
    r.utf()
    for _ in range(7):
        r.float()
    return ("particle", r.int())


def p_game_event(r, ctx):   r.byte(); r.byte(); return None
def p_global_entity(r, ctx): r.int(); r.byte(); r.int(); r.int(); r.int(); return None


def p_container_open(r, ctx):
    cid = r.ubyte(); t = r.ubyte(); size = r.ubyte(); custom = r.bool()
    if t == 11:   # ContainerOpenPacket::HORSE
        r.int()
    title = r.utf() if custom else ""
    return ("open", cid, t, size, title)


def p_container_close(r, ctx):
    return ("close", r.byte() & 0xFF)
def p_set_slot(r, ctx):
    cid = r.byte(); slot = r.short(); item = r.item()
    return ("slot", cid, slot, item)


def p_set_content(r, ctx):
    cid = r.byte()
    n = r.short()
    if n < 0 or n > 256:
        n = 0
    items = [r.item() for _ in range(n)]
    return ("content", cid, items)


def p_container_data(r, ctx): r.byte(); r.short(); r.short(); return None
def p_container_ack(r, ctx):
    cid = r.byte(); uid = r.short(); acc = r.byte()
    return ("ack", cid, uid, acc)
def p_creative_slot(r, ctx):  r.short(); r.item(); return None


def p_sign(r, ctx):
    r.int(); r.short(); r.int(); r.bool(); r.bool()
    for _ in range(4):
        r.utf()
    return None


def p_complex_item(r, ctx):
    r.short(); r.short()
    n = r.short() & 0xFFFF
    if n > 32767:
        n = 0
    r.raw(n)   # charArray of single bytes (readFully on char array)
    return None


def p_tile_entity(r, ctx):  r.int(); r.short(); r.int(); r.byte(); r.nbt(); return None
def p_tile_editor(r, ctx):  r.byte(); r.int(); r.int(); r.int(); return None
def p_server_settings(r, ctx): r.ubyte(); r.int(); return None


def p_texture(r, ctx):
    r.jutf()
    n = r.short()
    if 0 < n:
        r.raw(n & 0xFFFF)
    return None


def p_vis_area(r, ctx):     r.int(); r.int(); r.int(); r.int(); return None
def p_progress(r, ctx):     r.byte(); return None
def p_texture_change(r, ctx): r.int(); r.byte(); r.jutf(); return None


def p_gamerule_progress(r, ctx):
    r.int(); r.utf(); r.int(); r.byte(); r.int()
    n = r.int()
    if n > 0:
        r.raw(n)
    return None


def p_tex_geo(r, ctx):
    r.jutf(); r.int()
    n = r.short()
    if n > 0:
        r.raw(n & 0xFFFF)
    r.int()
    boxes = r.short()
    for _ in range(boxes if 0 < boxes <= 256 else 0):
        r.short(); r.raw(44)
    offs = r.short()
    for _ in range(offs if 0 < offs <= 256 else 0):
        r.short(); r.float(); r.float()
    return None


def p_tex_geo_change(r, ctx): r.int(); r.int(); r.jutf(); return None
def p_small_move(r, ctx):   r.int(); return None


def p_small_posrot(r, ctx):
    eid = r.int(); yr = r.char_low_byte(); v = r.short()
    dx = v >> 11
    dy = ((v & 0x7E0) >> 5); dy = dy - 64 if dy & 0x20 else dy
    dz = v & 0x1F; dz = dz - 32 if dz & 0x10 else dz
    return ("rel", eid, dx / 32, dy / 32, dz / 32, yr * 360 / 256, None)


def p_small_pos(r, ctx):
    eid = r.int(); dy = r.char_low_byte(); v = r.byte()
    dx = v >> 4
    dz = v & 0xF; dz = dz - 16 if dz & 0x8 else dz
    return ("rel", eid, dx / 32, dy / 32, dz / 32, None, None)


def p_small_rot(r, ctx):
    eid = r.int(); yr = r.char_low_byte()
    return ("rel", eid, 0, 0, 0, yr * 360 / 256, None)


def p_xz(r, ctx):           r.ubyte(); r.int(); r.int(); return None
def p_move_vehicle(r, ctx): r.double(); r.double(); r.double(); r.float(); r.float(); return None


def p_award_stat(r, ctx):
    r.int()
    n = r.int()
    if 0 < n <= 65536:
        r.raw(n)
    return None


def p_player_info(r, ctx):  r.byte(); r.short(); r.int(); r.int(); return None
def p_abilities(r, ctx):    r.byte(); r.float(); r.float(); return None
def p_set_objective(r, ctx): r.utf(); r.utf(); r.byte(); return None


def p_set_score(r, ctx):
    r.utf()
    if r.byte() != 1:        # METHOD_REMOVE = 1
        r.utf(); r.int()
    return None


def p_display_objective(r, ctx): r.byte(); r.utf(); return None


def p_team(r, ctx):
    r.utf()
    method = r.byte()        # ADD=0 REMOVE=1 CHANGE=2 JOIN=3 LEAVE=4
    if method in (0, 2):
        r.utf(); r.utf(); r.utf(); r.byte()
    if method in (0, 3, 4):
        for _ in range(max(0, r.short())):
            r.utf()
    return None


def p_custom_payload(r, ctx):
    r.utf()
    n = r.short()
    if 0 < n:
        r.raw(n)
    return None


def p_disconnect(r, ctx):   return ("disconnect", r.int())


PARSERS = {
    0: p_keepalive, 1: p_login, 2: p_prelogin, 3: p_chat, 4: p_settime, 5: p_equip,
    6: p_spawnpos, 8: p_health, 9: p_respawn, 10: p_move, 11: p_move_pos, 12: p_move_rot,
    13: p_move_posrot, 16: p_carried, 17: p_entity_action_at, 18: p_animate,
    20: p_add_player, 22: p_take_item, 23: p_add_entity, 24: p_add_mob, 25: p_add_painting,
    26: p_add_xp, 28: p_motion, 29: p_remove, 30: p_move_entity, 31: p_move_entity_pos,
    32: p_move_entity_rot, 33: p_move_entity_posrot, 34: p_teleport_entity, 35: p_rotate_head,
    38: p_entity_event, 39: p_entity_link, 40: p_entity_data, 41: p_mob_effect, 42: p_rm_effect,
    43: p_xp, 44: p_attributes, 50: p_chunk_visibility, 51: p_block_region, 52: p_chunk_tiles,
    53: p_tile_update, 54: p_tile_event, 55: p_tile_destroy, 60: p_explode, 61: p_level_event,
    62: p_level_sound, 63: p_particles, 70: p_game_event, 71: p_global_entity,
    100: p_container_open, 101: p_container_close, 103: p_set_slot, 104: p_set_content,
    105: p_container_data, 106: p_container_ack, 107: p_creative_slot, 130: p_sign,
    131: p_complex_item, 132: p_tile_entity, 133: p_tile_editor, 153: p_server_settings,
    154: p_texture, 155: p_vis_area, 156: p_progress, 157: p_texture_change,
    158: p_gamerule_progress, 160: p_tex_geo, 161: p_tex_geo_change, 162: p_small_move,
    163: p_small_pos, 164: p_small_rot, 165: p_small_posrot, 166: p_xz, 168: p_move_vehicle,
    200: p_award_stat, 201: p_player_info, 202: p_abilities, 206: p_set_objective,
    207: p_set_score, 208: p_display_objective, 209: p_team, 250: p_custom_payload,
    255: p_disconnect,
}


def parse_one(buf, pos: int, ctx: Ctx):
    """Parse one packet at buf[pos:]. Returns (packet_id, event, new_pos).
    Raises Incomplete if more bytes are needed, Desync on unknown id."""
    if pos >= len(buf):
        raise Incomplete
    pid = buf[pos]
    parser = PARSERS.get(pid)
    if parser is None:
        raise Desync(f"unknown packet id {pid} at stream offset {pos}")
    r = Reader(buf, pos + 1)
    ev = parser(r, ctx)
    return pid, ev, r.p


# ============================================================ client -> server packets
def pkt_prelogin(name: str, net_version: int) -> bytes:
    w = Writer().ubyte(2).short(net_version).utf(name).byte(0).int(0).byte(0)
    w.raw(bytes(SAVE_NAME_LEN)).int(0).byte(0).int(0)
    return w.done()


def pkt_login(name: str, xuid: int, ugc_version: int, large_worlds: bool) -> bytes:
    w = Writer().ubyte(1).int(NETWORK_PROTOCOL_VERSION).utf(name).utf("").long(0).int(0)
    w.byte(0).byte(0).byte(0)                 # dimension, mapHeight, maxPlayers
    w.long(xuid).long(xuid)                   # offline / online XUID
    w.bool(False).int(ugc_version).byte(1)    # friendsOnlyUGC, ugcPlayersVersion, difficulty
    w.int(0).byte(0).int(0).int(0)            # instance id, player index, skin, cape
    w.bool(False).bool(False).int(0)          # guest, newSeaLevel, privileges
    if large_worlds:
        w.short(5 * 64).ubyte(8)              # LEVEL_MAX_WIDTH, HELL_LEVEL_MAX_SCALE
    return w.done()


def pkt_keepalive(i: int) -> bytes:
    return Writer().ubyte(0).int(i).done()


def pkt_move_posrot(x, feet_y, z, yaw, pitch, on_ground, flying=False) -> bytes:
    # Client sends y = bounding box bottom (feet), yView = eye/stance (feet + 1.62).
    # The server rejects |yView - y| outside its stance limits ("illegal stance").
    return (Writer().ubyte(13).double(x).double(feet_y).double(feet_y + 1.62).double(z)
            .float(yaw).float(pitch).ubyte((1 if on_ground else 0) | (2 if flying else 0)).done())


def pkt_player_action(action: int, x: int, y: int, z: int, face: int) -> bytes:
    return Writer().ubyte(14).ubyte(action).int(x).ubyte(y).int(z).ubyte(face).done()


def pkt_use_item(x: int, y: int, z: int, face: int) -> bytes:
    # item = none (-1); the server uses its own copy of the held item
    return (Writer().ubyte(15).int(x).ubyte(y).int(z).ubyte(face).short(-1)
            .ubyte(8).ubyte(8).ubyte(8).done())


def _w_item(w, item):
    if not item:
        return w.short(-1)
    return w.short(item[0]).byte(item[1]).short(item[2]).short(-1)     # id, count, damage, no NBT


def pkt_container_click(cid: int, slot: int, button: int, uid: int, mode: int, item) -> bytes:
    w = Writer().ubyte(102).byte(cid).short(slot).byte(button).short(uid).byte(mode)
    return _w_item(w, item).done()


def pkt_container_close(cid: int) -> bytes:
    return Writer().ubyte(101).byte(cid).done()


def pkt_container_ack(cid: int, uid: int, accepted: bool) -> bytes:
    return Writer().ubyte(106).byte(cid).short(uid).byte(1 if accepted else 0).done()


def pkt_use_entity(source: int, target: int, action: int) -> bytes:
    return Writer().ubyte(7).int(source).int(target).byte(action).done()     # action 1 = attack


def pkt_client_command(action: int) -> bytes:
    return Writer().ubyte(205).byte(action).done()      # 1 = perform respawn


def pkt_carried(slot: int) -> bytes:
    return Writer().ubyte(16).short(slot).done()


def pkt_chat(text: str) -> bytes:
    return Writer().ubyte(3).short(0).short(1 << 4).utf(text[:100]).done()


def pkt_player_command(eid: int, action: int, data: int = 0) -> bytes:
    # 1 start sneak, 2 stop sneak, 4 start sprint, 5 stop sprint (PlayerCommandPacket, id 19)
    return Writer().ubyte(19).int(eid).byte(action).int(data).done()


def pkt_animate_swing(eid: int) -> bytes:
    return Writer().ubyte(18).int(eid).byte(1).done()


def pkt_respawn() -> bytes:
    return Writer().ubyte(205).ubyte(1).done()     # ClientCommandPacket PERFORM_RESPAWN


def pkt_disconnect() -> bytes:
    return Writer().ubyte(255).int(1).done()       # eDisconnect_Quitting
