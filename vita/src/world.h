// Client-side world + entity store, fed by VBP frames.
//
// Memory is bounded and allocated once at startup: a fixed pool of 16^3 sections
// (1 byte per block = Vita asset id). Radius 6 needs ~2.5k sections worst case,
// so the default pool is 3072 sections = 12 MB. If the pool ever runs out the
// section is dropped and counted rather than calling malloc mid-game.
#pragma once
#include <stdint.h>
#include <string.h>
#include <unordered_map>
#include <vector>
#include "../../protocol/vbp.h"
#include "tick_sync.h"

struct RemoteEntity {
    uint32_t eid;
    uint16_t vita_type;
    uint16_t item_id = 0, item_dmg = 0;     // dropped items only
    uint64_t hurt_until_us = 0;             // red flash after taking damage
    EntityInterp interp;
};

class World {
public:
    explicit World(uint32_t max_sections = 3072);
    ~World();

    // Feed one received frame. Returns false if the payload was malformed.
    bool handle(uint8_t type, const uint8_t* p, uint16_t len, uint64_t now_us);

    // Block query (returns 0/air for unloaded space).
    uint8_t block(int x, int y, int z) const;

    // Raw 16^3 section (YZX order, 1 byte/block) or nullptr if not loaded.
    const uint8_t* section(int cx, int sy, int cz) const;

    // Called once per frame; dirty chunks are what your mesher should rebuild.
    std::vector<uint64_t>& dirty_chunks() { return dirty_; }
    static uint64_t chunk_key(int32_t cx, int32_t cz) { return ((uint64_t)(uint32_t)cx << 32) | (uint32_t)cz; }

    // State
    ServerClock clock;
    vbp_welcome_t welcome{};
    bool joined = false;
    vbp_player_state_t last_state{};
    bool teleport_now = false;          // set when a teleport snap arrives; game clears it
    uint32_t day_time = 0;
    std::unordered_map<uint32_t, RemoteEntity> entities;
    char last_chat[256] = {0};
    struct ChatLine { char text[128]; uint64_t at_us; };
    struct HotSlot { uint16_t id; uint8_t count; uint16_t dmg; };
    HotSlot hotbar[9] = {};
    ChatLine chat[6] = {};
    struct Container {
        bool open = false;
        uint8_t window = 0, type = 0, n = 0;
        char title[64] = {0};
        HotSlot cursor{};
        HotSlot slots[255] = {};
    } container;              // newest at chat[0]


    // Stats
    uint32_t sections_loaded = 0, sections_dropped = 0, chunks_unloaded = 0, block_updates = 0;
    uint32_t max_entities_seen = 0, unknown_msgs = 0;

private:
    struct Column { int32_t slot[16]; };          // section slot per sy (-1 = none)
    uint8_t* alloc_section();
    void free_section(int32_t slot);
    bool on_section(const uint8_t* p, uint16_t len);

    uint8_t* pool_ = nullptr;
    uint32_t pool_cap_;
    std::vector<int32_t> free_;
    std::unordered_map<uint64_t, Column> columns_;
    std::vector<uint64_t> dirty_;
};
