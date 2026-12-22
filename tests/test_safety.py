"""Decoder and input-validation safety tests for V1, standalone AGM-P V1, AGM-P2, and AGM-L V2."""

import ctypes

import numpy as np
import pytest


@pytest.mark.parametrize("fixture_name", ["v1", "pv1", "l2", "p2"])
def test_rejects_invalid_arrays(request, fixture_name):
    mod = request.getfixturevalue(fixture_name)
    encode = (lambda img: mod.encode(img, quality=85)) if fixture_name != "l2" else mod.encode
    with pytest.raises((ValueError, TypeError)):
        encode(np.zeros((16, 16), dtype=np.float32))
    with pytest.raises((ValueError, TypeError)):
        encode(np.zeros((0, 16), dtype=np.uint8))
    with pytest.raises((ValueError, TypeError)):
        encode(np.zeros((16, 16, 2), dtype=np.uint8))
    with pytest.raises((ValueError, TypeError)):
        encode(np.zeros((16,), dtype=np.uint8))


def test_v1_header_validation(v1, p2, pv1):
    good_l = v1.encode(np.full((8, 8), 7, dtype=np.uint8), quality=100)
    good_p = v1.encode(np.full((8, 8, 3), 7, dtype=np.uint8), quality=75)

    for mod in (v1, p2):
        # Zero width / height
        bad_w = bytearray(good_l)
        bad_w[4:6] = b"\x00\x00"
        with pytest.raises((ValueError, RuntimeError)):
            mod.decode(bytes(bad_w))
        # Invalid channel count
        bad_c = bytearray(good_l)
        bad_c[8] = 4
        with pytest.raises((ValueError, RuntimeError)):
            mod.decode(bytes(bad_c))
        # Invalid lossy quality and chroma flag
        for byte_idx, val in ((9, 0), (9, 100), (10, 2)):
            bad_q = bytearray(good_p)
            bad_q[byte_idx] = val
            with pytest.raises((ValueError, RuntimeError)):
                mod.decode(bytes(bad_q))
        # Header/payload truncation below minimum range-coder prefix
        for cut in (0, 4, 8, 9, 12):
            with pytest.raises((ValueError, RuntimeError)):
                mod.decode(good_l[:cut])
        for cut in (0, 10, 11, 14):
            with pytest.raises((ValueError, RuntimeError)):
                mod.decode(good_p[:cut])

    with pytest.raises((ValueError, RuntimeError)):
        pv1.decode(good_p[:14])
    with pytest.raises((ValueError, RuntimeError)):
        pv1.decode(good_l)  # standalone agm_p accepts AGMP only


@pytest.mark.parametrize("fixture_name,quality", [("v1", 100), ("v1", 75), ("p2", 75), ("l2", None)])
def test_truncated_streams_never_succeed(request, fixture_name, quality):
    mod = request.getfixturevalue(fixture_name)
    rng = np.random.default_rng(21)
    img = rng.integers(0, 256, size=(48, 48, 3), dtype=np.uint8)
    if fixture_name == "l2":
        stream = mod.encode(img, tile=(16, 16), level=6, threads=1)
    elif fixture_name == "v1":
        stream = mod.encode(img, quality=quality)
    else:
        stream = mod.encode(img, quality=quality)

    cuts = sorted({0, 1, 4, 8, len(stream) // 4, len(stream) // 2, len(stream) - 4, len(stream) - 1})
    for cut in cuts:
        if cut >= len(stream):
            continue
        with pytest.raises((ValueError, RuntimeError)):
            if fixture_name == "l2":
                mod.decode(stream[:cut], threads=1)
            else:
                mod.decode(stream[:cut])


def test_l2_crc_detects_payload_corruption(l2):
    rng = np.random.default_rng(22)
    img = rng.integers(0, 256, size=(64, 64, 3), dtype=np.uint8)
    stream = bytearray(l2.encode(img, tile=(32, 32), level=6, threads=1))
    # Flip a bit late in the stream (payload or trailing CRC); decoder must reject.
    stream[-1] ^= 0x01
    with pytest.raises((ValueError, RuntimeError)):
        l2.decode(bytes(stream), threads=1)
    stream2 = bytearray(l2.encode(img, tile=(32, 32), level=6, threads=1))
    stream2[len(stream2) // 2] ^= 0x40
    with pytest.raises((ValueError, RuntimeError)):
        l2.decode(bytes(stream2), threads=1)


def test_p2_agp2_crc_detects_corruption(p2):
    edge = np.empty((256, 256, 3), dtype=np.uint8)
    edge[:, :128] = (30, 40, 50)
    edge[:, 128:] = (210, 200, 190)
    stream = bytearray(p2.encode(edge, quality=75))
    assert stream[:4] == b"AGP2"
    stream[-1] ^= 0x01
    with pytest.raises((ValueError, RuntimeError)):
        p2.decode(bytes(stream))


def test_python_decode_pixel_cap(v1, l2, monkeypatch):
    # Forge an AGML header larger than MAX_DECODE_PIXELS (e.g. 65535 x 65535).
    good = v1.encode(np.zeros((4, 4), dtype=np.uint8), quality=100)
    forged = bytearray(good)
    forged[4:8] = (65535).to_bytes(2, "big") + (65535).to_bytes(2, "big")
    with pytest.raises(ValueError, match="limit|pixels"):
        v1.decode(bytes(forged))

    # AGM-L V2 must enforce MAX_DECODE_PIXELS before allocating (below C's 256 MP ceiling).
    assert l2.MAX_DECODE_PIXELS == 100_000_000
    monkeypatch.setattr(l2, "get_info", lambda raw: {"width": 20000, "height": 6000, "channels": 4})
    with pytest.raises(ValueError, match="limit|pixels"):
        l2.decode(b"AGM2")


def test_c_canary_and_probe_guards(v1, p2):
    img = np.arange(16 * 16 * 3, dtype=np.uint8).reshape(16, 16, 3) % 251
    for mod in (v1, p2):
        lib = mod._lib
        for fn_name, extra in (("agm_encode_lossless", ()), ("agm_encode_lossy", (75,))):
            fn = getattr(lib, fn_name)
            canary = np.full(64, 0xA5, dtype=np.uint8)
            sz = fn(img.ctypes.data, 16, 16, 3, *extra, canary.ctypes.data, 8)
            assert sz == 0
            assert np.all(canary == 0xA5), f"{fn_name} wrote into undersized output buffer"
            # NULL input must fail cleanly
            assert fn(None, 16, 16, 3, *extra, canary.ctypes.data, len(canary)) == 0
            # Invalid channels must fail cleanly
            assert fn(img.ctypes.data, 16, 16, 4, *extra, canary.ctypes.data, len(canary)) == 0

        # agm_decode must validate header before touching out_* integers
        bad = b"AGMX" + b"\x00" * 20
        out = np.full(4096, 0x5A, dtype=np.uint8)
        w = ctypes.c_int(-777)
        h = ctypes.c_int(-777)
        c = ctypes.c_int(-777)
        rc = lib.agm_decode(
            bad, len(bad), out.ctypes.data,
            ctypes.byref(w), ctypes.byref(h), ctypes.byref(c),
        )
        assert rc != 0
        assert (w.value, h.value, c.value) == (-777, -777, -777)
        assert np.all(out == 0x5A)
