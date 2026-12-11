/*
 * VBP - Vita Bridge Protocol, version 1
 * Shared wire definitions between the PC proxy (proxy/vbp.py) and the Vita client.
 *
 * Framing (TCP stream):
 *   u16  length   little-endian, number of bytes that follow (type + payload)
 *   u8   type     VBP_* message id
 *   ...  payload  fixed layout below, all integers little-endian, floats IEEE754 LE
 *
 * Both the Vita (ARMv7) and x86-64 PCs are little-endian, so the client can
 * memcpy fields directly. Keep this file and proxy/vbp.py in sync.
 */
#ifndef VBP_H
#define VBP_H

#include <stdint.h>

#define VBP_VERSION         1
#define VBP_DEFAULT_PORT    25570
#define VBP_MAX_FRAME       16384   /* hard cap on length field; larger = protocol error */
#define VBP_HEADER_SIZE     3       /* u16 length + u8 type */
#define VBP_NAME_LEN        16
#define VBP_TICK_RATE       20      /* server ticks per second */
#define VBP_SECTION_VOLUME  4096    /* 16x16x16 blocks */

/* ---------- Client -> Proxy ---------- */
enum {
    VBP_C_HELLO   = 0x01, /* u16 version, u8 view_radius_req, char name[16]            */
    VBP_C_INPUT   = 0x02, /* vbp_input_t                                               */
    VBP_C_ACTION  = 0x03, /* vbp_action_t                                              */
    VBP_C_PING    = 0x04, /* u32 client_time_ms                                        */
    VBP_C_CHAT    = 0x05, /* u8 len, utf8[len]                                         */
    VBP_C_BYE     = 0x06  /* empty                                                     */
};

/* ---------- Proxy -> Client ---------- */
enum {
    VBP_S_WELCOME        = 0x81, /* vbp_welcome_t                                      */
    VBP_S_CHUNK_SECTION  = 0x82, /* i32 cx, i32 cz, u8 sy, u8 enc, u16 n, data[n]      */
    VBP_S_CHUNK_UNLOAD   = 0x83, /* i32 cx, i32 cz                                     */
    VBP_S_BLOCK_SET      = 0x84, /* i32 x, i16 y, i32 z, u8 vita_id, u8 meta           */
    VBP_S_ENTITY_SPAWN   = 0x85, /* u32 eid, u16 vita_type, f32 x,y,z, i8 yaw, i8 pitch*/
    VBP_S_ENTITY_MOVE    = 0x86, /* u32 eid, u32 tick, f32 x,y,z, i8 yaw, i8 pitch      */
    VBP_S_ENTITY_REMOVE  = 0x87, /* u32 eid                                            */
    VBP_S_PLAYER_STATE   = 0x88, /* vbp_player_state_t                                 */
    VBP_S_TIME           = 0x89, /* u32 server_tick, u32 day_time                      */
    VBP_S_CHAT           = 0x8A, /* u8 len, utf8[len]                                  */
    VBP_S_KICK           = 0x8B, /* u8 len, utf8[len]  (connection closes after)       */
    VBP_S_PONG           = 0x8C, /* u32 client_time_ms, u32 server_tick                */
    VBP_S_ENTITY_ITEM    = 0x8D, /* u32 eid, u16 item_id, u16 damage (dropped item stacks) */
    VBP_S_HOTBAR         = 0x8E, /* 9 x { u16 item_id, u8 count, u16 damage } (id 0 = empty) */
    VBP_S_ENTITY_EVENT   = 0x8F, /* u32 eid, u8 event (2 = hurt, 3 = death) */
    VBP_S_CONTAINER      = 0x90  /* u8 window, u8 type (254 inventory, 255 closed), u8 n, u8 title_len, title, cursor(5), n x item(5) */
};

/* Chunk section encodings (VBP_S_CHUNK_SECTION.enc) */
enum {
    VBP_ENC_UNIFORM = 0, /* data = 1 byte: every block in the section has this vita_id     */
    VBP_ENC_RLE     = 1, /* data = pairs (u8 run_len 1..255, u8 vita_id), YZX order          */
    VBP_ENC_RAW     = 2  /* data = 4096 bytes vita_id, index = (y*16 + z)*16 + x             */
};

/* Input button bits (vbp_input_t.buttons) */
enum {
    VBP_BTN_JUMP   = 1 << 0,
    VBP_BTN_SNEAK  = 1 << 1,
    VBP_BTN_SPRINT = 1 << 2,
    VBP_BTN_ATTACK = 1 << 3,
    VBP_BTN_USE    = 1 << 4
};

/* Action types (vbp_action_t.type) */
enum {
    VBP_ACT_DIG_START  = 0,
    VBP_ACT_DIG_CANCEL = 1,
    VBP_ACT_DIG_FINISH = 2,
    VBP_ACT_PLACE      = 3,
    VBP_ACT_SELECT_SLOT= 4,
    VBP_ACT_RESPAWN    = 5,
    VBP_ACT_DROP       = 6,     /* slot field: 0 = drop one, 1 = drop whole stack */
    VBP_ACT_ATTACK     = 7,     /* x field = target entity id */
    VBP_ACT_CLICK      = 8,     /* x = container slot, slot = button (0 left, 1 right), face = mode (0 pick up, 1 shift-click) */
    VBP_ACT_CLOSE      = 9,     /* close the open container */
    VBP_ACT_OPEN_INV   = 10,    /* open the player inventory */
    VBP_ACT_USE_ITEM   = 11     /* use the held item in the air (eat, throw) */
};

#if defined(__GNUC__)
#  define VBP_PACKED __attribute__((packed))
#else
#  define VBP_PACKED
#  pragma pack(push, 1)
#endif

/* Legacy-era servers are client-authoritative for movement (the client sends
 * absolute positions and the server sanity-checks them), so the Vita runs its
 * own lightweight physics against its local chunk copy and sends the result. */
typedef struct VBP_PACKED {
    uint32_t seq;        /* increments per input frame; echoed back as ack_seq */
    uint32_t client_tick;/* client's estimate of server tick when sampled       */
    float    x, y, z;    /* feet position after local physics                   */
    float    yaw;        /* degrees                                              */
    float    pitch;      /* degrees, clamped -90..90                             */
    uint16_t buttons;    /* VBP_BTN_* bitmask                                    */
    uint8_t  on_ground;
} vbp_input_t;           /* 31 bytes */

typedef struct VBP_PACKED {
    uint8_t  type;       /* VBP_ACT_*                     */
    int32_t  x;
    int16_t  y;
    int32_t  z;
    uint8_t  face;       /* 0..5 = -Y +Y -Z +Z -X +X      */
    uint8_t  slot;       /* hotbar slot 0..8              */
} vbp_action_t;          /* 13 bytes */

typedef struct VBP_PACKED {
    uint32_t player_eid;
    uint32_t server_tick;
    float    x, y, z;
    uint8_t  view_radius; /* granted radius (proxy may lower the request) */
    uint8_t  gamemode;
} vbp_welcome_t;          /* 22 bytes */

typedef struct VBP_PACKED {
    uint32_t server_tick;
    uint32_t ack_seq;     /* last vbp_input_t.seq the proxy applied */
    float    x, y, z;
    float    yaw, pitch;
    uint8_t  health;      /* half-hearts 0..20 */
    uint8_t  food;
    uint8_t  on_ground;
    uint8_t  teleport;    /* 1 = server correction: snap, drop pending prediction */
} vbp_player_state_t;     /* 32 bytes */

#if !defined(__GNUC__)
#  pragma pack(pop)
#endif

#ifdef __cplusplus
static_assert(sizeof(vbp_input_t) == 31, "vbp_input_t layout");
static_assert(sizeof(vbp_action_t) == 13, "vbp_action_t layout");
static_assert(sizeof(vbp_welcome_t) == 22, "vbp_welcome_t layout");
static_assert(sizeof(vbp_player_state_t) == 32, "vbp_player_state_t layout");
#endif

#endif /* VBP_H */
