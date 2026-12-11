#include "world.h"
#include <stdlib.h>

World::World(uint32_t max_sections) : pool_cap_(max_sections) {
    pool_ = (uint8_t*)malloc((size_t)max_sections * VBP_SECTION_VOLUME);
    if (!pool_) pool_cap_ = 0;
    free_.reserve(pool_cap_);
    for (int32_t i = (int32_t)pool_cap_ - 1; i >= 0; i--) free_.push_back(i);
    columns_.reserve(256);
    entities.reserve(64);
}

World::~World() { free(pool_); }

void World::free_section(int32_t slot) { if (slot >= 0) { free_.push_back(slot); sections_loaded--; } }

template <typename T> static bool rd(const uint8_t*& p, const uint8_t* end, T& out) {
    if (p + sizeof(T) > end) return false;
    memcpy(&out, p, sizeof(T));
    p += sizeof(T);
    return true;
}

bool World::on_section(const uint8_t* p, uint16_t len) {
    const uint8_t* end = p + len;
    int32_t cx, cz; uint8_t sy, enc; uint16_t n;
    if (!rd(p, end, cx) || !rd(p, end, cz) || !rd(p, end, sy) || !rd(p, end, enc) || !rd(p, end, n)) return false;
    if (sy >= 16 || p + n > end) return false;

    uint64_t key = chunk_key(cx, cz);
    auto it = columns_.find(key);
    if (it == columns_.end()) {
        Column c; for (int i = 0; i < 16; i++) c.slot[i] = -1;
        it = columns_.emplace(key, c).first;
    }
    int32_t& slot = it->second.slot[sy];
    if (slot < 0) {
        if (free_.empty()) { sections_dropped++; return true; }   // pool exhausted
        slot = free_.back(); free_.pop_back();
        sections_loaded++;
    }
    uint8_t* dst = pool_ + (size_t)slot * VBP_SECTION_VOLUME;

    switch (enc) {
    case VBP_ENC_UNIFORM:
        if (n < 1) return false;
        memset(dst, p[0], VBP_SECTION_VOLUME);
        break;
    case VBP_ENC_RAW:
        if (n != VBP_SECTION_VOLUME) return false;
        memcpy(dst, p, VBP_SECTION_VOLUME);
        break;
    case VBP_ENC_RLE: {
        uint32_t o = 0;
        for (uint16_t i = 0; i + 1 < n; i += 2) {
            uint8_t run = p[i], id = p[i + 1];
            if (o + run > VBP_SECTION_VOLUME) return false;   // overflow guard
            memset(dst + o, id, run);
            o += run;
        }
        if (o != VBP_SECTION_VOLUME) return false;
        break;
    }
    default:
        return false;
    }
    dirty_.push_back(key);
    return true;
}

bool World::handle(uint8_t type, const uint8_t* p, uint16_t len, uint64_t now_us) {
    const uint8_t* end = p + len;
    switch (type) {
    case VBP_S_WELCOME:
        if (len < sizeof(welcome)) return false;
        memcpy(&welcome, p, sizeof(welcome));
        joined = true;
        clock.on_server_tick(welcome.server_tick, now_us);
        return true;

    case VBP_S_PLAYER_STATE:
        if (len < sizeof(last_state)) return false;
        memcpy(&last_state, p, sizeof(last_state));
        clock.on_server_tick(last_state.server_tick, now_us);
        if (last_state.teleport) teleport_now = true;
        return true;

    case VBP_S_CHUNK_SECTION:
        return on_section(p, len);

    case VBP_S_CHUNK_UNLOAD: {
        int32_t cx, cz;
        if (!rd(p, end, cx) || !rd(p, end, cz)) return false;
        auto it = columns_.find(chunk_key(cx, cz));
        if (it != columns_.end()) {
            for (int i = 0; i < 16; i++) free_section(it->second.slot[i]);
            columns_.erase(it);
            chunks_unloaded++;
            dirty_.push_back(chunk_key(cx, cz));
        }
        return true;
    }

    case VBP_S_BLOCK_SET: {
        int32_t x, z; int16_t y; uint8_t id, meta;
        if (!rd(p, end, x) || !rd(p, end, y) || !rd(p, end, z) || !rd(p, end, id) || !rd(p, end, meta)) return false;
        if (y < 0 || y >= 256) return true;
        auto it = columns_.find(chunk_key(x >> 4, z >> 4));
        if (it == columns_.end()) return true;
        int32_t& slot = it->second.slot[y >> 4];
        if (slot < 0) {
            if (id == 0 || free_.empty()) return true;
            slot = free_.back(); free_.pop_back(); sections_loaded++;
            memset(pool_ + (size_t)slot * VBP_SECTION_VOLUME, 0, VBP_SECTION_VOLUME);
        }
        pool_[(size_t)slot * VBP_SECTION_VOLUME + (((y & 15) * 16 + (z & 15)) * 16 + (x & 15))] = id;
        block_updates++;
        dirty_.push_back(chunk_key(x >> 4, z >> 4));
        return true;
    }

    case VBP_S_ENTITY_SPAWN: {
        uint32_t eid; uint16_t vt; float x, y, z; int8_t yaw, pitch;
        if (!rd(p, end, eid) || !rd(p, end, vt) || !rd(p, end, x) || !rd(p, end, y) || !rd(p, end, z) ||
            !rd(p, end, yaw) || !rd(p, end, pitch)) return false;
        RemoteEntity& e = entities[eid];
        e.eid = eid; e.vita_type = vt; e.interp = EntityInterp();
        uint32_t t = (uint32_t)clock.now(now_us);
        e.interp.push(Snapshot{t, x, y, z, yaw * 360.0f / 256.0f, pitch * 360.0f / 256.0f});
        if (entities.size() > max_entities_seen) max_entities_seen = (uint32_t)entities.size();
        return true;
    }

    case VBP_S_ENTITY_MOVE: {
        uint32_t eid, tick; float x, y, z; int8_t yaw, pitch;
        if (!rd(p, end, eid) || !rd(p, end, tick) || !rd(p, end, x) || !rd(p, end, y) || !rd(p, end, z) ||
            !rd(p, end, yaw) || !rd(p, end, pitch)) return false;
        auto it = entities.find(eid);
        if (it != entities.end())
            it->second.interp.push(Snapshot{tick, x, y, z, yaw * 360.0f / 256.0f, pitch * 360.0f / 256.0f});
        return true;
    }

    case VBP_S_CONTAINER: {
        if (len < 4) return false;
        uint8_t window = p[0], type = p[1], n = p[2], tl = p[3];
        if (tl > 63 || len < 4u + tl + 5u + n * 5u) return false;
        Container& c = container;
        if (type == 255) { c.open = false; return true; }
        c.open = true; c.window = window; c.type = type; c.n = n;
        memcpy(c.title, p + 4, tl); c.title[tl] = 0;
        const uint8_t* q = p + 4 + tl;
        auto rdslot = [](const uint8_t* s) { HotSlot h; h.id = (uint16_t)(s[0] | (s[1] << 8)); h.count = s[2]; h.dmg = (uint16_t)(s[3] | (s[4] << 8)); return h; };
        c.cursor = rdslot(q); q += 5;
        for (int i = 0; i < n; i++, q += 5) c.slots[i] = rdslot(q);
        return true;
    }

    case VBP_S_ENTITY_EVENT: {
        uint32_t eid; uint8_t ev;
        if (!rd(p, end, eid) || !rd(p, end, ev)) return false;
        auto it = entities.find(eid);
        if (it != entities.end() && (ev == 2 || ev == 3)) it->second.hurt_until_us = now_us + 500000ull;
        return true;
    }

    case VBP_S_HOTBAR: {
        if (len < 45) return false;
        for (int i = 0; i < 9; i++) {
            const uint8_t* q = p + i * 5;
            hotbar[i].id = (uint16_t)(q[0] | (q[1] << 8));
            hotbar[i].count = q[2];
            hotbar[i].dmg = (uint16_t)(q[3] | (q[4] << 8));
        }
        return true;
    }

    case VBP_S_ENTITY_ITEM: {
        uint32_t eid; uint16_t item, dmg;
        if (!rd(p, end, eid) || !rd(p, end, item) || !rd(p, end, dmg)) return false;
        auto it = entities.find(eid);
        if (it != entities.end()) { it->second.item_id = item; it->second.item_dmg = dmg; }
        return true;
    }

    case VBP_S_ENTITY_REMOVE: {
        uint32_t eid;
        if (!rd(p, end, eid)) return false;
        entities.erase(eid);
        return true;
    }

    case VBP_S_TIME: {
        uint32_t tick;
        if (!rd(p, end, tick) || !rd(p, end, day_time)) return false;
        return true;
    }

    case VBP_S_CHAT: {
        if (len < 1) return false;
        uint8_t n = p[0];
        if (n > len - 1) n = (uint8_t)(len - 1);
        memcpy(last_chat, p + 1, n);
        last_chat[n] = 0;
        for (int i = 5; i > 0; i--) chat[i] = chat[i - 1];
        size_t m = n < 127 ? n : 127;
        memcpy(chat[0].text, p + 1, m); chat[0].text[m] = 0; chat[0].at_us = now_us;
        return true;
    }

    case VBP_S_PONG:
    case VBP_S_KICK:             // handled by NetClient
        return true;

    default:
        unknown_msgs++;          // forward-compatible: ignore unknown message types
        return true;
    }
}

const uint8_t* World::section(int cx, int sy, int cz) const {
    if (sy < 0 || sy >= 16) return nullptr;
    auto it = columns_.find(chunk_key(cx, cz));
    if (it == columns_.end()) return nullptr;
    int32_t slot = it->second.slot[sy];
    return slot < 0 ? nullptr : pool_ + (size_t)slot * VBP_SECTION_VOLUME;
}

uint8_t World::block(int x, int y, int z) const {
    if (y < 0 || y >= 256) return 0;
    auto it = columns_.find(chunk_key(x >> 4, z >> 4));
    if (it == columns_.end()) return 0;
    int32_t slot = it->second.slot[y >> 4];
    if (slot < 0) return 0;
    return pool_[(size_t)slot * VBP_SECTION_VOLUME + (((y & 15) * 16 + (z & 15)) * 16 + (x & 15))];
}
