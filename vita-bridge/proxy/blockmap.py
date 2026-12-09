"""PC (neoLegacy) block/entity id -> Vita asset id mapping.

Design:
  * The mapping lives in blockmap.json so it can be regenerated from neoLegacy's
    Tile registry without touching code (see tools note in README).
  * At load time it is compiled into a 256-byte translation table, so translating
    a whole 4096-block section is one bytes.translate() call (C speed, ~2 us).
  * Anything the Vita has no asset for falls back to a visually similar block,
    never to air, so players don't fall through unknown terrain.
"""
from __future__ import annotations

import json
from pathlib import Path


class BlockMap:
    def __init__(self, path: str | Path):
        cfg = json.loads(Path(path).read_text())
        self.fallback_block = int(cfg.get("fallback_block", 1))
        self.fallback_entity = int(cfg.get("fallback_entity", 0))

        table = bytearray(range(256))      # identity by default (ids < 256 shared)
        known = set(int(k) for k in cfg.get("identity_ids", []))
        for pc_id in range(256):
            if pc_id not in known:
                table[pc_id] = self.fallback_block
        for pc, vita in cfg.get("blocks", {}).items():
            table[int(pc)] = int(vita)
        table[0] = 0                       # air is always air
        self._table = bytes(table)
        self.entities = {int(k): int(v) for k, v in cfg.get("entities", {}).items()}
        self.vita_block_count = int(cfg.get("vita_block_count", 256))

    def block(self, pc_id: int) -> int:
        if 0 <= pc_id < 256:
            return self._table[pc_id]
        return self.fallback_block

    def section(self, pc_ids: bytes) -> bytes:
        """Translate 4096 PC block ids (u8 each) to Vita ids."""
        return pc_ids.translate(self._table)

    def entity(self, pc_type: int) -> int:
        return self.entities.get(pc_type, self.fallback_entity)
