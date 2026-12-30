#include "ob_varint.h"
#include "ob_varint_inline.h"
#include "ob_encode.h"
#include "ob_decode.h"

uint64_t ob_zigzag_encode(int64_t n) {
    return ob_zigzag_encode_inline(n);
}

int64_t ob_zigzag_decode(uint64_t u) {
    return ob_zigzag_decode_inline(u);
}

size_t ob_varint_size(uint64_t v) {
    return ob_varint_size_inline(v);
}

bool ob_varint_encode(ob_ostream_t *stream, uint64_t v) {
    uint8_t buf[9];
    size_t len;

    if (stream->callback == NULL) {
        return ob_write(stream, NULL, ob_varint_size_inline(v));
    }

    uint8_t *end = ob_varint_encode_buf_unchecked(buf, v);
    len = (size_t)(end - buf);
    return ob_write(stream, buf, len);
}

bool ob_varint_decode(ob_istream_t *stream, uint64_t *out) {
    uint8_t b0 = 0;
    if (!ob_read(stream, &b0, 1u)) {
        return false;
    }

    if ((b0 & 1u) != 0u) {
        *out = (uint64_t)(b0 >> 1);
        return true;
    }
    if ((b0 & 2u) != 0u) {
        uint8_t b1 = 0;
        if (!ob_read(stream, &b1, 1u)) {
            return false;
        }
        uint16_t u = (uint16_t)((uint16_t)b0 | ((uint16_t)b1 << 8));
        *out = (uint64_t)(u >> 2);
        return true;
    }
    if ((b0 & 4u) != 0u) {
        uint8_t rest[3];
        if (!ob_read(stream, rest, 3u)) {
            return false;
        }
        uint32_t u = (uint32_t)b0
                   | ((uint32_t)rest[0] << 8)
                   | ((uint32_t)rest[1] << 16)
                   | ((uint32_t)rest[2] << 24);
        *out = (uint64_t)(u >> 3);
        return true;
    }
    if (b0 == 0x00u) {
        uint8_t rest[8];
        if (!ob_read(stream, rest, 8u)) {
            return false;
        }
        *out = ob_load_le64(rest);
        return true;
    }

    OB_RETURN_ERROR(stream, "reserved varint prefix");
}

bool ob_valid_utf8(const uint8_t *buf, size_t len) {
    size_t i = 0;
    while (i < len) {
        /* Fast 8-byte SWAR skip over ASCII runs. */
        while (i + 8u <= len) {
            uint64_t w;
            memcpy(&w, buf + i, sizeof(w));
            if ((w & 0x8080808080808080ULL) != 0u) {
                break;
            }
            i += 8u;
        }
        if (i >= len) {
            break;
        }
        uint8_t c = buf[i];
        if (c < 0x80u) {
            i += 1u;
        } else if ((c & 0xE0u) == 0xC0u) {
            /* 2-byte sequence: reject overlong (c < 0xC2) */
            if (c < 0xC2u || i + 1u >= len) {
                return false;
            }
            if ((buf[i + 1u] & 0xC0u) != 0x80u) {
                return false;
            }
            i += 2u;
        } else if ((c & 0xF0u) == 0xE0u) {
            /* 3-byte sequence: reject overlong and UTF-16 surrogates (U+D800..U+DFFF) */
            if (i + 2u >= len) {
                return false;
            }
            uint8_t c1 = buf[i + 1u];
            uint8_t c2 = buf[i + 2u];
            if ((c1 & 0xC0u) != 0x80u || (c2 & 0xC0u) != 0x80u) {
                return false;
            }
            if (c == 0xE0u && c1 < 0xA0u) {
                return false;
            }
            if (c == 0xEDu && c1 >= 0xA0u) {
                return false;
            }
            i += 3u;
        } else if ((c & 0xF8u) == 0xF0u) {
            /* 4-byte sequence: reject overlong and > U+10FFFF */
            if (c > 0xF4u || i + 3u >= len) {
                return false;
            }
            uint8_t c1 = buf[i + 1u];
            uint8_t c2 = buf[i + 2u];
            uint8_t c3 = buf[i + 3u];
            if ((c1 & 0xC0u) != 0x80u || (c2 & 0xC0u) != 0x80u || (c3 & 0xC0u) != 0x80u) {
                return false;
            }
            if (c == 0xF0u && c1 < 0x90u) {
                return false;
            }
            if (c == 0xF4u && c1 >= 0x90u) {
                return false;
            }
            i += 4u;
        } else {
            return false;
        }
    }
    return true;
}
