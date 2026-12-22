"""Cross-version compatibility, P2 selection contracts, and RGBA handling."""

import numpy as np
import pytest

MAIN_Q = (1, 30, 60, 75, 85, 89, 90, 99)


def _mse(a: np.ndarray, b: np.ndarray) -> float:
    d = a.astype(np.float64) - b.astype(np.float64)
    return float(np.mean(d * d))


def _step_image(h: int = 256, w: int = 256, horizontal: bool = False) -> np.ndarray:
    """Flat-plateau axis edge matching benchmarks' syn_vstep/syn_hstep (P2 mode 8/9)."""
    img = np.empty((h, w, 3), dtype=np.uint8)
    img[...] = (30, 40, 50)
    if horizontal:
        img[h // 2:, :, :] = (210, 200, 190)
    else:
        img[:, w // 2:, :] = (210, 200, 190)
    return img


def test_v1_lossless_cross_decodes_in_v1_and_p2(v1, p2):
    rng = np.random.default_rng(11)
    for shape in ((31, 47), (31, 47, 3)):
        img = rng.integers(0, 256, size=shape, dtype=np.uint8)
        stream = v1.encode(img, quality=100)
        assert stream[:4] == b"AGML"
        assert np.array_equal(v1.decode(stream), img)
        assert np.array_equal(p2.decode(stream), img)


def test_standalone_pv1_matches_unified_v1_byte_for_byte(v1, pv1, p2):
    rng = np.random.default_rng(12)
    for shape in ((40, 56), (48, 64, 3)):
        img = rng.integers(0, 256, size=shape, dtype=np.uint8)
        for q in MAIN_Q:
            s_unified = v1.encode(img, quality=q)
            s_standalone = pv1.encode(img, quality=q)
            assert s_unified == s_standalone
            dec = pv1.decode(s_standalone)
            assert np.array_equal(dec, v1.decode(s_unified))
            assert np.array_equal(dec, p2.decode(s_unified))


def test_p2_passthrough_matches_v1_on_natural_and_noise(v1, p2):
    rng = np.random.default_rng(13)
    yy, xx = np.mgrid[0:96, 0:128]
    natural = np.stack([
        (128 + 90 * np.sin(xx / 11.0) * np.cos(yy / 13.0)),
        (100 + 70 * np.sin((xx + yy) / 17.0)),
        (90 + 0.5 * xx),
    ], axis=-1).clip(0, 255).astype(np.uint8)
    noise = rng.integers(0, 256, size=(80, 96, 3), dtype=np.uint8)
    for img in (natural, noise):
        for q in (30, 50, 75, 85, 95):
            s_v1 = v1.encode(img, quality=q)
            s_p2 = p2.encode(img, quality=q)
            assert s_p2 == s_v1
            assert np.array_equal(p2.decode(s_p2), v1.decode(s_v1))


@pytest.mark.parametrize("horizontal", [False, True])
def test_p2_edge_refinement_size_and_mse_contract(v1, p2, horizontal):
    img = _step_image(horizontal=horizontal)
    emitted = 0
    for q in (65, 75, 85, 90):
        s_v1 = v1.encode(img, quality=q)
        s_p2 = p2.encode(img, quality=q)
        if s_p2[:4] == b"AGP2" and s_p2[4] == 1:
            emitted += 1
            rec_v1 = v1.decode(s_v1)
            rec_p2 = p2.decode(s_p2)
            assert len(s_p2) <= len(s_v1)
            assert _mse(rec_p2, img) < _mse(rec_v1, img)
        else:
            assert s_p2 == s_v1
    assert emitted >= 1, "expected at least one AGP2 v1 edge-refined stream on flat-plateau step edges"


def test_p2_flat_constant_uses_compact_v2_exact(v1, p2):
    for color, shape in (((37, 140, 209), (64, 64, 3)), (123, (64, 64))):
        img = np.full(shape, color, dtype=np.uint8)
        s_v1 = v1.encode(img, quality=75)
        s_p2 = p2.encode(img, quality=75)
        assert s_p2[:4] == b"AGP2" and s_p2[4] == 2
        assert len(s_p2) < len(s_v1)
        assert np.array_equal(p2.decode(s_p2), img)


def test_rgba_policies(v1, p2, l2):
    rng = np.random.default_rng(14)
    rgba = rng.integers(0, 256, size=(48, 64, 4), dtype=np.uint8)
    rgba[:24, :, 3] = 0  # hidden RGB under alpha=0 must survive V2 lossless

    # V1 drops alpha (RGB reconstruction only).
    v1_rec = v1.decode(v1.encode(rgba, quality=100))
    assert v1_rec.shape == (48, 64, 3)
    assert np.array_equal(v1_rec, rgba[:, :, :3])

    # P2 q=1..99 keeps exact alpha via lossless AGML sidecar; RGB is lossy (or passthrough).
    p2_rec = p2.decode(p2.encode(rgba, quality=85))
    assert p2_rec.shape == rgba.shape
    assert np.array_equal(p2_rec[:, :, 3], rgba[:, :, 3])

    # P2 q=100 (AGML) must reject RGBA explicitly rather than dropping alpha.
    with pytest.raises(ValueError, match="RGBA|grayscale/RGB"):
        p2.encode(rgba, quality=100)

    # AGM-L V2 preserves all 4 channels bit-exactly, including hidden RGB under alpha=0.
    for stream in (
        l2.encode(rgba, tile=(32, 32), level=9),
        l2.encode_reftile(rgba, tile=(32, 32), threads=1),
    ):
        assert stream[:4] == b"AGM2"
        assert np.array_equal(l2.decode(stream, threads=1), rgba)


def test_l2_non_multiple_tile_roundtrips(l2):
    rng = np.random.default_rng(15)
    for shape in ((191, 300), (173, 257, 3), (101, 133, 4)):
        img = rng.integers(0, 256, size=shape, dtype=np.uint8)
        for tile in ((64, 64), (512, 512)):
            for stream in (
                l2.encode(img, tile=tile, level=6, threads=1),
                l2.encode_reftile(img, tile=tile, threads=1),
            ):
                assert np.array_equal(l2.decode(stream, threads=1), img)
