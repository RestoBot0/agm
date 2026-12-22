import sys
import unittest
from pathlib import Path

import numpy as np

_REPO_ROOT = str(Path(__file__).resolve().parents[2])
if _REPO_ROOT not in sys.path:
    sys.path.insert(0, _REPO_ROOT)
from agm.v2 import agm_l as agm_codec  # noqa: E402
import ctypes


def encode_v1_lossless(image):
    """Use the bundled legacy core entry point for a size comparison test."""
    arr = np.ascontiguousarray(image, dtype=np.uint8)
    if arr.ndim == 2:
        h, w = arr.shape
        channels = 1
    else:
        h, w, channels = arr.shape
    lib = ctypes.CDLL(str(agm_codec._LIB_PATH))
    fn = lib.agm_encode_lossless
    fn.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int,
                   ctypes.c_void_p, ctypes.c_size_t]
    fn.restype = ctypes.c_size_t
    capacity = arr.nbytes * 2 + 65536
    out = np.empty(capacity, dtype=np.uint8)
    size = fn(arr.ctypes.data_as(ctypes.c_void_p), w, h, channels,
              out.ctypes.data_as(ctypes.c_void_p), capacity)
    if not size:
        raise RuntimeError("legacy lossless reference encode failed")
    return out[:size].tobytes()


def crc32c(data: bytes) -> int:
    crc = 0xFFFFFFFF
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ (0x82F63B78 if crc & 1 else 0)
    return crc ^ 0xFFFFFFFF


class AgmL2Tests(unittest.TestCase):
    def check_roundtrip(self, image, tile=(7, 5)):
        stream_1 = agm_codec.encode(image, tile=tile, level=1, threads=1)
        stream_4 = agm_codec.encode(image, tile=tile, level=1, threads=4)
        self.assertEqual(stream_1, stream_4, "thread count changed canonical file bytes")
        self.assertEqual(stream_1[:4], b"AGM2")
        decoded = agm_codec.decode(stream_1, threads=3)
        np.testing.assert_array_equal(decoded, image)
        info = agm_codec.get_info(stream_1)
        self.assertEqual(info["width"], image.shape[1])
        self.assertEqual(info["height"], image.shape[0])
        self.assertEqual(info["channels"], 1 if image.ndim == 2 else image.shape[2])
        self.assertEqual(info["file_size"], len(stream_1))
        return stream_1

    def test_gray_rgb_rgba_and_irregular_edges(self):
        rng = np.random.default_rng(42)
        for image in (
            rng.integers(0, 256, (1, 1), dtype=np.uint8),
            rng.integers(0, 256, (19, 31), dtype=np.uint8),
            rng.integers(0, 256, (23, 17, 3), dtype=np.uint8),
            rng.integers(0, 256, (21, 29, 4), dtype=np.uint8),
        ):
            with self.subTest(shape=image.shape):
                self.check_roundtrip(image)

    def test_hidden_rgb_under_transparent_alpha_is_preserved(self):
        image = np.zeros((13, 17, 4), dtype=np.uint8)
        image[..., :3] = np.random.default_rng(7).integers(0, 256, (13, 17, 3), dtype=np.uint8)
        image[..., 3] = 0
        np.testing.assert_array_equal(agm_codec.decode(agm_codec.encode(image)), image)
        ref = agm_codec.encode_reftile(image, tile=(8, 7), threads=3)
        np.testing.assert_array_equal(agm_codec.decode(ref, threads=2), image)

    def test_reftile_gray_rgb_rgba_roundtrips_and_file_size(self):
        rng = np.random.default_rng(9182)
        y, x = np.indices((13, 21))
        rgb = np.stack(((x * 8 + 30) % 256, (y * 11 + 70) % 256,
                        ((x + y) * 5) % 256), axis=2).astype(np.uint8)
        images = [
            np.full((17, 19), 83, dtype=np.uint8),
            rgb,
            np.dstack((np.full((15, 18), 20, dtype=np.uint8),
                       np.full((15, 18), 40, dtype=np.uint8),
                       np.full((15, 18), 60, dtype=np.uint8),
                       np.zeros((15, 18), dtype=np.uint8))),
            rng.integers(0, 256, (11, 14, 4), dtype=np.uint8),
        ]
        for image in images:
            with self.subTest(shape=image.shape):
                stream1 = agm_codec.encode_reftile(image, tile=(7, 6), threads=1)
                stream4 = agm_codec.encode_reftile(image, tile=(7, 6), threads=4)
                self.assertEqual(stream1, stream4)
                self.assertEqual(stream1[5], 3)
                np.testing.assert_array_equal(agm_codec.decode(stream1, threads=3), image)
                self.assertEqual(agm_codec.get_info(stream1)["file_size"], len(stream1))

    def test_reftile_ex_collapses_low_entropy_input_to_one_tile(self):
        y, x = np.indices((256, 512))
        image = np.stack(((x * 3 + y) % 256, (y * 5 + x) % 256,
                          (x + y * 7) % 256), axis=2).astype(np.uint8)
        adaptive = agm_codec.encode_reftile_ex(image, tile=(256, 256), threads=4)
        fullframe = agm_codec.encode_reftile(image, tile=(512, 256), threads=4)
        regular = agm_codec.encode_reftile(image, tile=(256, 256), threads=4)
        self.assertEqual(agm_codec.get_info(adaptive)["tile_count"], 1)
        self.assertEqual(adaptive, fullframe)
        self.assertEqual(adaptive, regular)
        np.testing.assert_array_equal(agm_codec.decode(adaptive, threads=4), image)

    def test_reftile_ex_skips_expensive_coding_for_random_noise(self):
        image = np.random.default_rng(2026).integers(0, 256, (256, 256, 3), dtype=np.uint8)
        stream = agm_codec.encode_reftile_ex(image, tile=(256, 256), threads=4)
        entry = 68
        off = int.from_bytes(stream[entry:entry+8], "big")
        self.assertEqual(stream[entry+20], 3, "high-entropy tile should use raw pixels")
        self.assertEqual(len(stream) - off, image.nbytes)
        np.testing.assert_array_equal(agm_codec.decode(stream, threads=4), image)

    def test_reftile_ex_uses_prior10_wavefront_on_large_multitiles(self):
        y, x = np.indices((256, 512))
        base = np.stack(((x * 7 + y * 3) % 256,
                         (y * 9 + x * 2) % 256,
                         ((x + y) * 5) % 256), axis=2).astype(np.int16)
        noise = np.random.default_rng(42).integers(-8, 9, base.shape)
        image = np.clip(base + noise, 0, 255).astype(np.uint8)
        regular = agm_codec.encode_reftile(image, tile=(256, 256), threads=4)
        experimental = agm_codec.encode_reftile_ex(image, tile=(256, 256), threads=4)
        self.assertEqual(experimental, regular)
        self.assertEqual(agm_codec.get_info(experimental)["tile_count"], 2)
        for tile_id in range(2):
            entry = 68 + tile_id * 24
            off = int.from_bytes(experimental[entry:entry+8], "big")
            self.assertEqual(experimental[off:off+4], b"AGMS")
            self.assertEqual(experimental[off+9], 10)
        np.testing.assert_array_equal(agm_codec.decode(experimental, threads=4), image)

    def test_single_tile_rgb_uses_wavefront_and_preserves_older_minor_decode(self):
        rng = np.random.default_rng(431)
        y, x = np.indices((257, 257))
        image = np.stack(((x * 7 + y * 3) % 256,
                          (y * 9 + x * 2) % 256,
                          ((x + y) * 5) % 256), axis=2).astype(np.uint8)
        image ^= rng.integers(0, 4, image.shape, dtype=np.uint8)
        stream = bytearray(agm_codec.encode_reftile(image, tile=(257, 257), threads=4))
        serial_setting = agm_codec.encode_reftile(image, tile=(257, 257), threads=1)
        two_threads = agm_codec.encode_reftile(image, tile=(257, 257), threads=2)
        self.assertEqual(stream, serial_setting)
        self.assertEqual(stream, two_threads)
        self.assertEqual(stream[5], 3)
        off = int.from_bytes(stream[68:76], "big")
        self.assertEqual(stream[off:off+4], b"AGMS")
        self.assertEqual(stream[off+9], 10)
        np.testing.assert_array_equal(agm_codec.decode(stream, threads=4), image)

        old_minor = bytearray(stream)
        old_minor[5] = 2
        old_minor[60:64] = bytes(4)
        old_minor[60:64] = crc32c(old_minor[:68]).to_bytes(4, "big")
        with self.assertRaises(ValueError):
            agm_codec.decode(old_minor)

        # A 2.2-compatible multi-tile prior-8 stream remains decodable.
        yy, xx = np.indices((257, 257))
        base = np.stack(((xx * 7 + yy * 3) % 256,
                         (yy * 9 + xx * 2) % 256,
                         ((xx + yy) * 5) % 256), axis=2).astype(np.int16)
        prior8_image = np.clip(base + np.random.default_rng(42).integers(-8, 9, base.shape),
                               0, 255).astype(np.uint8)
        prior8 = bytearray(agm_codec.encode_reftile(prior8_image, tile=(64, 257), threads=2))
        self.assertGreater(agm_codec.get_info(prior8)["tile_count"], 1)
        prior8[5] = 2
        prior8[60:64] = bytes(4)
        prior8[60:64] = crc32c(prior8[:68]).to_bytes(4, "big")
        np.testing.assert_array_equal(agm_codec.decode(prior8), prior8_image)

    def test_single_tile_rgba_wavefront_preserves_hidden_rgb(self):
        y, x = np.indices((257, 257))
        image = np.empty((257, 257, 4), dtype=np.uint8)
        image[..., 0] = (x * 3 + y) % 256
        image[..., 1] = (y * 5 + x * 2) % 256
        image[..., 2] = (x + y * 7) % 256
        image[..., 3] = np.where((x + y) % 4 == 0, 0, ((x + y) % 4) * 85)
        stream = agm_codec.encode_reftile(image, tile=(257, 257), threads=4)
        self.assertEqual(stream[5], 3)
        off = int.from_bytes(stream[68:76], "big")
        self.assertEqual(stream[88], 2)
        rgb_len = int.from_bytes(stream[off:off+4], "big")
        self.assertGreaterEqual(rgb_len, 30)
        self.assertEqual(stream[off+4:off+8], b"AGMS")
        self.assertEqual(stream[off+13], 10)
        np.testing.assert_array_equal(agm_codec.decode(stream, threads=4), image)

    def test_reftile_selects_agml_raw_or_solid_tile_mode(self):
        flat = np.full((16, 16), 91, dtype=np.uint8)
        stream = agm_codec.encode_reftile(flat, tile=(16, 16))
        self.assertEqual(stream[68 + 20], 4)  # repeated-sample payload
        np.testing.assert_array_equal(agm_codec.decode(stream), flat)
        tiny = np.full((1, 1), 91, dtype=np.uint8)
        stream = agm_codec.encode_reftile(tiny, tile=(1, 1))
        self.assertEqual(stream[68 + 20], 3)  # raw pixels for a one-sample tile
        noise = np.random.default_rng(123).integers(0, 256, (16, 16), dtype=np.uint8)
        stream = agm_codec.encode_reftile(noise, tile=(16, 16))
        self.assertEqual(stream[68 + 20], 3)  # raw interleaved pixels
        np.testing.assert_array_equal(agm_codec.decode(stream), noise)

    def test_reftile_solid_rgba_preserves_transparent_rgb(self):
        image = np.zeros((64, 96, 4), dtype=np.uint8)
        image[..., :3] = (13, 47, 211)
        stream = agm_codec.encode_reftile(image, tile=(96, 64), threads=4)
        self.assertEqual(stream[68 + 20], 4)
        self.assertEqual(len(stream), 68 + 24 + 4)
        np.testing.assert_array_equal(agm_codec.decode(stream), image)

    def test_solid_reftile_beats_v1_size_on_flat_rgb(self):
        image = np.full((512, 512, 3), (23, 89, 144), dtype=np.uint8)
        v1 = encode_v1_lossless(image)
        stream = agm_codec.encode_reftile(image, tile=(512, 512), threads=4)
        self.assertLess(len(stream), len(v1))
        np.testing.assert_array_equal(agm_codec.decode(stream), image)

    def test_flat_and_gradient_images(self):
        flat = np.full((32, 32, 3), 128, dtype=np.uint8)
        y, x = np.indices((25, 37))
        gradient = np.stack(((x * 7) % 256, (y * 9) % 256, ((x + y) * 5) % 256), axis=2).astype(np.uint8)
        self.check_roundtrip(flat, (16, 16))
        self.check_roundtrip(gradient, (16, 16))

    def test_minor_zero_stream_remains_supported(self):
        image = np.random.default_rng(140).integers(0, 256, (9, 11, 3), dtype=np.uint8)
        stream = bytearray(agm_codec.encode(image, tile=(5, 4)))
        self.assertEqual(stream[5], 3)
        stream[5] = 0
        stream[60:64] = bytes(4)
        stream[60:64] = crc32c(stream[:68]).to_bytes(4, "big")
        self.assertEqual(agm_codec.get_info(stream)["version"], "2.0")
        np.testing.assert_array_equal(agm_codec.decode(stream), image)

        old_reftile = bytearray(agm_codec.encode_reftile(image, tile=(5, 4)))
        old_reftile[5] = 1
        old_reftile[60:64] = bytes(4)
        old_reftile[60:64] = crc32c(old_reftile[:68]).to_bytes(4, "big")
        self.assertEqual(agm_codec.get_info(old_reftile)["version"], "2.1")
        np.testing.assert_array_equal(agm_codec.decode(old_reftile), image)

    def test_known_crc32c_and_header_checksums(self):
        self.assertEqual(crc32c(b"123456789"), 0xE3069283)
        image = np.arange(9 * 11 * 4, dtype=np.uint8).reshape(9, 11, 4)
        stream = agm_codec.encode(image, tile=(5, 4), threads=2)
        self.assertEqual(int.from_bytes(stream[56:60], "big"), crc32c(image.tobytes()))
        d_off = int.from_bytes(stream[40:48], "big")
        count = int.from_bytes(stream[36:40], "big")
        d_len = count * 24
        self.assertEqual(int.from_bytes(stream[64:68], "big"), crc32c(stream[d_off:d_off+d_len]))
        h = bytearray(stream[:68]); expected = int.from_bytes(h[60:64], "big"); h[60:64] = b"\0\0\0\0"
        self.assertEqual(expected, crc32c(bytes(h)))

    def test_corruption_truncation_and_wrong_magic_fail(self):
        image = np.random.default_rng(8).integers(0, 256, (20, 25, 3), dtype=np.uint8)
        stream = agm_codec.encode(image, tile=(10, 10))
        with self.assertRaises(ValueError):
            agm_codec.decode(b"AGML" + stream[4:])
        with self.assertRaises(ValueError):
            agm_codec.get_info(stream[:12])
        bad_header = bytearray(stream); bad_header[20] ^= 1
        with self.assertRaises(ValueError):
            agm_codec.get_info(bad_header)
        bad_payload = bytearray(stream)
        payload_offset = int.from_bytes(stream[48:56], "big")
        bad_payload[payload_offset] ^= 0x80
        with self.assertRaises(ValueError):
            agm_codec.decode(bad_payload)
        with self.assertRaises(ValueError):
            agm_codec.decode(stream[:-1])

    def test_no_silent_dtype_or_channel_coercion(self):
        with self.assertRaises(ValueError):
            agm_codec.encode(np.zeros((4, 5), dtype=np.uint16))
        with self.assertRaises(ValueError):
            agm_codec.encode(np.zeros((4, 5, 2), dtype=np.uint8))

    def test_incompressible_tile_uses_valid_raw_fallback(self):
        image = np.random.default_rng(123).integers(0, 256, (32, 32), dtype=np.uint8)
        stream = agm_codec.encode(image, tile=(32, 32), level=1)
        entry = stream[68:92]
        self.assertEqual(entry[20], 0)  # raw residual fallback
        np.testing.assert_array_equal(agm_codec.decode(stream), image)


if __name__ == "__main__":
    unittest.main()
