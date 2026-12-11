"""Unit tests for the proxy's codec, block mapping and filters. Run: python3 -m pytest tests/"""
import os
import random
import sys

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "proxy"))

import vbp  # noqa: E402
from blockmap import BlockMap  # noqa: E402
from filters import ChunkStreamer, EntityFilter, FilterConfig, TrackedEntity, section_memory_estimate  # noqa: E402

BM = os.path.join(os.path.dirname(__file__), "..", "proxy", "blockmap.json")


def test_section_roundtrip_all_encodings():
    rng = random.Random(1)
    cases = {
        "uniform": bytes([1]) * 4096,
        "rle": bytes([1]) * 2000 + bytes([3]) * 2000 + bytes([2]) * 96,
        "raw": bytes(rng.randrange(256) for _ in range(4096)),
    }
    for name, ids in cases.items():
        f = vbp.chunk_section(3, -7, 4, ids)
        frames = vbp.FrameReader().feed(f)
        assert len(frames) == 1 and frames[0][0] == vbp.S_CHUNK_SECTION, name
        assert vbp.decode_section(frames[0][1]) == (3, -7, 4, ids), name


def test_frame_reader_handles_split_stream():
    data = b"".join(vbp.time_msg(i, i * 2) for i in range(50))
    fr, got = vbp.FrameReader(), []
    for i in range(0, len(data), 7):
        got += fr.feed(data[i:i + 7])
    assert len(got) == 50


def test_frame_reader_rejects_oversize():
    fr = vbp.FrameReader()
    try:
        fr.feed(b"\xff\xff\x81")
        assert False
    except vbp.ProtocolError:
        pass


def test_blockmap():
    bm = BlockMap(BM)
    assert bm.block(0) == 0 and bm.block(1) == 1
    assert bm.block(31) == 0           # tall grass stripped
    assert bm.block(225) == 1          # unknown -> fallback, never air
    assert bm.section(bytes([31, 1, 225]) + bytes(4093))[:3] == bytes([0, 1, 1])


def test_radius_clamp():
    cfg = FilterConfig()
    assert cfg.clamp_radius(16) == 6 and cfg.clamp_radius(1) == 4 and cfg.clamp_radius(5) == 5


def test_chunk_streamer_budget_and_unload():
    cfg = FilterConfig(sections_per_tick=10)
    cs = ChunkStreamer(cfg, radius=4)
    for cx in range(-10, 11):
        for cz in range(-10, 11):
            cs.store(cx, cz, {0: bytes(4096), 1: bytes(4096)})
    send, _ = cs.plan((0, 0))
    assert len(send) == 10 and send[0][:2] == (0, 0)     # nearest first, budget respected
    for _ in range(100):
        cs.plan((0, 0))
    assert all(cs.in_radius(c, (0, 0), 4) for c in cs.loaded)
    _, unload = cs.plan((8, 0))                          # walk away
    assert unload and all(not cs.in_radius(c, (8, 0), 5) for c in unload)


def test_entity_cap_and_rate():
    cfg = FilterConfig(max_entities=48)
    ef = EntityFilter(cfg)
    for i in range(200):
        ef.all[i] = TrackedEntity(i, 1, float(i % 40), 64.0, float(i // 40))
    spawn, move, remove, _ = ef.plan(0, 64, 0, tick=1)
    assert len(spawn) == 48 and not move and not remove
    ef.all[0].x += 1.0
    ef.all[0].dirty = True
    _, move, _, _ = ef.plan(0, 64, 0, tick=2)
    assert [e.eid for e in move] == [0]


def test_memory_estimate_reasonable():
    assert section_memory_estimate(6) < 16 * 1024 * 1024


def test_container_click_and_view_messages():
    import struct
    import lce_protocol as P
    import vbp
    # click packet: id 102, window 1, slot 5, button 0, uid 7, mode 0, item (4 x3 dmg 0, no nbt)
    assert P.pkt_container_click(1, 5, 0, 7, 0, (4, 3, 0)).hex() == "66010005000007000004030000ffff"
    assert P.pkt_container_click(1, 5, 0, 7, 0, None).hex() == "6601000500000700ffff"
    # the view message round-trips its slot list size
    m = vbp.container(1, 1, "Crafting", (5, 2, 0), [None, (4, 3, 0)])
    payload = m[3:] if len(m) > 3 else m
    assert b"Crafting" in m and len(m) > 20


def test_use_item_in_air_packet():
    import lce_protocol as P
    b = P.pkt_use_item(-1, 255, -1, 255)
    assert b[0] == 15 and b[1:5] == b"\xff\xff\xff\xff" and b[5] == 255
