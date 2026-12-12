#include "codec.h"

uint64_t ws_zigzag_encode(int64_t v) {
    /*
     * Classic form is (v << 1) ^ (v >> 63), but left-shifting a negative
     * signed value is undefined behaviour in C. Working on the unsigned bit
     * pattern gives the same result with fully defined arithmetic:
     * sign = 0 for v >= 0 and all ones for v < 0.
     */
    uint64_t u = (uint64_t)v;
    uint64_t sign = (uint64_t)0 - (u >> 63);
    return (u << 1) ^ sign;
}

int64_t ws_zigzag_decode(uint64_t z) {
    /* z >> 1 is at most 2^63 - 1, so both branches stay inside int64_t. */
    if (z & 1u) {
        return -(int64_t)(z >> 1) - 1;
    }
    return (int64_t)(z >> 1);
}

size_t ws_varint_size(uint64_t v) {
    size_t n = 1;
    while (v >= 0x80u) {
        v >>= 7;
        n++;
    }
    return n;
}

size_t ws_varint_write(uint64_t v, uint8_t *out) {
    size_t n = 0;
    while (v >= 0x80u) {
        out[n++] = (uint8_t)((v & 0x7Fu) | 0x80u); /* low 7 bits, "more follows" */
        v >>= 7;
    }
    out[n++] = (uint8_t)v;
    return n;
}

ws_status ws_varint_read(const uint8_t *in, size_t len, uint64_t *v, size_t *used) {
    uint64_t value = 0;
    for (size_t i = 0; i < len && i < WS_VARINT_MAX_BYTES; i++) {
        uint64_t chunk = in[i] & 0x7Fu;
        unsigned shift = (unsigned)(7 * i);
        /* The 10th byte may only carry the single remaining bit (bit 63). */
        if (i == WS_VARINT_MAX_BYTES - 1 && chunk > 1u) {
            return WS_ERR_CORRUPT;
        }
        value |= chunk << shift;
        if ((in[i] & 0x80u) == 0) {
            /* A zero final byte after the first one is an overlong encoding
             * (e.g. 0x80 0x00 for 0). Only the canonical form is accepted,
             * so every value has exactly one valid encoding. */
            if (i > 0 && in[i] == 0) {
                return WS_ERR_CORRUPT;
            }
            *v = value;
            *used = i + 1;
            return WS_OK;
        }
    }
    return WS_ERR_CORRUPT; /* ran out of input or of the 10-byte budget */
}

size_t ws_codec_encode(const int32_t *samples, size_t n, uint8_t *out, size_t cap,
                       size_t *out_len) {
    size_t pos = 0;
    size_t count = 0;
    int64_t prev = 0;
    while (count < n) {
        /* The first value is stored as is (delta against 0); 64-bit maths
         * means x_i - x_(i-1) cannot overflow for any pair of int32_t. */
        int64_t delta = (int64_t)samples[count] - prev;
        uint64_t z = ws_zigzag_encode(delta);
        size_t need = ws_varint_size(z);
        if (pos + need > cap) {
            break;
        }
        pos += ws_varint_write(z, out + pos);
        prev = samples[count];
        count++;
    }
    *out_len = pos;
    return count;
}

ws_status ws_codec_decode(const uint8_t *in, size_t len, size_t count, int32_t *out) {
    size_t pos = 0;
    int64_t prev = 0;
    for (size_t i = 0; i < count; i++) {
        int64_t delta;
        if (pos < len && in[pos] < 0x80u) {
            /* Fast path: a one-byte varint (|delta| <= 64), which is about 99 %
             * of ECG differences. It is canonical by construction and needs no
             * range check of its own; zigzag-decode it inline. */
            uint32_t z = in[pos++];
            delta = (int64_t)(z >> 1) ^ -(int64_t)(z & 1u);
        } else {
            uint64_t z;
            size_t used;
            if (ws_varint_read(in + pos, len - pos, &z, &used) != WS_OK) {
                return WS_ERR_CORRUPT;
            }
            pos += used;
            delta = ws_zigzag_decode(z);
            /* A valid block never needs a delta outside [-(2^32 - 1), 2^32 - 1];
             * rejecting larger ones also keeps prev + delta from overflowing. */
            if (delta > 0xFFFFFFFFLL || delta < -0xFFFFFFFFLL) {
                return WS_ERR_CORRUPT;
            }
        }
        int64_t value = prev + delta;
        if (value < INT32_MIN || value > INT32_MAX) {
            return WS_ERR_CORRUPT;
        }
        out[i] = (int32_t)value;
        prev = value;
    }
    return pos == len ? WS_OK : WS_ERR_CORRUPT; /* trailing bytes mean corruption */
}
