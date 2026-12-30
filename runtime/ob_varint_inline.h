#ifndef OMNIBUF_NANO_VARINT_INLINE_H
#define OMNIBUF_NANO_VARINT_INLINE_H

#include "ob_varint.h"

#if (defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && \
     __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__) || \
    defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86) || \
    defined(__aarch64__) || defined(__ARMEL__)
#define OB_LITTLE_ENDIAN 1
#else
#define OB_LITTLE_ENDIAN 0
#endif

#ifndef OB_ENABLE_FAST_PATH
#if defined(__OPTIMIZE_SIZE__)
#define OB_ENABLE_FAST_PATH 0
#else
#define OB_ENABLE_FAST_PATH 1
#endif
#endif

#if !defined(__OPTIMIZE_SIZE__) && (defined(__GNUC__) || defined(__clang__))
#define OB_HOT_INLINE static inline __attribute__((always_inline))
#define OB_COLD_NOINLINE __attribute__((noinline))
#else
#define OB_HOT_INLINE static inline
#define OB_COLD_NOINLINE
#endif

#if defined(__GNUC__) || defined(__clang__)
#define OB_MAYBE_UNUSED __attribute__((unused))
#else
#define OB_MAYBE_UNUSED
#endif

static inline uint16_t ob_load_le16(const uint8_t *p) {
#if OB_LITTLE_ENDIAN
    uint16_t v;
    memcpy(&v, p, sizeof(v));
    return v;
#else
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
#endif
}

static inline uint32_t ob_load_le32(const uint8_t *p) {
#if OB_LITTLE_ENDIAN
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
#else
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
#endif
}

static inline uint64_t ob_load_le64(const uint8_t *p) {
#if OB_LITTLE_ENDIAN
    uint64_t v;
    memcpy(&v, p, sizeof(v));
    return v;
#else
    return (uint64_t)p[0]
         | ((uint64_t)p[1] << 8)
         | ((uint64_t)p[2] << 16)
         | ((uint64_t)p[3] << 24)
         | ((uint64_t)p[4] << 32)
         | ((uint64_t)p[5] << 40)
         | ((uint64_t)p[6] << 48)
         | ((uint64_t)p[7] << 56);
#endif
}

static inline void ob_store_le16(uint8_t *p, uint16_t v) {
#if OB_LITTLE_ENDIAN
    memcpy(p, &v, sizeof(v));
#else
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
#endif
}

static inline void ob_store_le32(uint8_t *p, uint32_t v) {
#if OB_LITTLE_ENDIAN
    memcpy(p, &v, sizeof(v));
#else
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
#endif
}

static inline void ob_store_le64(uint8_t *p, uint64_t v) {
#if OB_LITTLE_ENDIAN
    memcpy(p, &v, sizeof(v));
#else
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
    p[4] = (uint8_t)((v >> 32) & 0xFFu);
    p[5] = (uint8_t)((v >> 40) & 0xFFu);
    p[6] = (uint8_t)((v >> 48) & 0xFFu);
    p[7] = (uint8_t)((v >> 56) & 0xFFu);
#endif
}

static inline uint64_t ob_zigzag_encode_inline(int64_t n) {
    /* Avoid UB from left-shifting negative signed integers in C99. */
    uint64_t u = (uint64_t)n;
    uint64_t mask = (n < 0) ? UINT64_MAX : 0u;
    return (u << 1) ^ mask;
}

static inline int64_t ob_zigzag_decode_inline(uint64_t u) {
    /* Avoid UB/implementation-defined cast on INT64_MIN. */
    if ((u & 1u) != 0u) {
        return -(int64_t)(u >> 1) - 1;
    }
    return (int64_t)(u >> 1);
}

static inline size_t ob_varint_size_inline(uint64_t v) {
    if (v <= 127u) {
        return 1u;
    }
    if (v <= 16383u) {
        return 2u;
    }
    if (v <= 536870911UL) {
        return 4u;
    }
    return 9u;
}

/* Encode a Prefix-Varint into [p, end). Returns updated pointer or NULL if full. */
OB_HOT_INLINE uint8_t *ob_varint_encode_buf(uint8_t *p, uint8_t *end, uint64_t v) {
    size_t rem = (size_t)(end - p);
    if (v <= 127u) {
        if (rem < 1u) {
            return NULL;
        }
        p[0] = (uint8_t)((v << 1) | 1u);
        return p + 1u;
    }
    if (v <= 16383u) {
        if (rem < 2u) {
            return NULL;
        }
        ob_store_le16(p, (uint16_t)((v << 2) | 2u));
        return p + 2u;
    }
    if (v <= 536870911UL) {
        if (rem < 4u) {
            return NULL;
        }
        ob_store_le32(p, (uint32_t)((v << 3) | 4u));
        return p + 4u;
    }
    if (rem < 9u) {
        return NULL;
    }
    p[0] = 0x00u;
    ob_store_le64(p + 1u, v);
    return p + 9u;
}

/* Unchecked Prefix-Varint encode; caller guarantees at least 9 bytes at p. */
OB_HOT_INLINE uint8_t *ob_varint_encode_buf_unchecked(uint8_t *p, uint64_t v) {
    if (v <= 127u) {
        p[0] = (uint8_t)((v << 1) | 1u);
        return p + 1u;
    }
    if (v <= 16383u) {
        ob_store_le16(p, (uint16_t)((v << 2) | 2u));
        return p + 2u;
    }
    if (v <= 536870911UL) {
        ob_store_le32(p, (uint32_t)((v << 3) | 4u));
        return p + 4u;
    }
    p[0] = 0x00u;
    ob_store_le64(p + 1u, v);
    return p + 9u;
}

/* Encode an OmniBuf field tag (tag is uint16_t, so encoded size is always 1, 2, or 4 bytes). */
OB_HOT_INLINE uint8_t *ob_write_tag_buf(uint8_t *p, uint8_t *end,
                                        uint16_t tag, uint8_t wire_type) {
    uint32_t raw = ((uint32_t)tag << 4) | (uint32_t)(wire_type & 0x0Fu);
    size_t rem = (size_t)(end - p);
    if (raw <= 127u) {
        if (rem < 1u) {
            return NULL;
        }
        p[0] = (uint8_t)((raw << 1) | 1u);
        return p + 1u;
    }
    if (raw <= 16383u) {
        if (rem < 2u) {
            return NULL;
        }
        ob_store_le16(p, (uint16_t)((raw << 2) | 2u));
        return p + 2u;
    }
    if (rem < 4u) {
        return NULL;
    }
    ob_store_le32(p, (raw << 3) | 4u);
    return p + 4u;
}

/* Decode a Prefix-Varint from [p, end). Returns updated pointer or NULL on error. */
OB_HOT_INLINE const uint8_t *ob_varint_decode_buf(const uint8_t *p, const uint8_t *end,
                                                  uint64_t *out, const char **errmsg) {
    size_t rem = (size_t)(end - p);
    if (rem == 0u) {
        *errmsg = "end-of-stream";
        return NULL;
    }
    uint8_t b0 = p[0];
    if ((b0 & 1u) != 0u) {
        *out = (uint64_t)(b0 >> 1);
        return p + 1u;
    }
    if ((b0 & 2u) != 0u) {
        if (rem < 2u) {
            *errmsg = "end-of-stream";
            return NULL;
        }
        *out = (uint64_t)(ob_load_le16(p) >> 2);
        return p + 2u;
    }
    if ((b0 & 4u) != 0u) {
        if (rem < 4u) {
            *errmsg = "end-of-stream";
            return NULL;
        }
        *out = (uint64_t)(ob_load_le32(p) >> 3);
        return p + 4u;
    }
    if (b0 == 0x00u) {
        if (rem < 9u) {
            *errmsg = "end-of-stream";
            return NULL;
        }
        *out = ob_load_le64(p + 1u);
        return p + 9u;
    }
    *errmsg = "reserved varint prefix";
    return NULL;
}

/* Return non-zero if any byte in 64-bit word w is 0x00 or >= 0x80.
 * Proof: if any byte >= 0x80, (w & 0x80..80) != 0. Otherwise all bytes are in
 * 0x00..0x7F; (w - 0x01..01) sets bit 7 on the lowest 0x00 byte and nowhere else. */
static inline uint64_t ob_swar_non_ascii_or_nul(uint64_t w) {
    return (w | (w - 0x0101010101010101ULL)) & 0x8080808080808080ULL;
}

/* Cold fallback for non-ASCII or embedded-NUL WireString decode. */
static OB_COLD_NOINLINE OB_MAYBE_UNUSED bool ob_validate_str_slow(const uint8_t *dst, size_t slen,
                                                                  const char **errmsg) {
    if (memchr(dst, 0, slen) != NULL) {
        *errmsg = "embedded NUL in string";
        return false;
    }
    if (!ob_valid_utf8(dst, slen)) {
        *errmsg = "invalid UTF-8 in string";
        return false;
    }
    return true;
}

/* Single-pass SWAR copy + ASCII/no-NUL check + NUL-termination for WireString decode.
 * Falls back to memchr + ob_valid_utf8 only when a NUL or non-ASCII byte is present. */
OB_HOT_INLINE bool ob_copy_validate_str(uint8_t *dst, const uint8_t *src,
                                        size_t slen, const char **errmsg) {
    uint64_t bad = 0u;
    if (slen >= 8u) {
        size_t i = 0u;
        do {
            uint64_t w;
            memcpy(&w, src + i, sizeof(w));
            memcpy(dst + i, &w, sizeof(w));
            bad |= ob_swar_non_ascii_or_nul(w);
            i += 8u;
        } while (i + 8u <= slen);
        if (i < slen) {
            uint64_t w;
            memcpy(&w, src + (slen - 8u), sizeof(w));
            memcpy(dst + (slen - 8u), &w, sizeof(w));
            bad |= ob_swar_non_ascii_or_nul(w);
        }
    } else {
        size_t i = 0u;
        if (slen >= 4u) {
            uint32_t w32;
            memcpy(&w32, src, sizeof(w32));
            memcpy(dst, &w32, sizeof(w32));
            bad |= (uint64_t)((w32 | (w32 - 0x01010101u)) & 0x80808080u);
            i = 4u;
        }
        while (i < slen) {
            uint8_t c = src[i];
            dst[i] = c;
            bad |= (uint64_t)((uint8_t)(c | (uint8_t)(c - 1u)) & 0x80u);
            i++;
        }
    }
    dst[slen] = '\0';
    if (bad == 0u) {
        return true;
    }
    return ob_validate_str_slow(dst, slen, errmsg);
}

#endif /* OMNIBUF_NANO_VARINT_INLINE_H */
