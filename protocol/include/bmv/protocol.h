#ifndef BMV_PROTOCOL_H
#define BMV_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
#define BMV_STATIC_ASSERT(cond, msg) static_assert((cond), msg)
extern "C" {
#else
#define BMV_STATIC_ASSERT(cond, msg) _Static_assert((cond), msg)
#endif

/* Protocol version */
#define BMV_PROTOCOL_VERSION     1u

/* 2 MiB large-page chunk geometry (Windows MEM_LARGE_PAGES) */
#define BMV_CHUNK_SIZE           (2u * 1024u * 1024u) /* 2 MiB (0x200000) */
#define BMV_CHUNK_DATA_OFFSET    4096u                /* 4 KiB-aligned payload start on 2 MiB data chunks */
#define BMV_CHUNK_PAYLOAD_SIZE   (BMV_CHUNK_SIZE - BMV_CHUNK_DATA_OFFSET) /* 2,093,056 bytes */

/* 4 KiB standard-page chunk geometry (zero-privilege / fragmentation-proof fallback) */
#define BMV_PAGE4K_SIZE          4096u
#define BMV_PAGE4K_DATA_OFFSET   64u                  /* 64-byte header -> 64-byte aligned payload */
#define BMV_PAGE4K_PAYLOAD_SIZE  (BMV_PAGE4K_SIZE - BMV_PAGE4K_DATA_OFFSET) /* 4,032 bytes */

/* Chunk 0 layout (2 MiB mode: control + inline cursor buffers + Phase 2 inline ring;
 *                 4 KiB mode: control block fits completely inside the single 4 KiB Chunk 0) */
#define BMV_CONTROL_BLOCK_OFFSET 64u
#define BMV_CURSOR_BUF0_OFFSET   4096u
#define BMV_CURSOR_BUF_SIZE      (256u * 1024u)       /* 256 KiB per double-buffered cursor slot */
#define BMV_CURSOR_BUF1_OFFSET   (BMV_CURSOR_BUF0_OFFSET + BMV_CURSOR_BUF_SIZE)
#define BMV_INLINE_RING_OFFSET   (BMV_CURSOR_BUF1_OFFSET + BMV_CURSOR_BUF_SIZE)
#define BMV_INLINE_RING_SIZE     (BMV_CHUNK_SIZE - BMV_INLINE_RING_OFFSET)
#define BMV_ENCODED_SLOT_BYTES   384000u              /* 4 * 384,000 = 1,536,000 <= BMV_INLINE_RING_SIZE */

/* 4 KiB mode cursor chunk allocation: 66 * 4032 = 266,112 >= 262,144 bytes per cursor slot */
#define BMV_4K_CURSOR_CHUNKS_PER_SLOT 66u
#define BMV_4K_CURSOR_TOTAL_CHUNKS    (BMV_4K_CURSOR_CHUNKS_PER_SLOT * 2u) /* 132 chunks: indices 1..132 */
#define BMV_4K_FIRST_DATA_CHUNK       (1u + BMV_4K_CURSOR_TOTAL_CHUNKS)    /* index 133 */

/* Hard safety ceilings enforced by host copy-then-validate readers */
#define BMV_MAX_WIDTH            7680u
#define BMV_MAX_HEIGHT           4320u
#define BMV_MIN_SLOTS            2u
#define BMV_MAX_SLOTS            4u
#define BMV_MAX_CHUNKS_2M        64u                  /* up to 128 MiB */
#define BMV_MAX_CHUNKS_4K        32768u               /* up to 128 MiB */
#define BMV_MAX_CHUNKS           BMV_MAX_CHUNKS_2M
#define BMV_MAX_DIRTY_RECTS      16u
#define BMV_MAX_CURSOR_DIM       256u
#define BMV_MAX_CURSOR_BYTES     BMV_CURSOR_BUF_SIZE
#define BMV_MAX_SLOT_BYTES       (128u * 1024u * 1024u)

/* Non-ASCII 64-bit SplitMix64 invariant keys (zero static strings in guest RAM) */
#define BMV_SIG_K1 UINT64_C(0x9E3779B97F4A7C15)
#define BMV_SIG_K2 UINT64_C(0xBF58476D1CE4E5B9)
#define BMV_SIG_K3 UINT64_C(0x94D049BB133111EB)
#define BMV_SIG_K4 UINT64_C(0xD6E8FEB86659FD93)

typedef enum bmv_chunk_role_t {
    BMV_ROLE_CONTROL    = 0u, /* 2 MiB Control Chunk 0 */
    BMV_ROLE_DATA       = 1u, /* 2 MiB Frame Data Chunk (1..N-1) */
    BMV_ROLE_CONTROL_4K = 2u, /* 4 KiB Control Chunk 0 */
    BMV_ROLE_DATA_4K    = 3u  /* 4 KiB Cursor (1..132) + Frame Data Chunk (133..N-1) */
} bmv_chunk_role_t;

typedef enum bmv_format_t {
    BMV_FMT_NONE        = 0u,
    BMV_FMT_RAW_BGRA    = 1u, /* 32-bit B8G8R8A8_UNORM */
    BMV_FMT_RAW_NV12    = 2u, /* 8-bit Y plane + interleaved half-res UV plane (full-range BT.709) */
    BMV_FMT_H264_ANNEXB = 3u, /* Phase 2: Annex-B H.264 bitstream */
    BMV_FMT_HEVC_ANNEXB = 4u  /* Phase 2: Annex-B HEVC bitstream */
} bmv_format_t;

typedef enum bmv_slot_flags_t {
    BMV_SLOT_FLAG_FULL_FRAME    = (1u << 0),
    BMV_SLOT_FLAG_KEYFRAME      = (1u << 1), /* Phase 2 encoded IDR */
    BMV_SLOT_FLAG_INLINE_CHUNK0 = (1u << 2)  /* Phase 2 payload stored in Chunk 0 inline ring */
} bmv_slot_flags_t;

typedef enum bmv_cursor_type_t {
    BMV_CURSOR_NONE         = 0u,
    BMV_CURSOR_MONOCHROME   = 1u, /* DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME (1-bpp AND+XOR, h=2*display_h) */
    BMV_CURSOR_COLOR        = 2u, /* DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR (32-bit BGRA alpha) */
    BMV_CURSOR_MASKED_COLOR = 3u  /* DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR (alpha 0x00=copy, 0xFF=XOR) */
} bmv_cursor_type_t;

typedef struct bmv_chunk_header_t {
    uint64_t nonce;        /* 0x00: random per-session/chunk 64-bit nonce (never 0) */
    uint64_t sig1;         /* 0x08: bmv_mix64(nonce ^ K1) */
    uint64_t sig2;         /* 0x10: bmv_mix64(sig1  ^ K2) */
    uint64_t sig3;         /* 0x18: bmv_mix64(sig2  ^ K3) */
    uint32_t version;      /* 0x20: BMV_PROTOCOL_VERSION */
    uint32_t chunk_index;  /* 0x24: 0 = control, 1..total_chunks-1 = payload */
    uint32_t total_chunks; /* 0x28: total chunks in this session */
    uint32_t role;         /* 0x2C: bmv_chunk_role_t */
    uint64_t session_id;   /* 0x30: shared random 64-bit session ID across all chunks */
    uint64_t header_crc;   /* 0x38: integrity mix over metadata fields */
} bmv_chunk_header_t;

typedef struct bmv_rect_t {
    uint32_t left;
    uint32_t top;
    uint32_t right;
    uint32_t bottom;
} bmv_rect_t;

typedef struct bmv_slot_desc_t {
    uint64_t   seq;              /* 0x00: frame sequence stored in this slot */
    uint64_t   timestamp_qpc;    /* 0x08: guest QPC timestamp */
    uint32_t   width;            /* 0x10: frame width in pixels */
    uint32_t   height;           /* 0x14: frame height in pixels */
    uint32_t   stride_y;         /* 0x18: bytes per row (BGRA or NV12 Y plane) */
    uint32_t   stride_uv;        /* 0x1C: bytes per row (NV12 UV plane; 0 otherwise) */
    uint32_t   payload_bytes;    /* 0x20: total payload bytes written for this slot */
    uint32_t   format;           /* 0x24: bmv_format_t */
    uint32_t   flags;            /* 0x28: bmv_slot_flags_t bitmask */
    uint32_t   dirty_rect_count; /* 0x2C: [0..BMV_MAX_DIRTY_RECTS] */
    uint32_t   uv_offset;        /* 0x30: byte offset of UV plane inside slot (NV12) */
    uint32_t   reserved[3];      /* 0x34..0x3F */
    bmv_rect_t dirty_rects[BMV_MAX_DIRTY_RECTS]; /* 0x40..0x13F */
} bmv_slot_desc_t;

typedef struct bmv_cursor_state_t {
    uint64_t shape_seq;     /* 0x00: increments on bitmap change; slot = shape_seq & 1 */
    int32_t  x;             /* 0x08: cursor X in desktop coordinates */
    int32_t  y;             /* 0x0C: cursor Y in desktop coordinates */
    uint32_t visible;       /* 0x10: 0 = hidden, 1 = visible */
    uint32_t shape_type;    /* 0x14: bmv_cursor_type_t */
    uint32_t shape_w;       /* 0x18: bitmap width in pixels */
    uint32_t shape_h;       /* 0x1C: raw DXGI bitmap height (2*display_h for MONOCHROME) */
    uint32_t shape_pitch;   /* 0x20: bytes per row in raw DXGI bitmap */
    uint32_t shape_bytes;   /* 0x24: total bytes in cursor buffer slot */
    int32_t  hot_x;         /* 0x28: hotspot X */
    int32_t  hot_y;         /* 0x2C: hotspot Y */
    uint64_t timestamp_qpc; /* 0x30: QPC timestamp of last cursor update */
    uint64_t reserved;      /* 0x38: 0 */
} bmv_cursor_state_t;

typedef struct bmv_control_block_t {
    /* Cache line 0 (0x000..0x03F): frame publication counter */
    uint64_t frame_seq;
    uint64_t qpc_freq;
    uint64_t frame_pad[6];

    /* Cache line 1 (0x040..0x07F): independent hardware cursor publication counter */
    uint64_t cursor_seq;
    uint64_t cursor_pad[7];

    /* Cache line 2 (0x080..0x0BF): active stream geometry & ring layout */
    uint32_t width;
    uint32_t height;
    uint32_t refresh_mhz;   /* e.g. 120000 for 120.000 Hz */
    uint32_t format;        /* active bmv_format_t */
    uint32_t slot_count;    /* [BMV_MIN_SLOTS..BMV_MAX_SLOTS] */
    uint32_t slot_bytes;    /* stride per slot in virtual payload space */
    uint32_t flags;         /* global flags */
    uint32_t reserved0;
    uint64_t reserved1[4];

    /* Cache line 3 (0x0C0..0x0FF): hardware cursor state */
    bmv_cursor_state_t cursor;

    /* Cache lines 4..23 (0x100..0x5FF): frame slot descriptors */
    bmv_slot_desc_t slots[BMV_MAX_SLOTS];

    /* Cache lines 24..27 (0x600..0x6FF): reserved for optional extensions (e.g., audio) */
    uint8_t ext_reserved[256];
} bmv_control_block_t;

/* Compile-time ABI layout verification across Linux & Windows compilers */
BMV_STATIC_ASSERT(sizeof(bmv_chunk_header_t) == 64u, "bmv_chunk_header_t must be 64 bytes");
BMV_STATIC_ASSERT(sizeof(bmv_rect_t) == 16u, "bmv_rect_t must be 16 bytes");
BMV_STATIC_ASSERT(sizeof(bmv_slot_desc_t) == 320u, "bmv_slot_desc_t must be 320 bytes");
BMV_STATIC_ASSERT(sizeof(bmv_cursor_state_t) == 64u, "bmv_cursor_state_t must be 64 bytes");
BMV_STATIC_ASSERT(sizeof(bmv_control_block_t) == 1792u, "bmv_control_block_t must be 1792 bytes");
BMV_STATIC_ASSERT(offsetof(bmv_control_block_t, frame_seq) == 0x000u, "frame_seq offset");
BMV_STATIC_ASSERT(offsetof(bmv_control_block_t, cursor_seq) == 0x040u, "cursor_seq offset");
BMV_STATIC_ASSERT(offsetof(bmv_control_block_t, width) == 0x080u, "width offset");
BMV_STATIC_ASSERT(offsetof(bmv_control_block_t, cursor) == 0x0C0u, "cursor offset");
BMV_STATIC_ASSERT(offsetof(bmv_control_block_t, slots) == 0x100u, "slots offset");
BMV_STATIC_ASSERT(offsetof(bmv_control_block_t, ext_reserved) == 0x600u, "ext_reserved offset");
BMV_STATIC_ASSERT(BMV_CONTROL_BLOCK_OFFSET + sizeof(bmv_control_block_t) <= BMV_PAGE4K_SIZE,
                  "control block must fit inside a single 4 KiB page");
BMV_STATIC_ASSERT(BMV_4K_CURSOR_CHUNKS_PER_SLOT * BMV_PAGE4K_PAYLOAD_SIZE >= BMV_CURSOR_BUF_SIZE,
                  "4K cursor slot chunks must cover full 256 KiB cursor buffer");
BMV_STATIC_ASSERT(BMV_INLINE_RING_OFFSET < BMV_CHUNK_SIZE, "inline ring must fit inside Chunk 0");

static inline uint64_t bmv_mix64(uint64_t x) {
    x = (x ^ (x >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
    x = (x ^ (x >> 27)) * UINT64_C(0x94D049BB133111EB);
    return x ^ (x >> 31);
}

static inline int bmv_role_is_4k(uint32_t role) {
    return role == (uint32_t)BMV_ROLE_CONTROL_4K || role == (uint32_t)BMV_ROLE_DATA_4K;
}

static inline int bmv_format_is_encoded(uint32_t fmt) {
    return fmt == (uint32_t)BMV_FMT_H264_ANNEXB || fmt == (uint32_t)BMV_FMT_HEVC_ANNEXB;
}

static inline uint64_t bmv_compute_header_crc(const bmv_chunk_header_t *hdr) {
    uint64_t meta = (((uint64_t)hdr->total_chunks << 32) | (uint64_t)hdr->chunk_index) ^
                    ((uint64_t)hdr->role << 48) ^
                    ((uint64_t)hdr->version << 16);
    return bmv_mix64(hdr->session_id ^ meta ^ BMV_SIG_K4);
}

static inline void bmv_fill_chunk_header(bmv_chunk_header_t *hdr,
                                         uint64_t session_id,
                                         uint64_t chunk_nonce,
                                         uint32_t chunk_index,
                                         uint32_t total_chunks,
                                         bmv_chunk_role_t role) {
    hdr->nonce        = chunk_nonce;
    hdr->sig1         = bmv_mix64(chunk_nonce ^ BMV_SIG_K1);
    hdr->sig2         = bmv_mix64(hdr->sig1   ^ BMV_SIG_K2);
    hdr->sig3         = bmv_mix64(hdr->sig2   ^ BMV_SIG_K3);
    hdr->version      = BMV_PROTOCOL_VERSION;
    hdr->chunk_index  = chunk_index;
    hdr->total_chunks = total_chunks;
    hdr->role         = (uint32_t)role;
    hdr->session_id   = session_id;
    hdr->header_crc   = bmv_compute_header_crc(hdr);
}

static inline int bmv_verify_chunk_header(const bmv_chunk_header_t *hdr) {
    if (hdr->nonce == 0u || hdr->session_id == 0u) {
        return 0;
    }
    const uint64_t s1 = bmv_mix64(hdr->nonce ^ BMV_SIG_K1);
    if (hdr->sig1 != s1) {
        return 0;
    }
    const uint64_t s2 = bmv_mix64(s1 ^ BMV_SIG_K2);
    if (hdr->sig2 != s2) {
        return 0;
    }
    const uint64_t s3 = bmv_mix64(s2 ^ BMV_SIG_K3);
    if (hdr->sig3 != s3) {
        return 0;
    }
    if (hdr->version != BMV_PROTOCOL_VERSION) {
        return 0;
    }
    const int is_4k = bmv_role_is_4k(hdr->role);
    const uint32_t max_chunks = is_4k ? BMV_MAX_CHUNKS_4K : BMV_MAX_CHUNKS_2M;
    if (hdr->total_chunks == 0u || hdr->total_chunks > max_chunks) {
        return 0;
    }
    if (hdr->chunk_index >= hdr->total_chunks) {
        return 0;
    }
    if (is_4k) {
        if (hdr->chunk_index == 0u && hdr->role != (uint32_t)BMV_ROLE_CONTROL_4K) {
            return 0;
        }
        if (hdr->chunk_index > 0u && hdr->role != (uint32_t)BMV_ROLE_DATA_4K) {
            return 0;
        }
    } else {
        if (hdr->chunk_index == 0u && hdr->role != (uint32_t)BMV_ROLE_CONTROL) {
            return 0;
        }
        if (hdr->chunk_index > 0u && hdr->role != (uint32_t)BMV_ROLE_DATA) {
            return 0;
        }
    }
    if (hdr->header_crc != bmv_compute_header_crc(hdr)) {
        return 0;
    }
    return 1;
}

static inline uint32_t bmv_calc_data_chunks_needed(uint32_t slot_bytes, uint32_t slot_count) {
    const uint64_t total_payload = (uint64_t)slot_bytes * (uint64_t)slot_count;
    if (total_payload == 0u) {
        return 0u;
    }
    return (uint32_t)((total_payload + (uint64_t)BMV_CHUNK_PAYLOAD_SIZE - 1u) /
                      (uint64_t)BMV_CHUNK_PAYLOAD_SIZE);
}

static inline uint32_t bmv_calc_data_chunks_needed_4k(uint32_t slot_bytes, uint32_t slot_count) {
    const uint64_t total_payload = (uint64_t)slot_bytes * (uint64_t)slot_count;
    if (total_payload == 0u) {
        return 0u;
    }
    return (uint32_t)((total_payload + (uint64_t)BMV_PAGE4K_PAYLOAD_SIZE - 1u) /
                      (uint64_t)BMV_PAGE4K_PAYLOAD_SIZE);
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* BMV_PROTOCOL_H */
