/*
 * codec.h - lossless block encoding for integer waveforms.
 *
 * A block x0, x1, ..., x(n-1) is stored as x0 followed by the differences
 * d_i = x_i - x_(i-1). Each value is mapped with zigzag (so that small
 * negative numbers become small unsigned numbers) and written as an unsigned
 * LEB128 varint (7 data bits per byte). See docs/design.md, section 4.
 *
 * These functions are exported by the shared library so that the Python
 * property tests can exercise them directly.
 */
#ifndef WAVESTORE_CODEC_H
#define WAVESTORE_CODEC_H

#include <stddef.h>
#include <stdint.h>

#include "wavestore/status.h"

/* A zigzag-mapped 64-bit value needs at most ceil(64 / 7) = 10 varint bytes. */
#define WS_VARINT_MAX_BYTES 10

/* Zigzag: 0 -> 0, -1 -> 1, 1 -> 2, -2 -> 3, 2 -> 4, ... Total and bijective. */
uint64_t ws_zigzag_encode(int64_t v);
int64_t ws_zigzag_decode(uint64_t z);

/* Number of bytes ws_varint_write would use for v (1..10). */
size_t ws_varint_size(uint64_t v);

/*
 * Writes v as an unsigned LEB128 varint into out, which must have room for
 * ws_varint_size(v) bytes. Returns the number of bytes written.
 */
size_t ws_varint_write(uint64_t v, uint8_t *out);

/*
 * Reads one varint from in[0..len). On success stores the value in *v, the
 * number of bytes consumed in *used and returns WS_OK. Returns WS_ERR_CORRUPT
 * if the input ends mid-value, the value is longer than 10 bytes or does not
 * fit in 64 bits, or the encoding is not canonical (overlong).
 */
ws_status ws_varint_read(const uint8_t *in, size_t len, uint64_t *v, size_t *used);

/*
 * Encodes a prefix of samples[0..n) into out[0..cap).
 *
 * The encoder is greedy: it adds samples while the encoded bytes still fit in
 * cap and stops at the first sample that would not fit. Returns the number of
 * samples encoded (0 if n == 0 or the first sample does not fit) and stores
 * the payload length in *out_len. Never writes past out + cap.
 */
size_t ws_codec_encode(const int32_t *samples, size_t n, uint8_t *out, size_t cap, size_t *out_len);

/*
 * Decodes exactly `count` samples from in[0..len) into out[0..count).
 *
 * Returns WS_OK only if the payload decodes to exactly `count` values, uses
 * every byte of the payload and every reconstructed sample fits in int32_t.
 * Otherwise returns WS_ERR_CORRUPT and the contents of out are unspecified.
 */
ws_status ws_codec_decode(const uint8_t *in, size_t len, size_t count, int32_t *out);

#endif /* WAVESTORE_CODEC_H */
