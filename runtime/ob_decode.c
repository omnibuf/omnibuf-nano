#include "ob_decode.h"
#include "ob_varint.h"
#include "ob_varint_inline.h"

static bool buf_read_callback(ob_istream_t *stream, uint8_t *buf, size_t count) {
    const uint8_t *src = (const uint8_t *)stream->state;
    memcpy(buf, src, count);
    stream->state = (void *)(src + count);
    return true;
}

ob_istream_t ob_istream_from_buffer(const uint8_t *buf, size_t msglen) {
    ob_istream_t stream;
    stream.callback = buf_read_callback;
    stream.state = (void *)buf;
    stream.bytes_left = msglen;
    stream.errmsg = NULL;
    return stream;
}

bool ob_read(ob_istream_t *stream, uint8_t *buf, size_t count) {
    if (count == 0u) {
        return true;
    }
    if (stream->bytes_left < count) {
        OB_RETURN_ERROR(stream, "end-of-stream");
    }
    if (stream->callback == buf_read_callback) {
        const uint8_t *src = (const uint8_t *)stream->state;
        memcpy(buf, src, count);
        stream->state = (void *)(src + count);
    } else {
        if (stream->callback == NULL) {
            OB_RETURN_ERROR(stream, "null read callback");
        }
        if (!stream->callback(stream, buf, count)) {
            if (stream->errmsg == NULL) {
                stream->errmsg = "read callback failed";
            }
            return false;
        }
    }
    stream->bytes_left -= count;
    return true;
}

static bool ob_skip_bytes(ob_istream_t *stream, size_t count) {
    if (stream->bytes_left < count) {
        OB_RETURN_ERROR(stream, "end-of-stream");
    }
    if (stream->callback == buf_read_callback) {
        const uint8_t *src = (const uint8_t *)stream->state;
        stream->state = (void *)(src + count);
        stream->bytes_left -= count;
        return true;
    }
    uint8_t scratch[32];
    while (count > 0u) {
        size_t chunk = (count > sizeof(scratch)) ? sizeof(scratch) : count;
        if (!ob_read(stream, scratch, chunk)) {
            return false;
        }
        count -= chunk;
    }
    return true;
}

static bool read_le32(ob_istream_t *stream, uint32_t *out) {
    uint8_t b[4];
    if (!ob_read(stream, b, 4u)) {
        return false;
    }
    *out = ob_load_le32(b);
    return true;
}

static bool read_le64(ob_istream_t *stream, uint64_t *out) {
    uint8_t b[8];
    if (!ob_read(stream, b, 8u)) {
        return false;
    }
    *out = ob_load_le64(b);
    return true;
}

typedef struct {
    uint8_t rem;
    uint8_t min_cont;
    uint8_t max_cont;
} ob_utf8_stream_t;

static bool ob_utf8_stream_feed(ob_utf8_stream_t *st, const uint8_t *buf, size_t len);

static bool ob_is_valid_map_key_wt(uint8_t wt) {
    switch (wt) {
    case OB_WIRE_UINT:
    case OB_WIRE_SINT:
    case OB_WIRE_BOOL_FALSE:
    case OB_WIRE_FIXED32:
    case OB_WIRE_FIXED64:
    case OB_WIRE_SFIXED32:
    case OB_WIRE_SFIXED64:
    case OB_WIRE_STRING:
        return true;
    default:
        return false;
    }
}

static bool ob_skip_value_depth(ob_istream_t *stream, uint8_t wt, bool in_collection,
                                unsigned int depth);

static bool ob_skip_submsg_stream(ob_istream_t *stream, size_t blen, bool is_schema_meta,
                                  unsigned int depth);

static bool ob_skip_schema_meta_map(ob_istream_t *stream, uint8_t expected_val_wt,
                                    bool val_is_schema_meta, unsigned int depth) {
    if (depth + 1u > OB_MAX_DEPTH) {
        OB_RETURN_ERROR(stream, "nesting depth exceeded");
    }
    uint64_t blen = 0;
    if (!ob_varint_decode(stream, &blen)) {
        return false;
    }
    if (blen < 3u || blen > (uint64_t)stream->bytes_left) {
        OB_RETURN_ERROR(stream, "SchemaMeta map length exceeds stream");
    }
    ob_istream_t sub;
    sub.callback = stream->callback;
    sub.state = stream->state;
    sub.bytes_left = (size_t)blen;
    sub.errmsg = NULL;
    size_t parent_rem = stream->bytes_left - (size_t)blen;

    uint8_t kv[2];
    uint64_t count = 0;
    if (!ob_read(&sub, kv, 2u) || !ob_varint_decode(&sub, &count)) {
        stream->errmsg = sub.errmsg;
        return false;
    }
    if (kv[0] != OB_WIRE_UINT || kv[1] != expected_val_wt) {
        OB_RETURN_ERROR(stream, "invalid SchemaMeta map wire types");
    }
    if ((count == 0u && sub.bytes_left != 0u) || count > (uint64_t)sub.bytes_left / 2u) {
        OB_RETURN_ERROR(stream, "SchemaMeta map count exceeds body");
    }
    for (uint64_t i = 0; i < count; i++) {
        uint64_t knum = 0;
        if (!ob_varint_decode(&sub, &knum)) {
            stream->errmsg = sub.errmsg;
            return false;
        }
        if (knum == 0u || knum > OB_MAX_FIELD_NUM) {
            OB_RETURN_ERROR(stream, "SchemaMeta field key out of range");
        }
        if (val_is_schema_meta) {
            uint64_t clen = 0;
            if (!ob_varint_decode(&sub, &clen) || clen > (uint64_t)sub.bytes_left) {
                stream->errmsg = sub.errmsg != NULL ? sub.errmsg : "SchemaMeta child length exceeds stream";
                return false;
            }
            if (!ob_skip_submsg_stream(&sub, (size_t)clen, true, depth + 2u)) {
                stream->errmsg = sub.errmsg;
                return false;
            }
        } else {
            if (!ob_skip_value_depth(&sub, OB_WIRE_STRING, true, depth + 1u)) {
                stream->errmsg = sub.errmsg;
                return false;
            }
        }
    }
    if (sub.bytes_left != 0u) {
        OB_RETURN_ERROR(stream, "trailing bytes in SchemaMeta map");
    }
    stream->state = sub.state;
    stream->bytes_left = parent_rem;
    return true;
}

static bool ob_skip_submsg_stream(ob_istream_t *stream, size_t blen, bool is_schema_meta,
                                  unsigned int depth) {
    if (depth > OB_MAX_DEPTH) {
        OB_RETURN_ERROR(stream, "nesting depth exceeded");
    }
    ob_istream_t sub;
    sub.callback = stream->callback;
    sub.state = stream->state;
    sub.bytes_left = blen;
    sub.errmsg = NULL;
    size_t parent_rem = stream->bytes_left - blen;

    while (sub.bytes_left > 0u) {
        uint64_t raw_tag = 0;
        if (!ob_varint_decode(&sub, &raw_tag)) {
            stream->errmsg = sub.errmsg;
            return false;
        }
        uint64_t fnum = raw_tag >> 4;
        uint8_t fwt = (uint8_t)(raw_tag & 0x0Fu);
        if (fnum > OB_MAX_FIELD_NUM) {
            OB_RETURN_ERROR(stream, "invalid field number");
        }
        if (fnum == 0u) {
            if (is_schema_meta) {
                OB_RETURN_ERROR(stream, "nested Field #0 inside SchemaMeta");
            }
            if (fwt != OB_WIRE_SUBMSG) {
                OB_RETURN_ERROR(stream, "invalid Field #0 wire type");
            }
            uint64_t f0_len = 0;
            if (!ob_varint_decode(&sub, &f0_len) || f0_len > (uint64_t)sub.bytes_left) {
                stream->errmsg = sub.errmsg != NULL ? sub.errmsg : "Field #0 length exceeds stream";
                return false;
            }
            if (!ob_skip_submsg_stream(&sub, (size_t)f0_len, true, depth + 1u)) {
                stream->errmsg = sub.errmsg;
                return false;
            }
            continue;
        }
        if (is_schema_meta) {
            if (fnum == 1u && fwt != OB_WIRE_STRING) {
                OB_RETURN_ERROR(stream, "SchemaMeta type_name must be WireString");
            }
            if (fnum == 2u) {
                if (fwt != OB_WIRE_MAP) {
                    OB_RETURN_ERROR(stream, "SchemaMeta fields must be WireMap");
                }
                if (!ob_skip_schema_meta_map(&sub, OB_WIRE_STRING, false, depth)) {
                    stream->errmsg = sub.errmsg;
                    return false;
                }
                continue;
            }
            if (fnum == 3u) {
                if (fwt != OB_WIRE_MAP) {
                    OB_RETURN_ERROR(stream, "SchemaMeta children must be WireMap");
                }
                if (!ob_skip_schema_meta_map(&sub, OB_WIRE_SUBMSG, true, depth)) {
                    stream->errmsg = sub.errmsg;
                    return false;
                }
                continue;
            }
        }
        if (!ob_skip_value_depth(&sub, fwt, false, depth)) {
            stream->errmsg = sub.errmsg;
            return false;
        }
    }
    stream->state = sub.state;
    stream->bytes_left = parent_rem;
    return true;
}

static bool ob_skip_value_depth(ob_istream_t *stream, uint8_t wt, bool in_collection,
                                unsigned int depth) {
    if (depth > OB_MAX_DEPTH) {
        OB_RETURN_ERROR(stream, "nesting depth exceeded");
    }
    switch (wt) {
    case OB_WIRE_UINT:
    case OB_WIRE_SINT: {
        uint64_t dummy = 0;
        return ob_varint_decode(stream, &dummy);
    }
    case OB_WIRE_BOOL_FALSE:
        if (in_collection) {
            uint8_t b = 0;
            if (!ob_read(stream, &b, 1u)) {
                return false;
            }
            if (b > 1u) {
                OB_RETURN_ERROR(stream, "invalid bool byte");
            }
        }
        return true;
    case OB_WIRE_BOOL_TRUE:
        if (in_collection) {
            OB_RETURN_ERROR(stream, "invalid WireBoolTrue in container");
        }
        return true;
    case OB_WIRE_FIXED32:
    case OB_WIRE_SFIXED32:
    case OB_WIRE_FLOAT32:
        return ob_skip_bytes(stream, 4u);
    case OB_WIRE_FIXED64:
    case OB_WIRE_SFIXED64:
    case OB_WIRE_FLOAT64:
        return ob_skip_bytes(stream, 8u);
    case OB_WIRE_STRING: {
        uint64_t blen = 0;
        if (!ob_varint_decode(stream, &blen)) {
            return false;
        }
        if (blen > (uint64_t)stream->bytes_left) {
            OB_RETURN_ERROR(stream, "string length exceeds stream");
        }
        if (stream->callback == buf_read_callback) {
            const uint8_t *src = (const uint8_t *)stream->state;
            if (!ob_valid_utf8(src, (size_t)blen)) {
                OB_RETURN_ERROR(stream, "invalid UTF-8");
            }
            stream->state = (void *)(src + (size_t)blen);
            stream->bytes_left -= (size_t)blen;
            return true;
        }
        ob_utf8_stream_t utf8 = {0u, 0x80u, 0xBFu};
        size_t rem = (size_t)blen;
        uint8_t chunk[32];
        while (rem > 0u) {
            size_t take = (rem < sizeof(chunk)) ? rem : sizeof(chunk);
            if (!ob_read(stream, chunk, take)) {
                return false;
            }
            if (!ob_utf8_stream_feed(&utf8, chunk, take)) {
                OB_RETURN_ERROR(stream, "invalid UTF-8");
            }
            rem -= take;
        }
        if (utf8.rem != 0u) {
            OB_RETURN_ERROR(stream, "invalid UTF-8");
        }
        return true;
    }
    case OB_WIRE_BYTES: {
        uint64_t blen = 0;
        if (!ob_varint_decode(stream, &blen)) {
            return false;
        }
        if (blen > (uint64_t)stream->bytes_left) {
            OB_RETURN_ERROR(stream, "bytes length exceeds stream");
        }
        return ob_skip_bytes(stream, (size_t)blen);
    }
    case OB_WIRE_EXTENDED: {
        uint64_t blen = 0;
        if (!ob_varint_decode(stream, &blen)) {
            return false;
        }
        if (blen < 1u || blen > (uint64_t)stream->bytes_left) {
            OB_RETURN_ERROR(stream, "extended length exceeds stream");
        }
        return ob_skip_bytes(stream, (size_t)blen);
    }
    case OB_WIRE_SUBMSG: {
        uint64_t blen = 0;
        if (!ob_varint_decode(stream, &blen)) {
            return false;
        }
        if (blen > (uint64_t)stream->bytes_left) {
            OB_RETURN_ERROR(stream, "submsg length exceeds stream");
        }
        return ob_skip_submsg_stream(stream, (size_t)blen, false, depth + 1u);
    }
    case OB_WIRE_ARRAY: {
        if (depth + 1u > OB_MAX_DEPTH) {
            OB_RETURN_ERROR(stream, "nesting depth exceeded");
        }
        uint64_t blen = 0;
        if (!ob_varint_decode(stream, &blen)) {
            return false;
        }
        if (blen < 2u || blen > (uint64_t)stream->bytes_left) {
            OB_RETURN_ERROR(stream, "array length exceeds stream");
        }
        ob_istream_t sub;
        sub.callback = stream->callback;
        sub.state = stream->state;
        sub.bytes_left = (size_t)blen;
        sub.errmsg = NULL;
        size_t parent_rem = stream->bytes_left - (size_t)blen;

        uint8_t elem_wt = 0;
        uint64_t count = 0;
        if (!ob_read(&sub, &elem_wt, 1u) || !ob_varint_decode(&sub, &count)) {
            stream->errmsg = sub.errmsg;
            return false;
        }
        if (elem_wt > 15u || elem_wt == OB_WIRE_BOOL_TRUE) {
            OB_RETURN_ERROR(stream, "invalid array element wire type");
        }
        if (count > (uint64_t)sub.bytes_left) {
            OB_RETURN_ERROR(stream, "array count exceeds body");
        }
        for (uint64_t i = 0; i < count; i++) {
            if (!ob_skip_value_depth(&sub, elem_wt, true, depth + 1u)) {
                stream->errmsg = sub.errmsg;
                return false;
            }
        }
        if (sub.bytes_left != 0u) {
            OB_RETURN_ERROR(stream, "trailing bytes in array");
        }
        stream->state = sub.state;
        stream->bytes_left = parent_rem;
        return true;
    }
    case OB_WIRE_MAP: {
        if (depth + 1u > OB_MAX_DEPTH) {
            OB_RETURN_ERROR(stream, "nesting depth exceeded");
        }
        uint64_t blen = 0;
        if (!ob_varint_decode(stream, &blen)) {
            return false;
        }
        if (blen < 3u || blen > (uint64_t)stream->bytes_left) {
            OB_RETURN_ERROR(stream, "map length exceeds stream");
        }
        ob_istream_t sub;
        sub.callback = stream->callback;
        sub.state = stream->state;
        sub.bytes_left = (size_t)blen;
        sub.errmsg = NULL;
        size_t parent_rem = stream->bytes_left - (size_t)blen;

        uint8_t kv[2];
        uint64_t count = 0;
        if (!ob_read(&sub, kv, 2u) || !ob_varint_decode(&sub, &count)) {
            stream->errmsg = sub.errmsg;
            return false;
        }
        if (!ob_is_valid_map_key_wt(kv[0]) || kv[1] > 15u || kv[1] == OB_WIRE_BOOL_TRUE) {
            OB_RETURN_ERROR(stream, "invalid map key/value wire type");
        }
        if (count > (uint64_t)sub.bytes_left / 2u) {
            OB_RETURN_ERROR(stream, "map count exceeds body");
        }
        for (uint64_t i = 0; i < count; i++) {
            if (!ob_skip_value_depth(&sub, kv[0], true, depth + 1u) ||
                !ob_skip_value_depth(&sub, kv[1], true, depth + 1u)) {
                stream->errmsg = sub.errmsg;
                return false;
            }
        }
        if (sub.bytes_left != 0u) {
            OB_RETURN_ERROR(stream, "trailing bytes in map");
        }
        stream->state = sub.state;
        stream->bytes_left = parent_rem;
        return true;
    }
    default:
        OB_RETURN_ERROR(stream, "invalid wire type");
    }
}

/* Binary search for tag in desc->fields (sorted ascending by tag). */
static const ob_field_t *find_field(const ob_msgdesc_t *desc, uint16_t tag, uint16_t *idx_out) {
    uint16_t lo = 0;
    uint16_t hi = desc->field_count;
    while (lo < hi) {
        uint16_t mid = (uint16_t)(lo + ((hi - lo) / 2u));
        uint16_t mtag = desc->fields[mid].tag;
        if (mtag == tag) {
            if (idx_out != NULL) {
                *idx_out = mid;
            }
            return &desc->fields[mid];
        }
        if (mtag < tag) {
            lo = (uint16_t)(mid + 1u);
        } else {
            hi = mid;
        }
    }
    return NULL;
}

static inline size_t repeated_elem_stride(const ob_field_t *field) {
    if (field->wire_type == OB_WIRE_BYTES && (field->flags & OB_FLAG_FIXED_LEN) == 0u) {
        return OB_BYTES_STRIDE(field->data_size);
    }
    return (size_t)field->data_size;
}

static bool decode_msg_depth(ob_istream_t *stream, const ob_msgdesc_t *desc,
                             void *dst_struct, unsigned int depth);

/* Decode a bounded substream of length sub_len into a sub-message. */
static bool decode_submsg_bounded(ob_istream_t *stream, const ob_msgdesc_t *subdesc,
                                  void *dst_sub, unsigned int depth) {
    uint64_t sub_len = 0;
    if (!ob_varint_decode(stream, &sub_len)) {
        return false;
    }
    if (sub_len > (uint64_t)stream->bytes_left) {
        OB_RETURN_ERROR(stream, "submessage length exceeds stream");
    }
    ob_istream_t sub = *stream;
    sub.bytes_left = (size_t)sub_len;
    if (!decode_msg_depth(&sub, subdesc, dst_sub, depth + 1u)) {
        stream->errmsg = sub.errmsg;
        return false;
    }
    if (sub.bytes_left != 0u) {
        OB_RETURN_ERROR(stream, "submessage trailing bytes");
    }
    stream->state = sub.state;
    stream->bytes_left -= (size_t)sub_len;
    return true;
}

/* Decode a single value payload (without field tag).
 * Note: For bool in container context, reads 1 byte (0 or 1). */
static bool decode_payload(ob_istream_t *stream, const ob_field_t *field,
                           void *ptr, unsigned int depth) {
    switch (field->wire_type) {
    case OB_WIRE_UINT: {
        uint64_t v = 0;
        if (!ob_varint_decode(stream, &v)) {
            return false;
        }
        if (field->data_size == 1u) {
            uint8_t v8 = (uint8_t)v;
            memcpy(ptr, &v8, sizeof(v8));
        } else if (field->data_size == 2u) {
            uint16_t v16 = (uint16_t)v;
            memcpy(ptr, &v16, sizeof(v16));
        } else if (field->data_size == 4u) {
            uint32_t v32 = (uint32_t)v;
            memcpy(ptr, &v32, sizeof(v32));
        } else if (field->data_size == 8u) {
            memcpy(ptr, &v, sizeof(v));
        } else {
            OB_RETURN_ERROR(stream, "invalid integer field size");
        }
        return true;
    }

    case OB_WIRE_SINT: {
        uint64_t raw = 0;
        if (!ob_varint_decode(stream, &raw)) {
            return false;
        }
        int64_t v = ob_zigzag_decode_inline(raw);
        if (field->data_size == 1u) {
            int8_t v8 = (int8_t)v;
            memcpy(ptr, &v8, sizeof(v8));
        } else if (field->data_size == 2u) {
            int16_t v16 = (int16_t)v;
            memcpy(ptr, &v16, sizeof(v16));
        } else if (field->data_size == 4u) {
            int32_t v32 = (int32_t)v;
            memcpy(ptr, &v32, sizeof(v32));
        } else if (field->data_size == 8u) {
            memcpy(ptr, &v, sizeof(v));
        } else {
            OB_RETURN_ERROR(stream, "invalid integer field size");
        }
        return true;
    }

    case OB_WIRE_BOOL_FALSE: {
        uint8_t b = 0;
        if (!ob_read(stream, &b, 1u)) {
            return false;
        }
        if (b > 1u) {
            OB_RETURN_ERROR(stream, "invalid boolean value");
        }
        bool v = (b == 1u);
        memcpy(ptr, &v, sizeof(v));
        return true;
    }

    case OB_WIRE_FIXED32:
    case OB_WIRE_SFIXED32:
    case OB_WIRE_FLOAT32: {
        if (field->data_size != 4u) {
            OB_RETURN_ERROR(stream, "invalid 32-bit field size");
        }
        uint32_t bits = 0;
        if (!read_le32(stream, &bits)) {
            return false;
        }
        memcpy(ptr, &bits, sizeof(bits));
        return true;
    }

    case OB_WIRE_FIXED64:
    case OB_WIRE_SFIXED64:
    case OB_WIRE_FLOAT64: {
        if (field->data_size != 8u) {
            OB_RETURN_ERROR(stream, "invalid 64-bit field size");
        }
        uint64_t bits = 0;
        if (!read_le64(stream, &bits)) {
            return false;
        }
        memcpy(ptr, &bits, sizeof(bits));
        return true;
    }

    case OB_WIRE_STRING: {
        uint64_t slen = 0;
        if (!ob_varint_decode(stream, &slen)) {
            return false;
        }
        if (field->data_size == 0u || slen >= (uint64_t)field->data_size) {
            OB_RETURN_ERROR(stream, "string exceeds max_size");
        }
        if (slen > (uint64_t)stream->bytes_left) {
            OB_RETURN_ERROR(stream, "string length exceeds stream");
        }
        uint8_t *dst = (uint8_t *)ptr;
        if (!ob_read(stream, dst, (size_t)slen)) {
            return false;
        }
        dst[slen] = '\0';
        if (memchr(dst, 0, (size_t)slen) != NULL) {
            OB_RETURN_ERROR(stream, "embedded NUL in string");
        }
        if (!ob_valid_utf8(dst, (size_t)slen)) {
            OB_RETURN_ERROR(stream, "invalid UTF-8 in string");
        }
        return true;
    }

    case OB_WIRE_BYTES: {
        uint64_t blen = 0;
        if (!ob_varint_decode(stream, &blen)) {
            return false;
        }
        if (blen > (uint64_t)stream->bytes_left) {
            OB_RETURN_ERROR(stream, "bytes length exceeds stream");
        }
        if ((field->flags & OB_FLAG_FIXED_LEN) != 0u) {
            if (blen != (uint64_t)field->data_size) {
                OB_RETURN_ERROR(stream, "fixed_length bytes size mismatch");
            }
            return ob_read(stream, (uint8_t *)ptr, (size_t)blen);
        } else {
            if (blen > (uint64_t)field->data_size) {
                OB_RETURN_ERROR(stream, "bytes exceeds max_size");
            }
            uint16_t sz = (uint16_t)blen;
            memcpy(ptr, &sz, sizeof(sz));
            return ob_read(stream, (uint8_t *)ptr + sizeof(uint16_t), (size_t)blen);
        }
    }

    case OB_WIRE_SUBMSG: {
        if (field->submsg == NULL) {
            OB_RETURN_ERROR(stream, "missing submsg descriptor");
        }
        return decode_submsg_bounded(stream, field->submsg, ptr, depth);
    }

    default:
        OB_RETURN_ERROR(stream, "unsupported wire type");
    }
}

static bool decode_array_field(ob_istream_t *stream, const ob_field_t *field,
                               uint8_t *base, unsigned int depth) {
    if (depth + 1u > OB_MAX_DEPTH) {
        OB_RETURN_ERROR(stream, "max nesting depth exceeded");
    }
    uint64_t body_len = 0;
    if (!ob_varint_decode(stream, &body_len)) {
        return false;
    }
    if (body_len < 2u || body_len > (uint64_t)stream->bytes_left) {
        OB_RETURN_ERROR(stream, "invalid array length");
    }

    ob_istream_t sub = *stream;
    sub.bytes_left = (size_t)body_len;

    uint8_t elem_wt = 0;
    if (!ob_read(&sub, &elem_wt, 1u)) {
        stream->errmsg = sub.errmsg;
        return false;
    }
    if (elem_wt != field->wire_type) {
        OB_RETURN_ERROR(stream, "array element wire type mismatch");
    }

    uint64_t count = 0;
    if (!ob_varint_decode(&sub, &count)) {
        stream->errmsg = sub.errmsg;
        return false;
    }

    /* Validate declared count against remaining payload bytes before touching dst_struct. */
    {
        size_t width = 0u;
        switch (elem_wt) {
        case OB_WIRE_BOOL_FALSE:
            width = 1u;
            break;
        case OB_WIRE_FIXED32:
        case OB_WIRE_SFIXED32:
        case OB_WIRE_FLOAT32:
            width = 4u;
            break;
        case OB_WIRE_FIXED64:
        case OB_WIRE_SFIXED64:
        case OB_WIRE_FLOAT64:
            width = 8u;
            break;
        default:
            break;
        }
        if (width > 0u) {
            if ((sub.bytes_left % width) != 0u || count != (uint64_t)(sub.bytes_left / width)) {
                OB_RETURN_ERROR(stream, "array count does not match body size");
            }
        } else if ((count == 0u && sub.bytes_left != 0u) || count > (uint64_t)sub.bytes_left) {
            OB_RETURN_ERROR(stream, "array count exceeds body size");
        }
    }

    uint8_t *arr_ptr = base + field->data_offset;
    size_t stride = repeated_elem_stride(field);

    if ((field->flags & OB_FLAG_FIXED_LEN) != 0u) {
        if (count != (uint64_t)field->array_size) {
            OB_RETURN_ERROR(stream, "fixed_length array count mismatch");
        }
        for (uint16_t i = 0; i < field->array_size; i++) {
            uint8_t *elem_ptr = arr_ptr + ((size_t)i * stride);
            if (field->wire_type == OB_WIRE_SUBMSG) {
                ob_msg_init(field->submsg, elem_ptr);
            }
            if (!decode_payload(&sub, field, elem_ptr, depth + 1u)) {
                stream->errmsg = sub.errmsg;
                return false;
            }
        }
    } else {
        uint16_t existing = 0;
        memcpy(&existing, base + field->size_offset, sizeof(existing));
        if (existing > field->array_size || count > (uint64_t)(field->array_size - existing)) {
            OB_RETURN_ERROR(stream, "array count exceeds max_count");
        }
        for (uint64_t i = 0; i < count; i++) {
            uint8_t *elem_ptr = arr_ptr + ((size_t)(existing + i) * stride);
            if (field->wire_type == OB_WIRE_SUBMSG) {
                ob_msg_init(field->submsg, elem_ptr);
            }
            if (!decode_payload(&sub, field, elem_ptr, depth + 1u)) {
                stream->errmsg = sub.errmsg;
                return false;
            }
        }
        uint16_t new_count = (uint16_t)(existing + count);
        memcpy(base + field->size_offset, &new_count, sizeof(new_count));
    }

    if (sub.bytes_left != 0u) {
        OB_RETURN_ERROR(stream, "array trailing bytes");
    }
    stream->state = sub.state;
    stream->bytes_left -= (size_t)body_len;
    return true;
}

static bool map_keys_equal(const ob_field_t *kfield, const void *a, const void *b) {
    switch (kfield->wire_type) {
    case OB_WIRE_STRING:
        return strcmp((const char *)a, (const char *)b) == 0;
    case OB_WIRE_BOOL_FALSE: {
        bool va = false;
        bool vb = false;
        memcpy(&va, a, sizeof(va));
        memcpy(&vb, b, sizeof(vb));
        return va == vb;
    }
    case OB_WIRE_BYTES:
        if ((kfield->flags & OB_FLAG_FIXED_LEN) != 0u) {
            return memcmp(a, b, kfield->data_size) == 0;
        } else {
            uint16_t sa = 0;
            uint16_t sb = 0;
            memcpy(&sa, a, sizeof(sa));
            memcpy(&sb, b, sizeof(sb));
            if (sa != sb) {
                return false;
            }
            return memcmp((const uint8_t *)a + sizeof(uint16_t),
                          (const uint8_t *)b + sizeof(uint16_t), sa) == 0;
        }
    case OB_WIRE_UINT:
    case OB_WIRE_SINT:
    case OB_WIRE_FIXED32:
    case OB_WIRE_SFIXED32:
    case OB_WIRE_FIXED64:
    case OB_WIRE_SFIXED64:
        return memcmp(a, b, kfield->data_size) == 0;
    default:
        return false;
    }
}

static void zero_field_value(const ob_field_t *field, void *ptr) {
    if (field->wire_type == OB_WIRE_BYTES && (field->flags & OB_FLAG_FIXED_LEN) == 0u) {
        memset(ptr, 0, OB_BYTES_STRIDE(field->data_size));
    } else {
        memset(ptr, 0, field->data_size);
    }
}

static void init_field_value(const ob_field_t *field, void *ptr) {
    if (field->wire_type == OB_WIRE_SUBMSG && field->submsg != NULL) {
        ob_msg_init(field->submsg, ptr);
    } else {
        zero_field_value(field, ptr);
    }
}

/* Incremental UTF-8 validator state for chunked string decoding. */
static bool ob_utf8_stream_feed(ob_utf8_stream_t *st, const uint8_t *buf, size_t len) {
    for (size_t i = 0; i < len; i++) {
        uint8_t b = buf[i];
        if (st->rem > 0u) {
            if (b < st->min_cont || b > st->max_cont) {
                return false;
            }
            st->rem--;
            st->min_cont = 0x80u;
            st->max_cont = 0xBFu;
        } else if (b < 0x80u) {
            continue;
        } else if (b >= 0xC2u && b <= 0xDFu) {
            st->rem = 1u;
            st->min_cont = 0x80u;
            st->max_cont = 0xBFu;
        } else if (b == 0xE0u) {
            st->rem = 2u;
            st->min_cont = 0xA0u;
            st->max_cont = 0xBFu;
        } else if ((b >= 0xE1u && b <= 0xECu) || (b >= 0xEEu && b <= 0xEFu)) {
            st->rem = 2u;
            st->min_cont = 0x80u;
            st->max_cont = 0xBFu;
        } else if (b == 0xEDu) {
            st->rem = 2u;
            st->min_cont = 0x80u;
            st->max_cont = 0x9Fu;
        } else if (b == 0xF0u) {
            st->rem = 3u;
            st->min_cont = 0x90u;
            st->max_cont = 0xBFu;
        } else if (b >= 0xF1u && b <= 0xF3u) {
            st->rem = 3u;
            st->min_cont = 0x80u;
            st->max_cont = 0xBFu;
        } else if (b == 0xF4u) {
            st->rem = 3u;
            st->min_cont = 0x80u;
            st->max_cont = 0x8Fu;
        } else {
            return false;
        }
    }
    return true;
}

/* Decode a map key from sub when the map array is already at max_count, and
 * check whether it matches an existing entry in [0, cur_count).
 *
 * String keys < 256 bytes use a single stack buffer for direct strcmp; keys
 * >= 256 bytes stream in 64-byte chunks to keep stack usage bounded on embedded
 * targets. Both paths enforce identical embedded-NUL and UTF-8 validation. */
static bool find_existing_map_key(ob_istream_t *sub, const ob_field_t *kfield,
                                  const uint8_t *arr_ptr, uint16_t cur_count,
                                  size_t stride, unsigned int depth,
                                  bool *found_out, uint16_t *idx_out) {
    *found_out = false;
    *idx_out = 0u;

    if (kfield->wire_type == OB_WIRE_STRING) {
        uint64_t slen = 0;
        if (!ob_varint_decode(sub, &slen)) {
            return false;
        }
        if (kfield->data_size == 0u || slen >= (uint64_t)kfield->data_size) {
            OB_RETURN_ERROR(sub, "string exceeds max_size");
        }
        if (slen > (uint64_t)sub->bytes_left) {
            OB_RETURN_ERROR(sub, "string length exceeds stream");
        }
        if (slen < 256u) {
            char tmp[256];
            if (!ob_read(sub, (uint8_t *)tmp, (size_t)slen)) {
                return false;
            }
            tmp[slen] = '\0';
            for (size_t k = 0; k < (size_t)slen; k++) {
                if (tmp[k] == '\0') {
                    OB_RETURN_ERROR(sub, "embedded NUL in string");
                }
            }
            if (!ob_valid_utf8((const uint8_t *)tmp, (size_t)slen)) {
                OB_RETURN_ERROR(sub, "invalid UTF-8 in string");
            }
            for (uint16_t j = 0; j < cur_count; j++) {
                const uint8_t *existing_key = arr_ptr + ((size_t)j * stride) + kfield->data_offset;
                if (strcmp((const char *)existing_key, tmp) == 0) {
                    *found_out = true;
                    *idx_out = j;
                    return true;
                }
            }
            return true;
        }
        /* Large string key (>= 256 bytes): compare in 64-byte chunks against existing keys.
         * Since struct_size <= 65535 and stride >= data_size >= 257, cur_count <= 255. */
        uint8_t cand_bits[32];
        memset(cand_bits, 0, sizeof(cand_bits));
        uint16_t limit = (cur_count < 256u) ? cur_count : 256u;
        for (uint16_t j = 0; j < limit; j++) {
            const char *existing_key = (const char *)(arr_ptr + ((size_t)j * stride) + kfield->data_offset);
            if (strlen(existing_key) == (size_t)slen) {
                cand_bits[j / 8u] |= (uint8_t)(1u << (j % 8u));
            }
        }
        uint8_t chunk[64];
        ob_utf8_stream_t utf8 = {0u, 0x80u, 0xBFu};
        size_t off = 0u;
        while (off < (size_t)slen) {
            size_t rem = (size_t)slen - off;
            size_t take = (rem > sizeof(chunk)) ? sizeof(chunk) : rem;
            if (!ob_read(sub, chunk, take)) {
                return false;
            }
            for (size_t k = 0; k < take; k++) {
                if (chunk[k] == 0u) {
                    OB_RETURN_ERROR(sub, "embedded NUL in string");
                }
            }
            if (!ob_utf8_stream_feed(&utf8, chunk, take)) {
                OB_RETURN_ERROR(sub, "invalid UTF-8 in string");
            }
            for (uint16_t j = 0; j < limit; j++) {
                if ((cand_bits[j / 8u] & (uint8_t)(1u << (j % 8u))) != 0u) {
                    const uint8_t *existing_key = arr_ptr + ((size_t)j * stride) + kfield->data_offset;
                    if (memcmp(existing_key + off, chunk, take) != 0) {
                        cand_bits[j / 8u] &= (uint8_t)~(1u << (j % 8u));
                    }
                }
            }
            off += take;
        }
        if (utf8.rem != 0u) {
            OB_RETURN_ERROR(sub, "invalid UTF-8 in string");
        }
        for (uint16_t j = 0; j < limit; j++) {
            if ((cand_bits[j / 8u] & (uint8_t)(1u << (j % 8u))) != 0u) {
                *found_out = true;
                *idx_out = j;
                return true;
            }
        }
        return true;
    }

    if (kfield->wire_type == OB_WIRE_BYTES || !ob_is_valid_map_key_wt(kfield->wire_type)) {
        OB_RETURN_ERROR(sub, "invalid map key wire type");
    }

    if (kfield->data_size <= sizeof(uint64_t)) {
        uint64_t key_buf = 0u;
        if (!decode_payload(sub, kfield, &key_buf, depth)) {
            return false;
        }
        for (uint16_t j = 0; j < cur_count; j++) {
            const uint8_t *existing_key = arr_ptr + ((size_t)j * stride) + kfield->data_offset;
            if (map_keys_equal(kfield, existing_key, &key_buf)) {
                *found_out = true;
                *idx_out = j;
                return true;
            }
        }
        return true;
    }

    return true;
}

static bool decode_map_field(ob_istream_t *stream, const ob_field_t *field,
                             uint8_t *base, unsigned int depth) {
    if (depth + 1u > OB_MAX_DEPTH) {
        OB_RETURN_ERROR(stream, "max nesting depth exceeded");
    }
    const ob_msgdesc_t *entry_desc = field->submsg;
    if (entry_desc == NULL || entry_desc->field_count != 2u) {
        OB_RETURN_ERROR(stream, "invalid map entry descriptor");
    }
    const ob_field_t *kfield = &entry_desc->fields[0];
    const ob_field_t *vfield = &entry_desc->fields[1];

    uint64_t body_len = 0;
    if (!ob_varint_decode(stream, &body_len)) {
        return false;
    }
    if (body_len < 3u || body_len > (uint64_t)stream->bytes_left) {
        OB_RETURN_ERROR(stream, "invalid map length");
    }

    ob_istream_t sub = *stream;
    sub.bytes_left = (size_t)body_len;

    uint8_t header[2];
    if (!ob_read(&sub, header, 2u)) {
        stream->errmsg = sub.errmsg;
        return false;
    }
    if (!ob_is_valid_map_key_wt(header[0]) || header[0] != kfield->wire_type ||
        header[1] != vfield->wire_type) {
        OB_RETURN_ERROR(stream, "map wire type mismatch");
    }

    uint64_t count = 0;
    if (!ob_varint_decode(&sub, &count)) {
        stream->errmsg = sub.errmsg;
        return false;
    }
    if ((count == 0u && sub.bytes_left != 0u) || count > (uint64_t)(sub.bytes_left / 2u)) {
        OB_RETURN_ERROR(stream, "map count exceeds body size");
    }

    uint16_t cur_count = 0;
    memcpy(&cur_count, base + field->size_offset, sizeof(cur_count));
    if (cur_count > field->array_size) {
        OB_RETURN_ERROR(stream, "map count exceeds max_count");
    }

    uint8_t *arr_ptr = base + field->data_offset;
    size_t stride = (size_t)field->data_size;
    for (uint64_t i = 0; i < count; i++) {
        uint8_t *target = NULL;
        bool is_new = false;

        if (cur_count < field->array_size) {
            uint8_t *slot = arr_ptr + ((size_t)cur_count * stride);
            memset(slot, 0, stride);
            if (!decode_payload(&sub, kfield, slot + kfield->data_offset, depth + 1u)) {
                stream->errmsg = sub.errmsg;
                return false;
            }
            for (uint16_t j = 0; j < cur_count; j++) {
                uint8_t *cand = arr_ptr + ((size_t)j * stride);
                if (map_keys_equal(kfield, cand + kfield->data_offset, slot + kfield->data_offset)) {
                    target = cand;
                    break;
                }
            }
            if (target != NULL) {
                memset(slot, 0, stride);
                init_field_value(vfield, target + vfield->data_offset);
            } else {
                target = slot;
                if (vfield->wire_type == OB_WIRE_SUBMSG && vfield->submsg != NULL &&
                    vfield->submsg->init_defaults != NULL) {
                    vfield->submsg->init_defaults(target + vfield->data_offset);
                }
                is_new = true;
            }
        } else {
            bool found = false;
            uint16_t match_idx = 0u;
            if (!find_existing_map_key(&sub, kfield, arr_ptr, cur_count, stride,
                                       depth + 1u, &found, &match_idx)) {
                stream->errmsg = sub.errmsg;
                return false;
            }
            if (!found) {
                OB_RETURN_ERROR(stream, "map count exceeds max_count");
            }
            target = arr_ptr + ((size_t)match_idx * stride);
            init_field_value(vfield, target + vfield->data_offset);
        }

        if (!decode_payload(&sub, vfield, target + vfield->data_offset, depth + 1u)) {
            stream->errmsg = sub.errmsg;
            return false;
        }
        if ((vfield->flags & OB_FLAG_OPTIONAL) != 0u) {
            bool has_val = true;
            memcpy(target + vfield->size_offset, &has_val, sizeof(has_val));
        }
        if (is_new) {
            cur_count++;
        }
    }

    if (sub.bytes_left != 0u) {
        OB_RETURN_ERROR(stream, "map trailing bytes");
    }
    memcpy(base + field->size_offset, &cur_count, sizeof(cur_count));
    stream->state = sub.state;
    stream->bytes_left -= (size_t)body_len;
    return true;
}

#if OB_ENABLE_FAST_PATH
/* ==========================================================================
 * Buffer-stream fast path (keeps p/end in local registers, O(1) dense-tag
 * lookup, already_zeroed skip, SWAR string copy+validate, specialized arrays).
 * ========================================================================== */

static inline unsigned int ob_ctz64(uint64_t x) {
#if defined(__GNUC__) || defined(__clang__)
    return (unsigned int)__builtin_ctzll(x);
#else
    unsigned int n = 0u;
    while ((x & 1u) == 0u) {
        x >>= 1;
        n++;
    }
    return n;
#endif
}

static bool decode_msg_buf(const uint8_t **pp, const uint8_t *end,
                           const ob_msgdesc_t *desc, void *dst_struct,
                           unsigned int depth, bool already_zeroed,
                           const char **errmsg);

static OB_COLD_NOINLINE bool skip_value_buf(const uint8_t **pp, const uint8_t *end,
                                            uint8_t wt, unsigned int depth,
                                            const char **errmsg) {
    const uint8_t *p = *pp;
    size_t rem = (p == end) ? 0u : (size_t)(end - p);
    ob_istream_t tmp = ob_istream_from_buffer(p, rem);
    if (!ob_skip_value_depth(&tmp, wt, false, depth)) {
        *errmsg = tmp.errmsg;
        return false;
    }
    *pp = (const uint8_t *)tmp.state;
    return true;
}

OB_HOT_INLINE bool store_uint_field(void *ptr, uint16_t dsz, uint64_t v) {
    if (dsz == 4u) {
        uint32_t v32 = (uint32_t)v;
        memcpy(ptr, &v32, sizeof(v32));
    } else if (dsz == 8u) {
        memcpy(ptr, &v, sizeof(v));
    } else if (dsz == 2u) {
        uint16_t v16 = (uint16_t)v;
        memcpy(ptr, &v16, sizeof(v16));
    } else if (dsz == 1u) {
        uint8_t v8 = (uint8_t)v;
        memcpy(ptr, &v8, sizeof(v8));
    } else {
        return false;
    }
    return true;
}

OB_HOT_INLINE bool store_sint_field(void *ptr, uint16_t dsz, int64_t v) {
    if (dsz == 4u) {
        int32_t v32 = (int32_t)v;
        memcpy(ptr, &v32, sizeof(v32));
    } else if (dsz == 8u) {
        memcpy(ptr, &v, sizeof(v));
    } else if (dsz == 2u) {
        int16_t v16 = (int16_t)v;
        memcpy(ptr, &v16, sizeof(v16));
    } else if (dsz == 1u) {
        int8_t v8 = (int8_t)v;
        memcpy(ptr, &v8, sizeof(v8));
    } else {
        return false;
    }
    return true;
}

OB_HOT_INLINE bool decode_payload_buf(const uint8_t **pp, const uint8_t *end,
                                      const ob_field_t *field, void *ptr,
                                      unsigned int depth, bool sub_already_zeroed,
                                      const char **errmsg) {
    const uint8_t *p = *pp;
    switch (field->wire_type) {
    case OB_WIRE_UINT: {
        uint64_t v = 0u;
        p = ob_varint_decode_buf(p, end, &v, errmsg);
        if (p == NULL) {
            return false;
        }
        if (!store_uint_field(ptr, field->data_size, v)) {
            *errmsg = "invalid integer field size";
            return false;
        }
        *pp = p;
        return true;
    }

    case OB_WIRE_SINT: {
        uint64_t raw = 0u;
        p = ob_varint_decode_buf(p, end, &raw, errmsg);
        if (p == NULL) {
            return false;
        }
        if (!store_sint_field(ptr, field->data_size, ob_zigzag_decode_inline(raw))) {
            *errmsg = "invalid integer field size";
            return false;
        }
        *pp = p;
        return true;
    }

    case OB_WIRE_BOOL_FALSE: {
        if ((size_t)(end - p) < 1u) {
            *errmsg = "end-of-stream";
            return false;
        }
        uint8_t b = *p++;
        if (b > 1u) {
            *errmsg = "invalid boolean value";
            return false;
        }
        bool v = (b == 1u);
        memcpy(ptr, &v, sizeof(v));
        *pp = p;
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
            *errmsg = "end-of-stream";
            return false;
        }
        uint32_t bits = ob_load_le32(p);
        memcpy(ptr, &bits, sizeof(bits));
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
            *errmsg = "end-of-stream";
            return false;
        }
        uint64_t bits = ob_load_le64(p);
        memcpy(ptr, &bits, sizeof(bits));
        *pp = p + 8u;
        return true;
    }

    case OB_WIRE_STRING: {
        uint64_t slen = 0u;
        p = ob_varint_decode_buf(p, end, &slen, errmsg);
        if (p == NULL) {
            return false;
        }
        if (field->data_size == 0u || slen >= (uint64_t)field->data_size) {
            *errmsg = "string exceeds max_size";
            return false;
        }
        if (slen > (uint64_t)(end - p)) {
            *errmsg = "string length exceeds stream";
            return false;
        }
        if (!ob_copy_validate_str((uint8_t *)ptr, p, (size_t)slen, errmsg)) {
            return false;
        }
        *pp = (slen == 0u) ? p : (p + (size_t)slen);
        return true;
    }

    case OB_WIRE_BYTES: {
        uint64_t blen = 0u;
        p = ob_varint_decode_buf(p, end, &blen, errmsg);
        if (p == NULL) {
            return false;
        }
        if (blen > (uint64_t)(end - p)) {
            *errmsg = "bytes length exceeds stream";
            return false;
        }
        if ((field->flags & OB_FLAG_FIXED_LEN) != 0u) {
            if (blen != (uint64_t)field->data_size) {
                *errmsg = "fixed_length bytes size mismatch";
                return false;
            }
            if (blen > 0u) {
                memcpy(ptr, p, (size_t)blen);
                p += (size_t)blen;
            }
        } else {
            if (blen > (uint64_t)field->data_size) {
                *errmsg = "bytes exceeds max_size";
                return false;
            }
            uint16_t sz = (uint16_t)blen;
            memcpy(ptr, &sz, sizeof(sz));
            if (blen > 0u) {
                memcpy((uint8_t *)ptr + sizeof(uint16_t), p, (size_t)blen);
                p += (size_t)blen;
            }
        }
        *pp = p;
        return true;
    }

    case OB_WIRE_SUBMSG: {
        if (field->submsg == NULL) {
            *errmsg = "missing submsg descriptor";
            return false;
        }
        uint64_t sub_len = 0u;
        p = ob_varint_decode_buf(p, end, &sub_len, errmsg);
        if (p == NULL) {
            return false;
        }
        if (sub_len > (uint64_t)(end - p)) {
            *errmsg = "submessage length exceeds stream";
            return false;
        }
        const uint8_t *sub_end = (sub_len == 0u) ? p : (p + (size_t)sub_len);
        if (!decode_msg_buf(&p, sub_end, field->submsg, ptr, depth + 1u,
                            sub_already_zeroed, errmsg)) {
            return false;
        }
        if (p != sub_end) {
            *errmsg = "submessage trailing bytes";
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

static bool decode_array_buf(const uint8_t **pp, const uint8_t *end,
                             const ob_field_t *field, uint8_t *base,
                             unsigned int depth, bool already_zeroed,
                             const char **errmsg) {
    if (depth + 1u > OB_MAX_DEPTH) {
        *errmsg = "max nesting depth exceeded";
        return false;
    }
    const uint8_t *p = *pp;
    uint64_t body_len = 0u;
    p = ob_varint_decode_buf(p, end, &body_len, errmsg);
    if (p == NULL) {
        return false;
    }
    if (body_len < 2u || body_len > (uint64_t)(end - p)) {
        *errmsg = "invalid array length";
        return false;
    }

    const uint8_t *sub_end = p + (size_t)body_len;
    uint8_t elem_wt = *p++;
    if (elem_wt != field->wire_type) {
        *errmsg = "array element wire type mismatch";
        return false;
    }

    uint64_t count = 0u;
    p = ob_varint_decode_buf(p, sub_end, &count, errmsg);
    if (p == NULL) {
        return false;
    }

    size_t sub_rem = (size_t)(sub_end - p);
    size_t width = 0u;
    switch (elem_wt) {
    case OB_WIRE_BOOL_FALSE:
        width = 1u;
        break;
    case OB_WIRE_FIXED32:
    case OB_WIRE_SFIXED32:
    case OB_WIRE_FLOAT32:
        width = 4u;
        break;
    case OB_WIRE_FIXED64:
    case OB_WIRE_SFIXED64:
    case OB_WIRE_FLOAT64:
        width = 8u;
        break;
    default:
        break;
    }
    if (width > 0u) {
        if ((sub_rem % width) != 0u || count != (uint64_t)(sub_rem / width)) {
            *errmsg = "array count does not match body size";
            return false;
        }
    } else if ((count == 0u && sub_rem != 0u) || count > (uint64_t)sub_rem) {
        *errmsg = "array count exceeds body size";
        return false;
    }

    bool fixed_len = ((field->flags & OB_FLAG_FIXED_LEN) != 0u);
    uint16_t start_idx = 0u;
    if (fixed_len) {
        if (count != (uint64_t)field->array_size) {
            *errmsg = "fixed_length array count mismatch";
            return false;
        }
    } else {
        memcpy(&start_idx, base + field->size_offset, sizeof(start_idx));
        if (start_idx > field->array_size || count > (uint64_t)(field->array_size - start_idx)) {
            *errmsg = "array count exceeds max_count";
            return false;
        }
    }

    size_t stride = repeated_elem_stride(field);
    uint8_t *elem_base = base + field->data_offset + ((size_t)start_idx * stride);

    if (elem_wt == OB_WIRE_UINT) {
        uint16_t dsz = field->data_size;
        if (dsz == 4u) {
            for (uint64_t i = 0u; i < count; i++) {
                uint64_t v = 0u;
                p = ob_varint_decode_buf(p, sub_end, &v, errmsg);
                if (p == NULL) {
                    return false;
                }
                uint32_t v32 = (uint32_t)v;
                memcpy(elem_base + ((size_t)i * 4u), &v32, sizeof(v32));
            }
        } else {
            uint8_t *dst_elem = elem_base;
            for (uint64_t i = 0u; i < count; i++, dst_elem += stride) {
                uint64_t v = 0u;
                p = ob_varint_decode_buf(p, sub_end, &v, errmsg);
                if (p == NULL) {
                    return false;
                }
                if (!store_uint_field(dst_elem, dsz, v)) {
                    *errmsg = "invalid integer field size";
                    return false;
                }
            }
        }
    } else if (elem_wt == OB_WIRE_SINT) {
        uint16_t dsz = field->data_size;
        uint8_t *dst_elem = elem_base;
        for (uint64_t i = 0u; i < count; i++, dst_elem += stride) {
            uint64_t raw = 0u;
            p = ob_varint_decode_buf(p, sub_end, &raw, errmsg);
            if (p == NULL) {
                return false;
            }
            if (!store_sint_field(dst_elem, dsz, ob_zigzag_decode_inline(raw))) {
                *errmsg = "invalid integer field size";
                return false;
            }
        }
    } else if (elem_wt == OB_WIRE_STRING) {
        uint16_t max_sz = field->data_size;
        uint8_t *dst_elem = elem_base;
        for (uint64_t i = 0u; i < count; i++, dst_elem += stride) {
            uint64_t slen = 0u;
            p = ob_varint_decode_buf(p, sub_end, &slen, errmsg);
            if (p == NULL) {
                return false;
            }
            if (max_sz == 0u || slen >= (uint64_t)max_sz) {
                *errmsg = "string exceeds max_size";
                return false;
            }
            if (slen > (uint64_t)(sub_end - p)) {
                *errmsg = "string length exceeds stream";
                return false;
            }
            if (!ob_copy_validate_str(dst_elem, p, (size_t)slen, errmsg)) {
                return false;
            }
            if (slen > 0u) {
                p += (size_t)slen;
            }
        }
    } else if (elem_wt == OB_WIRE_SUBMSG) {
        if (count > 0u && field->submsg == NULL) {
            *errmsg = "missing submsg descriptor";
            return false;
        }
        const ob_msgdesc_t *subdesc = field->submsg;
        bool elem_zeroed = already_zeroed && !fixed_len;
        bool sub_already_zeroed = (subdesc != NULL && subdesc->init_defaults == NULL);
        uint8_t *dst_elem = elem_base;
        for (uint64_t i = 0u; i < count; i++, dst_elem += stride) {
            uint64_t sub_len = 0u;
            p = ob_varint_decode_buf(p, sub_end, &sub_len, errmsg);
            if (p == NULL) {
                return false;
            }
            if (sub_len > (uint64_t)(sub_end - p)) {
                *errmsg = "submessage length exceeds stream";
                return false;
            }
            if (!elem_zeroed) {
                ob_msg_init(subdesc, dst_elem);
            } else if (subdesc->init_defaults != NULL) {
                subdesc->init_defaults(dst_elem);
            }
            const uint8_t *item_end = (sub_len == 0u) ? p : (p + (size_t)sub_len);
            if (!decode_msg_buf(&p, item_end, subdesc, dst_elem, depth + 2u,
                                sub_already_zeroed, errmsg)) {
                return false;
            }
            if (p != item_end) {
                *errmsg = "submessage trailing bytes";
                return false;
            }
        }
    } else if (width == 4u || width == 8u) {
        if (count > 0u && field->data_size != width) {
            *errmsg = (width == 4u) ? "invalid 32-bit field size" : "invalid 64-bit field size";
            return false;
        }
        size_t total = (size_t)count * width;
        if (total > 0u) {
#if OB_LITTLE_ENDIAN
            memcpy(elem_base, p, total);
            p += total;
#else
            if (width == 4u) {
                for (uint64_t i = 0u; i < count; i++) {
                    uint32_t bits = ob_load_le32(p);
                    memcpy(elem_base + ((size_t)i * 4u), &bits, 4u);
                    p += 4u;
                }
            } else {
                for (uint64_t i = 0u; i < count; i++) {
                    uint64_t bits = ob_load_le64(p);
                    memcpy(elem_base + ((size_t)i * 8u), &bits, 8u);
                    p += 8u;
                }
            }
#endif
        }
    } else if (elem_wt == OB_WIRE_BOOL_FALSE) {
        for (uint64_t i = 0u; i < count; i++) {
            uint8_t b = *p++;
            if (b > 1u) {
                *errmsg = "invalid boolean value";
                return false;
            }
            bool v = (b == 1u);
            memcpy(elem_base + ((size_t)i * stride), &v, sizeof(v));
        }
    } else if (elem_wt == OB_WIRE_BYTES) {
        uint8_t *dst_elem = elem_base;
        for (uint64_t i = 0u; i < count; i++, dst_elem += stride) {
            uint64_t blen = 0u;
            p = ob_varint_decode_buf(p, sub_end, &blen, errmsg);
            if (p == NULL) {
                return false;
            }
            if (blen > (uint64_t)(sub_end - p)) {
                *errmsg = "bytes length exceeds stream";
                return false;
            }
            if ((field->flags & OB_FLAG_FIXED_LEN) != 0u) {
                if (blen != (uint64_t)field->data_size) {
                    *errmsg = "fixed_length bytes size mismatch";
                    return false;
                }
                if (blen > 0u) {
                    memcpy(dst_elem, p, (size_t)blen);
                    p += (size_t)blen;
                }
            } else {
                if (blen > (uint64_t)field->data_size) {
                    *errmsg = "bytes exceeds max_size";
                    return false;
                }
                uint16_t sz = (uint16_t)blen;
                memcpy(dst_elem, &sz, sizeof(sz));
                if (blen > 0u) {
                    memcpy(dst_elem + sizeof(uint16_t), p, (size_t)blen);
                    p += (size_t)blen;
                }
            }
        }
    } else {
        *errmsg = "unsupported wire type";
        return false;
    }

    if (p != sub_end) {
        *errmsg = "array trailing bytes";
        return false;
    }
    if (!fixed_len) {
        uint16_t new_count = (uint16_t)(start_idx + count);
        memcpy(base + field->size_offset, &new_count, sizeof(new_count));
    }
    *pp = p;
    return true;
}

static OB_COLD_NOINLINE bool decode_msg_buf_large(const uint8_t **pp, const uint8_t *end,
                                                  const ob_msgdesc_t *desc, void *dst_struct,
                                                  unsigned int depth, const char **errmsg) {
    const uint8_t *p = *pp;
    size_t rem = (p == end) ? 0u : (size_t)(end - p);
    ob_istream_t tmp = ob_istream_from_buffer(p, rem);
    if (!decode_msg_depth(&tmp, desc, dst_struct, depth)) {
        *errmsg = tmp.errmsg;
        return false;
    }
    *pp = (const uint8_t *)tmp.state;
    return true;
}

static bool decode_msg_buf(const uint8_t **pp, const uint8_t *end,
                           const ob_msgdesc_t *desc, void *dst_struct,
                           unsigned int depth, bool already_zeroed,
                           const char **errmsg) {
    if (depth > OB_MAX_DEPTH) {
        *errmsg = "max nesting depth exceeded";
        return false;
    }

    uint16_t field_count = desc->field_count;
    if (field_count > 64u) {
        return decode_msg_buf_large(pp, end, desc, dst_struct, depth, errmsg);
    }

    const uint8_t *p = *pp;
    uint8_t *base = (uint8_t *)dst_struct;
    const ob_field_t *fields = desc->fields;
    uint64_t seen_mask = 0u;

    while (p < end) {
        uint64_t raw_tag;
        uint8_t b0 = p[0];
        if ((b0 & 1u) != 0u) {
            raw_tag = (uint64_t)(b0 >> 1);
            p += 1u;
        } else if ((b0 & 2u) != 0u && (size_t)(end - p) >= 2u) {
            raw_tag = (uint64_t)(ob_load_le16(p) >> 2);
            p += 2u;
        } else {
            p = ob_varint_decode_buf(p, end, &raw_tag, errmsg);
            if (p == NULL) {
                return false;
            }
        }

        uint64_t fnum = raw_tag >> 4;
        uint8_t wt = (uint8_t)(raw_tag & 0x0Fu);

        if (fnum > OB_MAX_FIELD_NUM) {
            *errmsg = "invalid field number";
            return false;
        }

        /* Validate and skip Field #0 (SchemaMeta). */
        if (fnum == 0u) {
            if (wt != OB_WIRE_SUBMSG) {
                *errmsg = "invalid Field #0 wire type";
                return false;
            }
            uint64_t f0_len = 0u;
            p = ob_varint_decode_buf(p, end, &f0_len, errmsg);
            if (p == NULL || f0_len > (uint64_t)(end - p)) {
                if (*errmsg == NULL) {
                    *errmsg = "Field #0 length exceeds stream";
                }
                return false;
            }
            ob_istream_t tmp = ob_istream_from_buffer(p, (size_t)f0_len);
            if (!ob_skip_submsg_stream(&tmp, (size_t)f0_len, true, depth + 1u)) {
                *errmsg = tmp.errmsg;
                return false;
            }
            p = (const uint8_t *)tmp.state;
            continue;
        }

        /* O(1) dense-tag fast check before falling back to binary search. */
        const ob_field_t *field = NULL;
        uint16_t field_idx = 0u;
        if (fnum <= (uint64_t)field_count && fields[fnum - 1u].tag == (uint16_t)fnum) {
            field_idx = (uint16_t)(fnum - 1u);
            field = &fields[field_idx];
        } else if (fnum <= UINT16_MAX) {
            field = find_field(desc, (uint16_t)fnum, &field_idx);
        }

        if (field == NULL) {
            if (!skip_value_buf(&p, end, wt, depth, errmsg)) {
                return false;
            }
            continue;
        }

        uint8_t flags = field->flags;

        if ((flags & (OB_FLAG_REPEATED | OB_FLAG_MAP)) != 0u) {
            if ((flags & OB_FLAG_REPEATED) != 0u) {
                if (wt != OB_WIRE_ARRAY) {
                    if (!skip_value_buf(&p, end, wt, depth, errmsg)) {
                        return false;
                    }
                    continue;
                }
                if (!decode_array_buf(&p, end, field, base, depth, already_zeroed, errmsg)) {
                    return false;
                }
            } else {
                if (wt != OB_WIRE_MAP) {
                    if (!skip_value_buf(&p, end, wt, depth, errmsg)) {
                        return false;
                    }
                    continue;
                }
                size_t rem = (p == end) ? 0u : (size_t)(end - p);
                ob_istream_t tmp = ob_istream_from_buffer(p, rem);
                if (!decode_map_field(&tmp, field, base, depth)) {
                    *errmsg = tmp.errmsg;
                    return false;
                }
                p = (const uint8_t *)tmp.state;
            }
            seen_mask |= (1ULL << field_idx);
            continue;
        }

        /* Singular / Optional / Required / Oneof */
        if (field->wire_type == OB_WIRE_BOOL_FALSE) {
            if (wt != OB_WIRE_BOOL_FALSE && wt != OB_WIRE_BOOL_TRUE) {
                if (!skip_value_buf(&p, end, wt, depth, errmsg)) {
                    return false;
                }
                continue;
            }
            bool bval = (wt == OB_WIRE_BOOL_TRUE);
            if ((flags & OB_FLAG_ONEOF) != 0u) {
                uint16_t tag16 = field->tag;
                memcpy(base + field->size_offset, &tag16, sizeof(tag16));
            } else if ((flags & OB_FLAG_OPTIONAL) != 0u) {
                bool has_val = true;
                memcpy(base + field->size_offset, &has_val, sizeof(has_val));
            }
            memcpy(base + field->data_offset, &bval, sizeof(bval));
            seen_mask |= (1ULL << field_idx);
            continue;
        }

        if (wt != field->wire_type) {
            if (!skip_value_buf(&p, end, wt, depth, errmsg)) {
                return false;
            }
            continue;
        }

        uint8_t *dst_ptr = base + field->data_offset;
        bool sub_already_zeroed = false;
        if (flags != OB_FLAG_SINGULAR) {
            if ((flags & OB_FLAG_ONEOF) != 0u) {
                uint16_t prev_which = 0u;
                memcpy(&prev_which, base + field->size_offset, sizeof(prev_which));
                if (prev_which != field->tag) {
                    if (prev_which == 0u && already_zeroed) {
                        if (field->wire_type == OB_WIRE_SUBMSG && field->submsg != NULL) {
                            if (field->submsg->init_defaults != NULL) {
                                field->submsg->init_defaults(dst_ptr);
                            } else {
                                sub_already_zeroed = true;
                            }
                        }
                    } else {
                        init_field_value(field, dst_ptr);
                        sub_already_zeroed = (field->wire_type == OB_WIRE_SUBMSG &&
                                              field->submsg != NULL &&
                                              field->submsg->init_defaults == NULL);
                    }
                }
                uint16_t tag16 = field->tag;
                memcpy(base + field->size_offset, &tag16, sizeof(tag16));
            } else if ((flags & OB_FLAG_OPTIONAL) != 0u) {
                bool prev_has = false;
                memcpy(&prev_has, base + field->size_offset, sizeof(prev_has));
                if (!prev_has && field->wire_type == OB_WIRE_SUBMSG && field->submsg != NULL) {
                    if (already_zeroed) {
                        if (field->submsg->init_defaults != NULL) {
                            field->submsg->init_defaults(dst_ptr);
                        } else {
                            sub_already_zeroed = true;
                        }
                    } else {
                        ob_msg_init(field->submsg, dst_ptr);
                        sub_already_zeroed = (field->submsg->init_defaults == NULL);
                    }
                }
                bool has_val = true;
                memcpy(base + field->size_offset, &has_val, sizeof(has_val));
            } else if (field->wire_type == OB_WIRE_SUBMSG && already_zeroed &&
                       field->submsg != NULL && field->submsg->init_defaults == NULL &&
                       (seen_mask & (1ULL << field_idx)) == 0u) {
                sub_already_zeroed = true;
            }
        } else if (field->wire_type == OB_WIRE_SUBMSG && already_zeroed &&
                   field->submsg != NULL && field->submsg->init_defaults == NULL &&
                   (seen_mask & (1ULL << field_idx)) == 0u) {
            sub_already_zeroed = true;
        }

        if (!decode_payload_buf(&p, end, field, dst_ptr, depth, sub_already_zeroed, errmsg)) {
            return false;
        }
        seen_mask |= (1ULL << field_idx);
    }

    uint64_t all_mask = (field_count == 64u) ? UINT64_MAX : ((1ULL << field_count) - 1ULL);
    uint64_t missing = all_mask & ~seen_mask;
    while (missing != 0u) {
        unsigned int idx = ob_ctz64(missing);
        missing &= (missing - 1u);
        if ((fields[idx].flags & OB_FLAG_REQUIRED) != 0u) {
            *errmsg = "missing required field";
            return false;
        }
    }

    *pp = p;
    return true;
}
#endif /* OB_ENABLE_FAST_PATH */

/* ==========================================================================
 * Streaming callback path (custom ob_istream_t callbacks).
 * ========================================================================== */

static bool decode_msg_depth(ob_istream_t *stream, const ob_msgdesc_t *desc,
                             void *dst_struct, unsigned int depth) {
    if (depth > OB_MAX_DEPTH) {
        OB_RETURN_ERROR(stream, "max nesting depth exceeded");
    }

    uint8_t *base = (uint8_t *)dst_struct;
    uint8_t seen_bits[32];
    bool check_required = false;
    for (uint16_t i = 0; i < desc->field_count; i++) {
        if ((desc->fields[i].flags & OB_FLAG_REQUIRED) != 0u) {
            if (i >= 256u) {
                OB_RETURN_ERROR(stream, "required field index exceeds 255");
            }
            check_required = true;
        }
    }
    if (check_required) {
        memset(seen_bits, 0, sizeof(seen_bits));
    }

    while (stream->bytes_left > 0u) {
        uint64_t raw_tag = 0;
        if (!ob_varint_decode(stream, &raw_tag)) {
            return false;
        }
        uint64_t fnum = raw_tag >> 4;
        uint8_t wt = (uint8_t)(raw_tag & 0x0Fu);

        if (fnum > OB_MAX_FIELD_NUM) {
            OB_RETURN_ERROR(stream, "invalid field number");
        }

        /* Validate and skip Field #0 (SchemaMeta). */
        if (fnum == 0u) {
            if (wt != OB_WIRE_SUBMSG) {
                OB_RETURN_ERROR(stream, "invalid Field #0 wire type");
            }
            uint64_t f0_len = 0;
            if (!ob_varint_decode(stream, &f0_len) || f0_len > (uint64_t)stream->bytes_left) {
                if (stream->errmsg == NULL) {
                    stream->errmsg = "Field #0 length exceeds stream";
                }
                return false;
            }
            if (!ob_skip_submsg_stream(stream, (size_t)f0_len, true, depth + 1u)) {
                return false;
            }
            continue;
        }

        const ob_field_t *field = NULL;
        uint16_t field_idx = 0;
        if (fnum <= (uint64_t)desc->field_count && desc->fields[fnum - 1u].tag == (uint16_t)fnum) {
            field_idx = (uint16_t)(fnum - 1u);
            field = &desc->fields[field_idx];
        } else if (fnum <= UINT16_MAX) {
            field = find_field(desc, (uint16_t)fnum, &field_idx);
        }

        if (field == NULL) {
            if (!ob_skip_value_depth(stream, wt, false, depth)) {
                return false;
            }
            continue;
        }

        if ((field->flags & OB_FLAG_MAP) != 0u) {
            if (wt != OB_WIRE_MAP) {
                if (!ob_skip_value_depth(stream, wt, false, depth)) {
                    return false;
                }
                continue;
            }
            if (!decode_map_field(stream, field, base, depth)) {
                return false;
            }
            if (check_required && field_idx < 256u) {
                seen_bits[field_idx / 8u] |= (uint8_t)(1u << (field_idx % 8u));
            }
            continue;
        }

        if ((field->flags & OB_FLAG_REPEATED) != 0u) {
            if (wt != OB_WIRE_ARRAY) {
                if (!ob_skip_value_depth(stream, wt, false, depth)) {
                    return false;
                }
                continue;
            }
            if (!decode_array_field(stream, field, base, depth)) {
                return false;
            }
            if (check_required && field_idx < 256u) {
                seen_bits[field_idx / 8u] |= (uint8_t)(1u << (field_idx % 8u));
            }
            continue;
        }

        /* Singular / Optional / Required / Oneof */
        if (field->wire_type == OB_WIRE_BOOL_FALSE) {
            if (wt != OB_WIRE_BOOL_FALSE && wt != OB_WIRE_BOOL_TRUE) {
                if (!ob_skip_value_depth(stream, wt, false, depth)) {
                    return false;
                }
                continue;
            }
            bool bval = (wt == OB_WIRE_BOOL_TRUE);
            if ((field->flags & OB_FLAG_ONEOF) != 0u) {
                uint16_t tag16 = field->tag;
                memcpy(base + field->size_offset, &tag16, sizeof(tag16));
            } else if ((field->flags & OB_FLAG_OPTIONAL) != 0u) {
                bool has_val = true;
                memcpy(base + field->size_offset, &has_val, sizeof(has_val));
            }
            memcpy(base + field->data_offset, &bval, sizeof(bval));
            if (check_required && field_idx < 256u) {
                seen_bits[field_idx / 8u] |= (uint8_t)(1u << (field_idx % 8u));
            }
            continue;
        }

        if (wt != field->wire_type) {
            if (!ob_skip_value_depth(stream, wt, false, depth)) {
                return false;
            }
            continue;
        }

        uint8_t *dst_ptr = base + field->data_offset;
        if ((field->flags & OB_FLAG_ONEOF) != 0u) {
            uint16_t prev_which = 0;
            memcpy(&prev_which, base + field->size_offset, sizeof(prev_which));
            if (prev_which != field->tag) {
                init_field_value(field, dst_ptr);
            }
            uint16_t tag16 = field->tag;
            memcpy(base + field->size_offset, &tag16, sizeof(tag16));
        } else if ((field->flags & OB_FLAG_OPTIONAL) != 0u) {
            bool prev_has = false;
            memcpy(&prev_has, base + field->size_offset, sizeof(prev_has));
            if (!prev_has && field->wire_type == OB_WIRE_SUBMSG && field->submsg != NULL) {
                ob_msg_init(field->submsg, dst_ptr);
            }
            bool has_val = true;
            memcpy(base + field->size_offset, &has_val, sizeof(has_val));
        }

        if (!decode_payload(stream, field, dst_ptr, depth)) {
            return false;
        }
        if (check_required && field_idx < 256u) {
            seen_bits[field_idx / 8u] |= (uint8_t)(1u << (field_idx % 8u));
        }
    }

    if (check_required) {
        for (uint16_t i = 0; i < desc->field_count && i < 256u; i++) {
            if ((desc->fields[i].flags & OB_FLAG_REQUIRED) != 0u) {
                if ((seen_bits[i / 8u] & (uint8_t)(1u << (i % 8u))) == 0u) {
                    OB_RETURN_ERROR(stream, "missing required field");
                }
            }
        }
    }

    return true;
}

static bool decode_entry(ob_istream_t *stream, const ob_msgdesc_t *desc,
                         void *dst_struct, bool already_zeroed) {
#if OB_ENABLE_FAST_PATH
    if (stream->callback == buf_read_callback) {
        const uint8_t *start = (const uint8_t *)stream->state;
        const uint8_t *p = start;
        const uint8_t *end = (stream->bytes_left == 0u) ? start : (start + stream->bytes_left);
        const char *errmsg = NULL;
        if (!decode_msg_buf(&p, end, desc, dst_struct, 0u, already_zeroed, &errmsg)) {
            stream->errmsg = errmsg;
            return false;
        }
        size_t consumed = (p == start) ? 0u : (size_t)(p - start);
        stream->state = (void *)p;
        stream->bytes_left -= consumed;
        return true;
    }
#else
    (void)already_zeroed;
#endif
    return decode_msg_depth(stream, desc, dst_struct, 0u);
}

bool ob_decode_noinit(ob_istream_t *stream, const ob_msgdesc_t *desc, void *dst_struct) {
    if (stream == NULL || desc == NULL || dst_struct == NULL) {
        if (stream != NULL) {
            stream->errmsg = "null argument";
        }
        return false;
    }
    return decode_entry(stream, desc, dst_struct, false);
}

bool ob_decode(ob_istream_t *stream, const ob_msgdesc_t *desc, void *dst_struct) {
    if (stream == NULL || desc == NULL || dst_struct == NULL) {
        if (stream != NULL) {
            stream->errmsg = "null argument";
        }
        return false;
    }
    ob_msg_init(desc, dst_struct);
    return decode_entry(stream, desc, dst_struct, desc->init_defaults == NULL);
}
