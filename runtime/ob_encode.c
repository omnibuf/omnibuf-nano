#include "ob_encode.h"
#include "ob_varint.h"
#include "ob_varint_inline.h"

static bool buf_write_callback(ob_ostream_t *stream, const uint8_t *buf, size_t count) {
    uint8_t *dest = (uint8_t *)stream->state;
    memcpy(dest, buf, count);
    stream->state = dest + count;
    return true;
}

ob_ostream_t ob_ostream_from_buffer(uint8_t *buf, size_t bufsize) {
    ob_ostream_t stream;
    stream.callback = buf_write_callback;
    stream.state = buf;
    stream.max_size = bufsize;
    stream.bytes_written = 0u;
    stream.errmsg = NULL;
    return stream;
}

bool ob_write(ob_ostream_t *stream, const uint8_t *buf, size_t count) {
    if (count == 0u) {
        return true;
    }
    if (count > (SIZE_MAX - stream->bytes_written)) {
        OB_RETURN_ERROR(stream, "size overflow");
    }
    if (stream->bytes_written > stream->max_size ||
        (stream->max_size - stream->bytes_written) < count) {
        OB_RETURN_ERROR(stream, "stream full");
    }
    if (stream->callback == buf_write_callback) {
        uint8_t *dest = (uint8_t *)stream->state;
        memcpy(dest, buf, count);
        stream->state = dest + count;
    } else if (stream->callback != NULL) {
        if (!stream->callback(stream, buf, count)) {
            if (stream->errmsg == NULL) {
                stream->errmsg = "write callback failed";
            }
            return false;
        }
    }
    stream->bytes_written += count;
    return true;
}

bool ob_write_tag(ob_ostream_t *stream, uint16_t tag, uint8_t wire_type) {
    uint64_t raw = ((uint64_t)tag << 4) | (uint64_t)(wire_type & 0x0Fu);
    return ob_varint_encode(stream, raw);
}

static bool write_le32(ob_ostream_t *stream, uint32_t v) {
    uint8_t b[4];
    ob_store_le32(b, v);
    return ob_write(stream, b, 4u);
}

static bool write_le64(ob_ostream_t *stream, uint64_t v) {
    uint8_t b[8];
    ob_store_le64(b, v);
    return ob_write(stream, b, 8u);
}

static inline uint64_t read_uint_field(const void *ptr, uint16_t data_size) {
    if (data_size == 4u) {
        uint32_t v = 0;
        memcpy(&v, ptr, sizeof(v));
        return (uint64_t)v;
    }
    if (data_size == 8u) {
        uint64_t v = 0;
        memcpy(&v, ptr, sizeof(v));
        return v;
    }
    if (data_size == 2u) {
        uint16_t v = 0;
        memcpy(&v, ptr, sizeof(v));
        return (uint64_t)v;
    }
    uint8_t v = 0;
    memcpy(&v, ptr, sizeof(v));
    return (uint64_t)v;
}

static inline int64_t read_sint_field(const void *ptr, uint16_t data_size) {
    if (data_size == 4u) {
        int32_t v = 0;
        memcpy(&v, ptr, sizeof(v));
        return (int64_t)v;
    }
    if (data_size == 8u) {
        int64_t v = 0;
        memcpy(&v, ptr, sizeof(v));
        return v;
    }
    if (data_size == 2u) {
        int16_t v = 0;
        memcpy(&v, ptr, sizeof(v));
        return (int64_t)v;
    }
    int8_t v = 0;
    memcpy(&v, ptr, sizeof(v));
    return (int64_t)v;
}

static size_t bounded_strlen(const char *s, size_t max_size) {
    size_t n = 0;
    while (n < max_size && s[n] != '\0') {
        n++;
    }
    return n;
}

static inline size_t repeated_elem_stride(const ob_field_t *field) {
    if (field->wire_type == OB_WIRE_BYTES && (field->flags & OB_FLAG_FIXED_LEN) == 0u) {
        return OB_BYTES_STRIDE(field->data_size);
    }
    return (size_t)field->data_size;
}

#if OB_ENABLE_FAST_PATH
/* ==========================================================================
 * Buffer-stream fast path (keeps p/end in local registers, zero stream state
 * traffic, fused SWAR string scan+copy, adaptive 1/2B container length).
 * ========================================================================== */

static bool encode_msg_buf(uint8_t **pp, uint8_t *end, const ob_msgdesc_t *desc,
                           const void *src_struct, unsigned int depth,
                           const char **errmsg);

/* Reserve 1 or 2 bytes for a container length prefix.
 * Reserving 2 bytes is safe whenever (end - p) >= 130: if body_len <= 127,
 * 2 + body_len <= 129 < 130 so encoding the body can never spuriously overflow,
 * and buf_end_container_fast shrinks back to the canonical 1-byte varint. */
static inline size_t container_reserve_bytes(uint8_t *p, uint8_t *end, bool expect_gt_127) {
    return (expect_gt_127 && (size_t)(end - p) >= 130u) ? 2u : 1u;
}

static OB_COLD_NOINLINE bool buf_end_container_shift(uint8_t **pp, uint8_t *end,
                                                     uint8_t *len_ptr, size_t reserved,
                                                     size_t body_len, size_t needed,
                                                     const char **errmsg) {
    uint8_t *p = *pp;
    if (needed > reserved) {
        size_t extra = needed - reserved;
        if ((size_t)(end - p) < extra) {
            *errmsg = "stream full";
            return false;
        }
        memmove(len_ptr + needed, len_ptr + reserved, body_len);
        p += extra;
    } else {
        size_t shrink = reserved - needed;
        memmove(len_ptr + needed, len_ptr + reserved, body_len);
        p -= shrink;
    }
    *pp = p;
    if (needed == 1u) {
        len_ptr[0] = (uint8_t)((body_len << 1) | 1u);
    } else if (needed == 2u) {
        ob_store_le16(len_ptr, (uint16_t)(((uint16_t)body_len << 2) | 2u));
    } else if (needed == 4u) {
        ob_store_le32(len_ptr, (uint32_t)(((uint32_t)body_len << 3) | 4u));
    } else {
        len_ptr[0] = 0x00u;
        ob_store_le64(len_ptr + 1u, (uint64_t)body_len);
    }
    return true;
}

OB_HOT_INLINE bool buf_end_container_fast(uint8_t **pp, uint8_t *end,
                                          uint8_t *len_ptr, size_t reserved,
                                          const char **errmsg) {
    size_t body_len = (size_t)(*pp - (len_ptr + reserved));
    if (reserved == 1u) {
        if (body_len <= 127u) {
            len_ptr[0] = (uint8_t)((body_len << 1) | 1u);
            return true;
        }
    } else if (body_len > 127u && body_len <= 16383u) {
        ob_store_le16(len_ptr, (uint16_t)(((uint16_t)body_len << 2) | 2u));
        return true;
    }
    return buf_end_container_shift(pp, end, len_ptr, reserved, body_len,
                                   ob_varint_size_inline((uint64_t)body_len), errmsg);
}

static OB_COLD_NOINLINE uint8_t *encode_string_buf_slow(uint8_t *p, uint8_t *end,
                                                        const char *s, size_t max_size,
                                                        const char **errmsg) {
    if (max_size == 0u) {
        *errmsg = "unterminated string";
        return NULL;
    }
    size_t slen = bounded_strlen(s, max_size);
    if (slen == max_size) {
        *errmsg = "unterminated string";
        return NULL;
    }
    if (!ob_valid_utf8((const uint8_t *)s, slen)) {
        *errmsg = "invalid UTF-8 in string";
        return NULL;
    }
    p = ob_varint_encode_buf(p, end, (uint64_t)slen);
    if (p == NULL || (size_t)(end - p) < slen) {
        *errmsg = "stream full";
        return NULL;
    }
    if (slen > 0u) {
        memcpy(p, s, slen);
        p += slen;
    }
    return p;
}

/* Fused bounded_strlen + SWAR ASCII validation + copy for OB_WIRE_STRING. */
OB_HOT_INLINE uint8_t *encode_string_buf(uint8_t *p, uint8_t *end,
                                         const char *s, size_t max_size,
                                         const char **errmsg) {
    if (max_size == 0u || max_size > 128u || (size_t)(end - p) <= max_size) {
        return encode_string_buf_slow(p, end, s, max_size, errmsg);
    }
    if (s[0] == '\0') {
        p[0] = 0x01u;
        return p + 1u;
    }
    uint8_t *dst = p + 1u;
    size_t i = 0u;
    while (i + 8u <= max_size) {
        uint64_t w;
        memcpy(&w, s + i, sizeof(w));
        if (ob_swar_non_ascii_or_nul(w) != 0u) {
            break;
        }
        memcpy(dst + i, &w, sizeof(w));
        i += 8u;
    }
    if (i + 4u <= max_size) {
        uint32_t w32;
        memcpy(&w32, s + i, sizeof(w32));
        if (((w32 | (w32 - 0x01010101u)) & 0x80808080u) == 0u) {
            memcpy(dst + i, &w32, sizeof(w32));
            i += 4u;
        }
    }
    uint8_t hi_or = 0u;
    while (i < max_size) {
        uint8_t c = (uint8_t)s[i];
        if (c == 0u) {
            break;
        }
        hi_or |= c;
        dst[i] = c;
        i++;
    }
    if (i == max_size) {
        *errmsg = "unterminated string";
        return NULL;
    }
    if ((hi_or & 0x80u) != 0u && !ob_valid_utf8((const uint8_t *)s, i)) {
        *errmsg = "invalid UTF-8 in string";
        return NULL;
    }
    p[0] = (uint8_t)((i << 1) | 1u);
    return dst + i;
}

static bool encode_payload_buf(uint8_t **pp, uint8_t *end, const ob_field_t *field,
                               const void *ptr, unsigned int depth,
                               const char **errmsg) {
    uint8_t *p = *pp;
    switch (field->wire_type) {
    case OB_WIRE_UINT:
        p = ob_varint_encode_buf(p, end, read_uint_field(ptr, field->data_size));
        if (p == NULL) {
            *errmsg = "stream full";
            return false;
        }
        *pp = p;
        return true;

    case OB_WIRE_SINT:
        p = ob_varint_encode_buf(p, end,
                                 ob_zigzag_encode_inline(read_sint_field(ptr, field->data_size)));
        if (p == NULL) {
            *errmsg = "stream full";
            return false;
        }
        *pp = p;
        return true;

    case OB_WIRE_BOOL_FALSE: {
        if ((size_t)(end - p) < 1u) {
            *errmsg = "stream full";
            return false;
        }
        bool v = false;
        memcpy(&v, ptr, sizeof(v));
        p[0] = v ? 1u : 0u;
        *pp = p + 1u;
        return true;
    }

    case OB_WIRE_FIXED32:
    case OB_WIRE_SFIXED32:
    case OB_WIRE_FLOAT32: {
        if (field->data_size != 4u) {
            *errmsg = "invalid 32-bit field size";
            return false;
        }
        if ((size_t)(end - p) < 4u) {
            *errmsg = "stream full";
            return false;
        }
        uint32_t bits = 0;
        memcpy(&bits, ptr, sizeof(bits));
        ob_store_le32(p, bits);
        *pp = p + 4u;
        return true;
    }

    case OB_WIRE_FIXED64:
    case OB_WIRE_SFIXED64:
    case OB_WIRE_FLOAT64: {
        if (field->data_size != 8u) {
            *errmsg = "invalid 64-bit field size";
            return false;
        }
        if ((size_t)(end - p) < 8u) {
            *errmsg = "stream full";
            return false;
        }
        uint64_t bits = 0;
        memcpy(&bits, ptr, sizeof(bits));
        ob_store_le64(p, bits);
        *pp = p + 8u;
        return true;
    }

    case OB_WIRE_STRING:
        p = encode_string_buf(p, end, (const char *)ptr, field->data_size, errmsg);
        if (p == NULL) {
            return false;
        }
        *pp = p;
        return true;

    case OB_WIRE_BYTES: {
        size_t blen;
        const uint8_t *src;
        if ((field->flags & OB_FLAG_FIXED_LEN) != 0u) {
            blen = field->data_size;
            src = (const uint8_t *)ptr;
        } else {
            uint16_t sz = 0u;
            memcpy(&sz, ptr, sizeof(sz));
            if (sz > field->data_size) {
                *errmsg = "bytes length exceeds max_size";
                return false;
            }
            blen = sz;
            src = (const uint8_t *)ptr + sizeof(uint16_t);
        }
        p = ob_varint_encode_buf(p, end, (uint64_t)blen);
        if (p == NULL || (size_t)(end - p) < blen) {
            *errmsg = "stream full";
            return false;
        }
        if (blen > 0u) {
            memcpy(p, src, blen);
            p += blen;
        }
        *pp = p;
        return true;
    }

    case OB_WIRE_SUBMSG: {
        if (field->submsg == NULL) {
            *errmsg = "missing submsg descriptor";
            return false;
        }
        size_t res = container_reserve_bytes(p, end, field->submsg->struct_size > 256u);
        if ((size_t)(end - p) < res) {
            *errmsg = "stream full";
            return false;
        }
        uint8_t *len_ptr = p;
        p += res;
        if (!encode_msg_buf(&p, end, field->submsg, ptr, depth + 1u, errmsg)) {
            return false;
        }
        if (!buf_end_container_fast(&p, end, len_ptr, res, errmsg)) {
            return false;
        }
        *pp = p;
        return true;
    }

    default:
        *errmsg = "unsupported wire type";
        return false;
    }
}

static bool encode_repeated_buf(uint8_t **pp, uint8_t *end, const ob_field_t *field,
                                const uint8_t *base, const uint8_t *data_ptr,
                                unsigned int depth, const char **errmsg) {
    if (depth + 1u > OB_MAX_DEPTH) {
        *errmsg = "max nesting depth exceeded";
        return false;
    }
    uint16_t count = field->array_size;
    if ((field->flags & OB_FLAG_FIXED_LEN) == 0u) {
        memcpy(&count, base + field->size_offset, sizeof(count));
    }
    if (count == 0u) {
        return true;
    }
    if (count > field->array_size) {
        *errmsg = "array count exceeds max_count";
        return false;
    }

    uint8_t *p = ob_write_tag_buf(*pp, end, field->tag, OB_WIRE_ARRAY);
    if (p == NULL) {
        *errmsg = "stream full";
        return false;
    }

    uint8_t elem_wt = field->wire_type;
    size_t stride = repeated_elem_stride(field);

    /* Exact single-pass path for fixed-width element arrays (zero memmove). */
    if (elem_wt == OB_WIRE_FIXED32 || elem_wt == OB_WIRE_SFIXED32 || elem_wt == OB_WIRE_FLOAT32 ||
        elem_wt == OB_WIRE_FIXED64 || elem_wt == OB_WIRE_SFIXED64 || elem_wt == OB_WIRE_FLOAT64 ||
        elem_wt == OB_WIRE_BOOL_FALSE) {
        size_t width = 1u;
        if (elem_wt == OB_WIRE_FIXED32 || elem_wt == OB_WIRE_SFIXED32 || elem_wt == OB_WIRE_FLOAT32) {
            if (field->data_size != 4u) {
                *errmsg = "invalid 32-bit field size";
                return false;
            }
            width = 4u;
        } else if (elem_wt != OB_WIRE_BOOL_FALSE) {
            if (field->data_size != 8u) {
                *errmsg = "invalid 64-bit field size";
                return false;
            }
            width = 8u;
        }
        size_t payload_bytes = (size_t)count * width;
        size_t body_len = 1u + ob_varint_size_inline((uint64_t)count) + payload_bytes;
        p = ob_varint_encode_buf(p, end, (uint64_t)body_len);
        if (p == NULL || (size_t)(end - p) < body_len) {
            *errmsg = "stream full";
            return false;
        }
        *p++ = elem_wt;
        p = ob_varint_encode_buf_unchecked(p, (uint64_t)count);
        if (elem_wt == OB_WIRE_BOOL_FALSE) {
            for (uint16_t i = 0u; i < count; i++) {
                bool v = false;
                memcpy(&v, data_ptr + ((size_t)i * stride), sizeof(v));
                *p++ = v ? 1u : 0u;
            }
        } else {
#if OB_LITTLE_ENDIAN
            memcpy(p, data_ptr, payload_bytes);
            p += payload_bytes;
#else
            if (width == 4u) {
                for (uint16_t i = 0u; i < count; i++) {
                    uint32_t bits = 0u;
                    memcpy(&bits, data_ptr + ((size_t)i * 4u), 4u);
                    ob_store_le32(p, bits);
                    p += 4u;
                }
            } else {
                for (uint16_t i = 0u; i < count; i++) {
                    uint64_t bits = 0u;
                    memcpy(&bits, data_ptr + ((size_t)i * 8u), 8u);
                    ob_store_le64(p, bits);
                    p += 8u;
                }
            }
#endif
        }
        *pp = p;
        return true;
    }

    bool expect_gt_127 = false;
    if (elem_wt == OB_WIRE_SUBMSG) {
        expect_gt_127 = ((size_t)count * stride) > 128u;
    } else if (elem_wt == OB_WIRE_STRING) {
        expect_gt_127 = ((size_t)count * stride) > 256u;
    } else if (elem_wt == OB_WIRE_UINT || elem_wt == OB_WIRE_SINT) {
        expect_gt_127 = ((size_t)count * 4u) > 127u;
    }

    size_t res = container_reserve_bytes(p, end, expect_gt_127);
    if ((size_t)(end - p) < res + 1u) {
        *errmsg = "stream full";
        return false;
    }
    uint8_t *len_ptr = p;
    p += res;
    *p++ = elem_wt;
    p = ob_varint_encode_buf(p, end, (uint64_t)count);
    if (p == NULL) {
        *errmsg = "stream full";
        return false;
    }

    if (elem_wt == OB_WIRE_UINT) {
        uint16_t dsz = field->data_size;
        if (dsz == 4u && (size_t)(end - p) >= (size_t)count * 9u) {
            for (uint16_t i = 0u; i < count; i++) {
                uint32_t v = 0u;
                memcpy(&v, data_ptr + ((size_t)i * 4u), sizeof(v));
                p = ob_varint_encode_buf_unchecked(p, (uint64_t)v);
            }
        } else {
            for (uint16_t i = 0u; i < count; i++) {
                p = ob_varint_encode_buf(p, end, read_uint_field(data_ptr + ((size_t)i * stride), dsz));
                if (p == NULL) {
                    *errmsg = "stream full";
                    return false;
                }
            }
        }
    } else if (elem_wt == OB_WIRE_SINT) {
        uint16_t dsz = field->data_size;
        for (uint16_t i = 0u; i < count; i++) {
            uint64_t zz = ob_zigzag_encode_inline(read_sint_field(data_ptr + ((size_t)i * stride), dsz));
            p = ob_varint_encode_buf(p, end, zz);
            if (p == NULL) {
                *errmsg = "stream full";
                return false;
            }
        }
    } else if (elem_wt == OB_WIRE_STRING) {
        const uint8_t *elem_ptr = data_ptr;
        for (uint16_t i = 0u; i < count; i++, elem_ptr += stride) {
            p = encode_string_buf(p, end, (const char *)elem_ptr, field->data_size, errmsg);
            if (p == NULL) {
                return false;
            }
        }
    } else if (elem_wt == OB_WIRE_SUBMSG) {
        if (field->submsg == NULL) {
            *errmsg = "missing submsg descriptor";
            return false;
        }
        const ob_msgdesc_t *subdesc = field->submsg;
        bool elem_expect_gt_127 = (subdesc->struct_size > 256u);
        const uint8_t *elem_ptr = data_ptr;
        for (uint16_t i = 0u; i < count; i++, elem_ptr += stride) {
            size_t elem_res = container_reserve_bytes(p, end, elem_expect_gt_127);
            if ((size_t)(end - p) < elem_res) {
                *errmsg = "stream full";
                return false;
            }
            uint8_t *elem_len_ptr = p;
            p += elem_res;
            if (!encode_msg_buf(&p, end, subdesc, elem_ptr, depth + 2u, errmsg)) {
                return false;
            }
            if (!buf_end_container_fast(&p, end, elem_len_ptr, elem_res, errmsg)) {
                return false;
            }
        }
    } else {
        const uint8_t *elem_ptr = data_ptr;
        for (uint16_t i = 0u; i < count; i++, elem_ptr += stride) {
            if (!encode_payload_buf(&p, end, field, elem_ptr, depth + 1u, errmsg)) {
                return false;
            }
        }
    }

    if (!buf_end_container_fast(&p, end, len_ptr, res, errmsg)) {
        return false;
    }
    *pp = p;
    return true;
}

static OB_COLD_NOINLINE bool encode_map_buf(uint8_t **pp, uint8_t *end, const ob_field_t *field,
                                            const uint8_t *base, const uint8_t *data_ptr,
                                            unsigned int depth, const char **errmsg) {
    if (depth + 1u > OB_MAX_DEPTH) {
        *errmsg = "max nesting depth exceeded";
        return false;
    }
    uint16_t count = 0u;
    memcpy(&count, base + field->size_offset, sizeof(count));
    if (count == 0u) {
        return true;
    }
    if (count > field->array_size) {
        *errmsg = "map count exceeds max_count";
        return false;
    }
    const ob_msgdesc_t *entry_desc = field->submsg;
    if (entry_desc == NULL || entry_desc->field_count != 2u) {
        *errmsg = "invalid map entry descriptor";
        return false;
    }
    const ob_field_t *kfield = &entry_desc->fields[0];
    const ob_field_t *vfield = &entry_desc->fields[1];

    uint8_t *p = ob_write_tag_buf(*pp, end, field->tag, OB_WIRE_MAP);
    if (p == NULL) {
        *errmsg = "stream full";
        return false;
    }
    size_t stride = (size_t)field->data_size;
    size_t res = container_reserve_bytes(p, end, ((size_t)count * stride) > 128u);
    if ((size_t)(end - p) < res + 2u) {
        *errmsg = "stream full";
        return false;
    }
    uint8_t *len_ptr = p;
    p += res;
    p[0] = kfield->wire_type;
    p[1] = vfield->wire_type;
    p += 2u;
    p = ob_varint_encode_buf(p, end, (uint64_t)count);
    if (p == NULL) {
        *errmsg = "stream full";
        return false;
    }
    for (uint16_t i = 0u; i < count; i++) {
        const uint8_t *entry = data_ptr + ((size_t)i * stride);
        if (!encode_payload_buf(&p, end, kfield, entry + kfield->data_offset, depth + 1u, errmsg)) {
            return false;
        }
        if (!encode_payload_buf(&p, end, vfield, entry + vfield->data_offset, depth + 1u, errmsg)) {
            return false;
        }
    }
    if (!buf_end_container_fast(&p, end, len_ptr, res, errmsg)) {
        return false;
    }
    *pp = p;
    return true;
}

static bool encode_msg_buf(uint8_t **pp, uint8_t *end, const ob_msgdesc_t *desc,
                           const void *src_struct, unsigned int depth,
                           const char **errmsg) {
    if (depth > OB_MAX_DEPTH) {
        *errmsg = "max nesting depth exceeded";
        return false;
    }

    uint8_t *p = *pp;
    const uint8_t *base = (const uint8_t *)src_struct;
    const ob_field_t *fields = desc->fields;
    uint16_t field_count = desc->field_count;

    for (uint16_t i = 0u; i < field_count; i++) {
        const ob_field_t *field = &fields[i];
        uint8_t flags = field->flags;
        const uint8_t *data_ptr = base + field->data_offset;

        if ((flags & (OB_FLAG_REPEATED | OB_FLAG_MAP)) != 0u) {
            if ((flags & OB_FLAG_REPEATED) != 0u) {
                if (!encode_repeated_buf(&p, end, field, base, data_ptr, depth, errmsg)) {
                    return false;
                }
            } else {
                if (!encode_map_buf(&p, end, field, base, data_ptr, depth, errmsg)) {
                    return false;
                }
            }
            continue;
        }

        bool omit_if_zero;
        if (flags == OB_FLAG_SINGULAR) {
            omit_if_zero = true;
        } else if ((flags & OB_FLAG_ONEOF) != 0u) {
            uint16_t which = 0u;
            memcpy(&which, base + field->size_offset, sizeof(which));
            if (which != field->tag) {
                continue;
            }
            omit_if_zero = false;
        } else if ((flags & OB_FLAG_OPTIONAL) != 0u) {
            bool has_field = false;
            memcpy(&has_field, base + field->size_offset, sizeof(has_field));
            if (!has_field) {
                continue;
            }
            omit_if_zero = false;
        } else {
            omit_if_zero = ((flags & OB_FLAG_REQUIRED) == 0u);
        }

        /* Merged presence check + tag write + payload write (single field read). */
        switch (field->wire_type) {
        case OB_WIRE_UINT: {
            uint64_t v = read_uint_field(data_ptr, field->data_size);
            if (omit_if_zero && v == 0u) {
                continue;
            }
            p = ob_write_tag_buf(p, end, field->tag, OB_WIRE_UINT);
            if (p == NULL) {
                *errmsg = "stream full";
                return false;
            }
            p = ob_varint_encode_buf(p, end, v);
            if (p == NULL) {
                *errmsg = "stream full";
                return false;
            }
            break;
        }

        case OB_WIRE_SINT: {
            int64_t v = read_sint_field(data_ptr, field->data_size);
            if (omit_if_zero && v == 0) {
                continue;
            }
            p = ob_write_tag_buf(p, end, field->tag, OB_WIRE_SINT);
            if (p == NULL) {
                *errmsg = "stream full";
                return false;
            }
            p = ob_varint_encode_buf(p, end, ob_zigzag_encode_inline(v));
            if (p == NULL) {
                *errmsg = "stream full";
                return false;
            }
            break;
        }

        case OB_WIRE_BOOL_FALSE: {
            bool v = false;
            memcpy(&v, data_ptr, sizeof(v));
            if (omit_if_zero && !v) {
                continue;
            }
            p = ob_write_tag_buf(p, end, field->tag, v ? OB_WIRE_BOOL_TRUE : OB_WIRE_BOOL_FALSE);
            if (p == NULL) {
                *errmsg = "stream full";
                return false;
            }
            break;
        }

        case OB_WIRE_FIXED32:
        case OB_WIRE_SFIXED32:
        case OB_WIRE_FLOAT32: {
            if (field->data_size != 4u) {
                *errmsg = "invalid 32-bit field size";
                return false;
            }
            uint32_t bits = 0u;
            memcpy(&bits, data_ptr, sizeof(bits));
            if (omit_if_zero && bits == 0u) {
                continue;
            }
            p = ob_write_tag_buf(p, end, field->tag, field->wire_type);
            if (p == NULL || (size_t)(end - p) < 4u) {
                *errmsg = "stream full";
                return false;
            }
            ob_store_le32(p, bits);
            p += 4u;
            break;
        }

        case OB_WIRE_FIXED64:
        case OB_WIRE_SFIXED64:
        case OB_WIRE_FLOAT64: {
            if (field->data_size != 8u) {
                *errmsg = "invalid 64-bit field size";
                return false;
            }
            uint64_t bits = 0u;
            memcpy(&bits, data_ptr, sizeof(bits));
            if (omit_if_zero && bits == 0u) {
                continue;
            }
            p = ob_write_tag_buf(p, end, field->tag, field->wire_type);
            if (p == NULL || (size_t)(end - p) < 8u) {
                *errmsg = "stream full";
                return false;
            }
            ob_store_le64(p, bits);
            p += 8u;
            break;
        }

        case OB_WIRE_STRING: {
            const char *s = (const char *)data_ptr;
            if (omit_if_zero && s[0] == '\0') {
                continue;
            }
            p = ob_write_tag_buf(p, end, field->tag, OB_WIRE_STRING);
            if (p == NULL) {
                *errmsg = "stream full";
                return false;
            }
            p = encode_string_buf(p, end, s, field->data_size, errmsg);
            if (p == NULL) {
                return false;
            }
            break;
        }

        case OB_WIRE_BYTES: {
            size_t blen;
            const uint8_t *src;
            if ((flags & OB_FLAG_FIXED_LEN) != 0u) {
                blen = field->data_size;
                src = data_ptr;
            } else {
                uint16_t sz = 0u;
                memcpy(&sz, data_ptr, sizeof(sz));
                if (omit_if_zero && sz == 0u) {
                    continue;
                }
                if (sz > field->data_size) {
                    *errmsg = "bytes length exceeds max_size";
                    return false;
                }
                blen = sz;
                src = data_ptr + sizeof(uint16_t);
            }
            p = ob_write_tag_buf(p, end, field->tag, OB_WIRE_BYTES);
            if (p == NULL) {
                *errmsg = "stream full";
                return false;
            }
            p = ob_varint_encode_buf(p, end, (uint64_t)blen);
            if (p == NULL || (size_t)(end - p) < blen) {
                *errmsg = "stream full";
                return false;
            }
            if (blen > 0u) {
                memcpy(p, src, blen);
                p += blen;
            }
            break;
        }

        case OB_WIRE_SUBMSG: {
            if (field->submsg == NULL) {
                *errmsg = "missing submsg descriptor";
                return false;
            }
            p = ob_write_tag_buf(p, end, field->tag, OB_WIRE_SUBMSG);
            if (p == NULL) {
                *errmsg = "stream full";
                return false;
            }
            size_t res = container_reserve_bytes(p, end, field->submsg->struct_size > 256u);
            if ((size_t)(end - p) < res) {
                *errmsg = "stream full";
                return false;
            }
            uint8_t *len_ptr = p;
            p += res;
            if (!encode_msg_buf(&p, end, field->submsg, data_ptr, depth + 1u, errmsg)) {
                return false;
            }
            if (!buf_end_container_fast(&p, end, len_ptr, res, errmsg)) {
                return false;
            }
            break;
        }

        default:
            *errmsg = "unsupported wire type";
            return false;
        }
    }

    *pp = p;
    return true;
}
#endif /* OB_ENABLE_FAST_PATH */

/* ==========================================================================
 * Streaming / sizing path (custom callbacks and ob_get_encoded_size).
 * ========================================================================== */

static bool encode_msg_depth(ob_ostream_t *stream, const ob_msgdesc_t *desc,
                             const void *src_struct, unsigned int depth);

/* Encode a single value payload (without field tag).
 * Used for singular fields (after tag), WireArray elements, and WireMap keys/values.
 * Note: For bool in container context, writes 1 byte (0 or 1). */
static bool encode_payload(ob_ostream_t *stream, const ob_field_t *field,
                           const void *ptr, unsigned int depth) {
    switch (field->wire_type) {
    case OB_WIRE_UINT:
        return ob_varint_encode(stream, read_uint_field(ptr, field->data_size));

    case OB_WIRE_SINT:
        return ob_varint_encode(stream, ob_zigzag_encode_inline(read_sint_field(ptr, field->data_size)));

    case OB_WIRE_BOOL_FALSE: {
        bool v = false;
        memcpy(&v, ptr, sizeof(v));
        uint8_t b = v ? 1u : 0u;
        return ob_write(stream, &b, 1u);
    }

    case OB_WIRE_FIXED32:
    case OB_WIRE_SFIXED32:
    case OB_WIRE_FLOAT32: {
        if (field->data_size != 4u) {
            OB_RETURN_ERROR(stream, "invalid 32-bit field size");
        }
        uint32_t bits = 0;
        memcpy(&bits, ptr, sizeof(bits));
        return write_le32(stream, bits);
    }

    case OB_WIRE_FIXED64:
    case OB_WIRE_SFIXED64:
    case OB_WIRE_FLOAT64: {
        if (field->data_size != 8u) {
            OB_RETURN_ERROR(stream, "invalid 64-bit field size");
        }
        uint64_t bits = 0;
        memcpy(&bits, ptr, sizeof(bits));
        return write_le64(stream, bits);
    }

    case OB_WIRE_STRING: {
        const char *s = (const char *)ptr;
        size_t slen = bounded_strlen(s, field->data_size);
        if (slen == field->data_size) {
            OB_RETURN_ERROR(stream, "unterminated string");
        }
        if (!ob_valid_utf8((const uint8_t *)s, slen)) {
            OB_RETURN_ERROR(stream, "invalid UTF-8 in string");
        }
        if (!ob_varint_encode(stream, (uint64_t)slen)) {
            return false;
        }
        return ob_write(stream, (const uint8_t *)s, slen);
    }

    case OB_WIRE_BYTES: {
        if ((field->flags & OB_FLAG_FIXED_LEN) != 0u) {
            if (!ob_varint_encode(stream, (uint64_t)field->data_size)) {
                return false;
            }
            return ob_write(stream, (const uint8_t *)ptr, field->data_size);
        } else {
            uint16_t blen = 0;
            memcpy(&blen, ptr, sizeof(blen));
            if (blen > field->data_size) {
                OB_RETURN_ERROR(stream, "bytes length exceeds max_size");
            }
            if (!ob_varint_encode(stream, (uint64_t)blen)) {
                return false;
            }
            const uint8_t *data = (const uint8_t *)ptr + sizeof(uint16_t);
            return ob_write(stream, data, blen);
        }
    }

    case OB_WIRE_SUBMSG: {
        if (field->submsg == NULL) {
            OB_RETURN_ERROR(stream, "missing submsg descriptor");
        }
        ob_ostream_t sizing = {NULL, NULL, SIZE_MAX, 0u, NULL};
        if (!encode_msg_depth(&sizing, field->submsg, ptr, depth + 1u)) {
            stream->errmsg = sizing.errmsg;
            return false;
        }
        if (!ob_varint_encode(stream, (uint64_t)sizing.bytes_written)) {
            return false;
        }
        if (stream->callback == NULL) {
            /* Sizing pass: skip redundant second traversal of submsg. */
            return ob_write(stream, NULL, sizing.bytes_written);
        }
        return encode_msg_depth(stream, field->submsg, ptr, depth + 1u);
    }

    default:
        OB_RETURN_ERROR(stream, "unsupported wire type");
    }
}

#define OB_ELEM_SIZE_CACHE_LEN 8u

static bool encode_array_body(ob_ostream_t *stream, const ob_field_t *field,
                              const uint8_t *arr_ptr, uint16_t count,
                              size_t *cached_sizes, size_t cache_cap,
                              unsigned int depth) {
    uint8_t elem_wt = field->wire_type;
    if (!ob_write(stream, &elem_wt, 1u)) {
        return false;
    }
    if (!ob_varint_encode(stream, (uint64_t)count)) {
        return false;
    }
    size_t stride = repeated_elem_stride(field);
    if (elem_wt == OB_WIRE_SUBMSG) {
        if (field->submsg == NULL) {
            OB_RETURN_ERROR(stream, "missing submsg descriptor");
        }
        for (uint16_t i = 0; i < count; i++) {
            const uint8_t *elem_ptr = arr_ptr + ((size_t)i * stride);
            size_t sub_len = 0u;
            if (stream->callback == NULL) {
                ob_ostream_t sizing = {NULL, NULL, SIZE_MAX, 0u, NULL};
                if (!encode_msg_depth(&sizing, field->submsg, elem_ptr, depth + 1u)) {
                    stream->errmsg = sizing.errmsg;
                    return false;
                }
                sub_len = sizing.bytes_written;
                if (cached_sizes != NULL && i < cache_cap) {
                    cached_sizes[i] = sub_len;
                }
                if (!ob_varint_encode(stream, (uint64_t)sub_len)) {
                    return false;
                }
                if (!ob_write(stream, NULL, sub_len)) {
                    return false;
                }
            } else {
                if (cached_sizes != NULL && i < cache_cap) {
                    sub_len = cached_sizes[i];
                } else {
                    ob_ostream_t sizing = {NULL, NULL, SIZE_MAX, 0u, NULL};
                    if (!encode_msg_depth(&sizing, field->submsg, elem_ptr, depth + 1u)) {
                        stream->errmsg = sizing.errmsg;
                        return false;
                    }
                    sub_len = sizing.bytes_written;
                }
                if (!ob_varint_encode(stream, (uint64_t)sub_len)) {
                    return false;
                }
                if (!encode_msg_depth(stream, field->submsg, elem_ptr, depth + 1u)) {
                    return false;
                }
            }
        }
        return true;
    }
    for (uint16_t i = 0; i < count; i++) {
        if (!encode_payload(stream, field, arr_ptr + ((size_t)i * stride), depth)) {
            return false;
        }
    }
    return true;
}

static bool encode_repeated_field(ob_ostream_t *stream, const ob_field_t *field,
                                  const uint8_t *base, const uint8_t *data_ptr,
                                  unsigned int depth) {
    if (depth + 1u > OB_MAX_DEPTH) {
        OB_RETURN_ERROR(stream, "max nesting depth exceeded");
    }
    uint16_t count = field->array_size;
    if ((field->flags & OB_FLAG_FIXED_LEN) == 0u) {
        memcpy(&count, base + field->size_offset, sizeof(count));
    }
    if (count == 0u) {
        return true;
    }
    if (count > field->array_size) {
        OB_RETURN_ERROR(stream, "array count exceeds max_count");
    }
    size_t cached_sizes[OB_ELEM_SIZE_CACHE_LEN];
    size_t *cache_ptr = (field->wire_type == OB_WIRE_SUBMSG) ? cached_sizes : NULL;
    ob_ostream_t sizing = {NULL, NULL, SIZE_MAX, 0u, NULL};
    if (!encode_array_body(&sizing, field, data_ptr, count,
                           cache_ptr, OB_ELEM_SIZE_CACHE_LEN, depth + 1u)) {
        stream->errmsg = sizing.errmsg;
        return false;
    }
    if (!ob_write_tag(stream, field->tag, OB_WIRE_ARRAY)) {
        return false;
    }
    if (!ob_varint_encode(stream, (uint64_t)sizing.bytes_written)) {
        return false;
    }
    if (stream->callback == NULL) {
        return ob_write(stream, NULL, sizing.bytes_written);
    }
    return encode_array_body(stream, field, data_ptr, count,
                             cache_ptr, OB_ELEM_SIZE_CACHE_LEN, depth + 1u);
}

static bool encode_map_body(ob_ostream_t *stream, const ob_field_t *field,
                            const uint8_t *arr_ptr, uint16_t count,
                            unsigned int depth) {
    const ob_msgdesc_t *entry_desc = field->submsg;
    if (entry_desc == NULL || entry_desc->field_count != 2u) {
        OB_RETURN_ERROR(stream, "invalid map entry descriptor");
    }
    const ob_field_t *kfield = &entry_desc->fields[0];
    const ob_field_t *vfield = &entry_desc->fields[1];
    uint8_t header[2];
    header[0] = kfield->wire_type;
    header[1] = vfield->wire_type;
    if (!ob_write(stream, header, 2u)) {
        return false;
    }
    if (!ob_varint_encode(stream, (uint64_t)count)) {
        return false;
    }
    size_t stride = (size_t)field->data_size;
    for (uint16_t i = 0; i < count; i++) {
        const uint8_t *entry = arr_ptr + ((size_t)i * stride);
        if (!encode_payload(stream, kfield, entry + kfield->data_offset, depth)) {
            return false;
        }
        if (!encode_payload(stream, vfield, entry + vfield->data_offset, depth)) {
            return false;
        }
    }
    return true;
}

static bool is_singular_nonzero(const ob_field_t *field, const void *ptr) {
    switch (field->wire_type) {
    case OB_WIRE_UINT:
        return read_uint_field(ptr, field->data_size) != 0u;
    case OB_WIRE_SINT:
        return read_sint_field(ptr, field->data_size) != 0;
    case OB_WIRE_BOOL_FALSE: {
        bool v = false;
        memcpy(&v, ptr, sizeof(v));
        return v;
    }
    case OB_WIRE_FIXED32:
    case OB_WIRE_SFIXED32:
    case OB_WIRE_FLOAT32: {
        uint32_t bits = 0;
        memcpy(&bits, ptr, sizeof(bits));
        return bits != 0u;
    }
    case OB_WIRE_FIXED64:
    case OB_WIRE_SFIXED64:
    case OB_WIRE_FLOAT64: {
        uint64_t bits = 0;
        memcpy(&bits, ptr, sizeof(bits));
        return bits != 0u;
    }
    case OB_WIRE_STRING:
        return ((const char *)ptr)[0] != '\0';
    case OB_WIRE_BYTES: {
        if ((field->flags & OB_FLAG_FIXED_LEN) != 0u) {
            return true;
        }
        uint16_t blen = 0;
        memcpy(&blen, ptr, sizeof(blen));
        return blen != 0u;
    }
    case OB_WIRE_SUBMSG:
        return true;
    default:
        return false;
    }
}

static bool encode_field(ob_ostream_t *stream, const ob_field_t *field,
                         const uint8_t *base, unsigned int depth) {
    const uint8_t *data_ptr = base + field->data_offset;

    if ((field->flags & OB_FLAG_MAP) != 0u) {
        if (depth + 1u > OB_MAX_DEPTH) {
            OB_RETURN_ERROR(stream, "max nesting depth exceeded");
        }
        uint16_t count = 0;
        memcpy(&count, base + field->size_offset, sizeof(count));
        if (count == 0u) {
            return true;
        }
        if (count > field->array_size) {
            OB_RETURN_ERROR(stream, "map count exceeds max_count");
        }
        ob_ostream_t sizing = {NULL, NULL, SIZE_MAX, 0u, NULL};
        if (!encode_map_body(&sizing, field, data_ptr, count, depth + 1u)) {
            stream->errmsg = sizing.errmsg;
            return false;
        }
        if (!ob_write_tag(stream, field->tag, OB_WIRE_MAP)) {
            return false;
        }
        if (!ob_varint_encode(stream, (uint64_t)sizing.bytes_written)) {
            return false;
        }
        if (stream->callback == NULL) {
            return ob_write(stream, NULL, sizing.bytes_written);
        }
        return encode_map_body(stream, field, data_ptr, count, depth + 1u);
    }

    if ((field->flags & OB_FLAG_REPEATED) != 0u) {
        return encode_repeated_field(stream, field, base, data_ptr, depth);
    }

    /* Singular / Optional / Required / Oneof field */
    if ((field->flags & OB_FLAG_ONEOF) != 0u) {
        uint16_t which = 0;
        memcpy(&which, base + field->size_offset, sizeof(which));
        if (which != field->tag) {
            return true;
        }
    } else if ((field->flags & OB_FLAG_OPTIONAL) != 0u) {
        bool has_field = false;
        memcpy(&has_field, base + field->size_offset, sizeof(has_field));
        if (!has_field) {
            return true;
        }
    } else if ((field->flags & OB_FLAG_REQUIRED) == 0u) {
        /* Proto3 implicit presence: omit default/zero values. */
        if (!is_singular_nonzero(field, data_ptr)) {
            return true;
        }
    }

    /* Bool encodes its value directly in the 4-bit wire type (0 payload bytes). */
    if (field->wire_type == OB_WIRE_BOOL_FALSE) {
        bool v = false;
        memcpy(&v, data_ptr, sizeof(v));
        return ob_write_tag(stream, field->tag, v ? OB_WIRE_BOOL_TRUE : OB_WIRE_BOOL_FALSE);
    }

    if (!ob_write_tag(stream, field->tag, field->wire_type)) {
        return false;
    }
    return encode_payload(stream, field, data_ptr, depth);
}

static bool encode_msg_depth(ob_ostream_t *stream, const ob_msgdesc_t *desc,
                             const void *src_struct, unsigned int depth) {
    if (depth > OB_MAX_DEPTH) {
        OB_RETURN_ERROR(stream, "max nesting depth exceeded");
    }
    const uint8_t *base = (const uint8_t *)src_struct;
    for (uint16_t i = 0; i < desc->field_count; i++) {
        if (!encode_field(stream, &desc->fields[i], base, depth)) {
            return false;
        }
    }
    return true;
}

bool ob_encode(ob_ostream_t *stream, const ob_msgdesc_t *desc, const void *src_struct) {
    if (stream == NULL || desc == NULL || src_struct == NULL) {
        if (stream != NULL) {
            stream->errmsg = "null argument";
        }
        return false;
    }
#if OB_ENABLE_FAST_PATH
    if (stream->callback == buf_write_callback) {
        if (stream->bytes_written > stream->max_size) {
            OB_RETURN_ERROR(stream, "stream full");
        }
        uint8_t *start = (uint8_t *)stream->state;
        size_t cap = stream->max_size - stream->bytes_written;
        uint8_t *p = start;
        uint8_t *end = (cap == 0u) ? start : (start + cap);
        const char *errmsg = NULL;
        if (!encode_msg_buf(&p, end, desc, src_struct, 0u, &errmsg)) {
            stream->errmsg = errmsg;
            return false;
        }
        size_t written = (p == start) ? 0u : (size_t)(p - start);
        stream->state = p;
        stream->bytes_written += written;
        return true;
    }
#endif
    return encode_msg_depth(stream, desc, src_struct, 0u);
}

bool ob_get_encoded_size(size_t *size, const ob_msgdesc_t *desc, const void *src_struct) {
    if (size == NULL || desc == NULL || src_struct == NULL) {
        return false;
    }
    ob_ostream_t sizing = {NULL, NULL, SIZE_MAX, 0u, NULL};
    if (!encode_msg_depth(&sizing, desc, src_struct, 0u)) {
        return false;
    }
    *size = sizing.bytes_written;
    return true;
}
