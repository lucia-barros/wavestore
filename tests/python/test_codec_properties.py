"""Property-based tests of the block codec (Hypothesis drives the C functions)."""

from __future__ import annotations

import numpy as np
import pytest
from hypothesis import given, settings
from hypothesis import strategies as st

import wavestore

INT32 = st.integers(min_value=-(2**31), max_value=2**31 - 1)
PAYLOAD_CAP = 8144


@settings(max_examples=500, deadline=None)
@given(st.lists(INT32, max_size=2000))
def test_round_trip_any_int32_sequence(values):
    x = np.array(values, dtype=np.int32)
    count, payload = wavestore.codec_encode(x, cap=10 * len(values) + 10)
    assert count == len(values)
    assert np.array_equal(wavestore.codec_decode(payload, count), x)


@settings(max_examples=300, deadline=None)
@given(st.integers(-(2**31), 2**31 - 1), st.lists(st.integers(-64, 63), max_size=5000))
def test_small_differences_cost_one_byte(first, deltas):
    x = np.clip(first + np.cumsum([0] + deltas), -(2**31), 2**31 - 1).astype(np.int32)
    if np.any(np.abs(np.diff(x.astype(np.int64))) > 63):  # clipping created a big step
        return
    count, payload = wavestore.codec_encode(x, cap=10 * x.size)
    assert count == x.size
    first_bytes = len(wavestore.codec_encode(x[:1], cap=10)[1])
    assert len(payload) == first_bytes + (x.size - 1)


@settings(max_examples=300, deadline=None)
@given(st.lists(INT32, min_size=1, max_size=3000), st.integers(1, PAYLOAD_CAP))
def test_greedy_prefix_is_maximal_and_within_capacity(values, cap):
    x = np.array(values, dtype=np.int32)
    count, payload = wavestore.codec_encode(x, cap=cap)
    assert len(payload) <= cap
    if count < x.size:
        # One more sample would not have fitted.
        _, bigger = wavestore.codec_encode(x[: count + 1], cap=10 * (count + 1))
        assert len(bigger) > cap
    if count:
        assert np.array_equal(wavestore.codec_decode(payload, count), x[:count])


@settings(max_examples=300, deadline=None)
@given(st.binary(max_size=64), st.integers(0, 40))
def test_decoder_never_crashes_on_garbage(blob, count):
    try:
        out = wavestore.codec_decode(blob, count)
    except wavestore.WaveStoreError as e:
        assert e.status == -4  # WS_ERR_CORRUPT, never a crash
    else:
        # If garbage happens to decode, re-encoding must reproduce it exactly.
        n, again = wavestore.codec_encode(out, cap=len(blob) + 10)
        assert n == count and again == blob


def test_known_payload():
    count, payload = wavestore.codec_encode(np.array([1024, 1025, 1023], dtype=np.int32), cap=16)
    assert count == 3
    assert payload == bytes([0x80, 0x10, 0x02, 0x03])  # zigzag(1024)=2048, +1 -> 2, -2 -> 3
    with pytest.raises(wavestore.WaveStoreError):
        wavestore.codec_decode(payload[:-1], 3)
