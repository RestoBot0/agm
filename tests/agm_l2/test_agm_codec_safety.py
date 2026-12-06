import ctypes
import sys
import unittest
from pathlib import Path

import numpy as np

_REPO_ROOT = str(Path(__file__).resolve().parents[2])
if _REPO_ROOT not in sys.path:
    sys.path.insert(0, _REPO_ROOT)
from agm.v2 import agm_l as agm_codec  # noqa: E402


class AgmCodecSafetyTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.lib = ctypes.CDLL(str(agm_codec._LIB_PATH))
        cls.lib.agm_encode_lossless.argtypes = [
            ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int,
            ctypes.c_void_p, ctypes.c_size_t,
        ]
        cls.lib.agm_encode_lossless.restype = ctypes.c_size_t
        cls.lib.agm_encode_lossless_prior.argtypes = [
            ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int,
            ctypes.c_void_p, ctypes.c_size_t, ctypes.c_uint8,
        ]
        cls.lib.agm_encode_lossless_prior.restype = ctypes.c_size_t
        cls.lib.agm_encode_lossy.argtypes = [
            ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int,
            ctypes.c_int, ctypes.c_void_p, ctypes.c_size_t,
        ]
        cls.lib.agm_encode_lossy.restype = ctypes.c_size_t
        cls.lib.agm_decode_lossless.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p]
        cls.lib.agm_decode_lossless.restype = ctypes.c_int
        cls.lib.agm_decode.argtypes = [
            ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p,
            ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
        ]
        cls.lib.agm_decode.restype = ctypes.c_int

    def check_small_output_buffer(self, lossy):
        pixels = np.random.default_rng(121).integers(0, 256, (8, 9, 3), dtype=np.uint8)
        cap = 15 if lossy else 13
        guarded = np.full(cap + 16, 0xA5, dtype=np.uint8)
        args = [
            pixels.ctypes.data_as(ctypes.c_void_p), pixels.shape[1], pixels.shape[0], 3,
        ]
        if lossy:
            n = self.lib.agm_encode_lossy(*args, 75, guarded.ctypes.data_as(ctypes.c_void_p), cap)
        else:
            n = self.lib.agm_encode_lossless(*args, guarded.ctypes.data_as(ctypes.c_void_p), cap)
        self.assertEqual(n, 0, "undersized output buffer must fail cleanly")
        np.testing.assert_array_equal(guarded[cap:], np.full(16, 0xA5, dtype=np.uint8))

    def test_range_coder_output_capacity_is_bounded(self):
        self.check_small_output_buffer(lossy=False)
        self.check_small_output_buffer(lossy=True)

    def test_lossless_decoder_rejects_unsupported_channel_count(self):
        malformed = bytearray(b"AGML\x00\x01\x00\x01\x04\x00\x00\x00\x00")
        output = np.zeros(3, dtype=np.uint8)
        status = self.lib.agm_decode_lossless(
            ctypes.c_char_p(bytes(malformed)), len(malformed),
            output.ctypes.data_as(ctypes.c_void_p),
        )
        self.assertEqual(status, -1)

    def test_agms_priors_roundtrip_and_agml_compatibility(self):
        image = np.random.default_rng(909).integers(0, 256, (19, 23, 3), dtype=np.uint8)
        out = np.empty(image.size * 2 + 128, dtype=np.uint8)
        decoded = np.empty_like(image)
        for prior_id in range(10):
            size = self.lib.agm_encode_lossless_prior(
                image.ctypes.data_as(ctypes.c_void_p), 23, 19, 3,
                out.ctypes.data_as(ctypes.c_void_p), out.size, prior_id,
            )
            self.assertGreater(size, 14)
            stream = out[:size].copy()
            self.assertEqual(stream[:4].tobytes(), b"AGMS")
            self.assertEqual(int(stream[9]), prior_id)
            status = self.lib.agm_decode_lossless(
                stream.ctypes.data_as(ctypes.c_void_p), size,
                decoded.ctypes.data_as(ctypes.c_void_p),
            )
            self.assertEqual(status, 0)
            np.testing.assert_array_equal(decoded, image)
            width, height, channels = ctypes.c_int(), ctypes.c_int(), ctypes.c_int()
            status = self.lib.agm_decode(
                stream.ctypes.data_as(ctypes.c_void_p), size,
                decoded.ctypes.data_as(ctypes.c_void_p),
                ctypes.byref(width), ctypes.byref(height), ctypes.byref(channels),
            )
            self.assertEqual(status, 0)
            self.assertEqual((width.value, height.value, channels.value), (23, 19, 3))
            np.testing.assert_array_equal(decoded, image)

        size = self.lib.agm_encode_lossless(
            image.ctypes.data_as(ctypes.c_void_p), 23, 19, 3,
            out.ctypes.data_as(ctypes.c_void_p), out.size,
        )
        stream = out[:size].copy()
        self.assertEqual(stream[:4].tobytes(), b"AGML")
        status = self.lib.agm_decode_lossless(
            stream.ctypes.data_as(ctypes.c_void_p), size,
            decoded.ctypes.data_as(ctypes.c_void_p),
        )
        self.assertEqual(status, 0)
        np.testing.assert_array_equal(decoded, image)

    def test_agms_rejects_invalid_prior_id(self):
        image = np.zeros((1, 1), dtype=np.uint8)
        out = np.empty(128, dtype=np.uint8)
        size = self.lib.agm_encode_lossless_prior(
            image.ctypes.data_as(ctypes.c_void_p), 1, 1, 1,
            out.ctypes.data_as(ctypes.c_void_p), out.size, 11,
        )
        self.assertEqual(size, 0)
        malformed = bytearray(b"AGMS\x00\x01\x00\x01\x01\x0b\x00\x00\x00\x00")
        decoded = np.zeros(1, dtype=np.uint8)
        status = self.lib.agm_decode_lossless(
            ctypes.c_char_p(bytes(malformed)), len(malformed),
            decoded.ctypes.data_as(ctypes.c_void_p),
        )
        self.assertEqual(status, -1)

    def test_agms_wavefront_rgb_roundtrip_and_stream_lengths(self):
        image = np.random.default_rng(611).integers(0, 256, (37, 43, 3), dtype=np.uint8)
        out = np.empty(image.size * 2 + 256, dtype=np.uint8)
        decoded = np.empty_like(image)
        size = self.lib.agm_encode_lossless_prior(
            image.ctypes.data_as(ctypes.c_void_p), 43, 37, 3,
            out.ctypes.data_as(ctypes.c_void_p), out.size, 10,
        )
        self.assertGreater(size, 30)
        stream = out[:size].copy()
        self.assertEqual(stream[:4].tobytes(), b"AGMS")
        self.assertEqual(int(stream[9]), 10)
        len_g = int.from_bytes(stream[10:14].tobytes(), "big")
        len_r = int.from_bytes(stream[14:18].tobytes(), "big")
        self.assertGreaterEqual(len_g, 4)
        self.assertGreaterEqual(len_r, 4)
        self.assertGreaterEqual(size - 18 - len_g - len_r, 4)
        status = self.lib.agm_decode_lossless(
            stream.ctypes.data_as(ctypes.c_void_p), size,
            decoded.ctypes.data_as(ctypes.c_void_p),
        )
        self.assertEqual(status, 0)
        np.testing.assert_array_equal(decoded, image)
        malformed = bytearray(stream.tobytes())
        malformed[10:14] = (len(malformed) + 1).to_bytes(4, "big")
        self.assertEqual(self.lib.agm_decode_lossless(
            ctypes.c_char_p(bytes(malformed)), len(malformed),
            decoded.ctypes.data_as(ctypes.c_void_p),
        ), -1)
        self.assertEqual(self.lib.agm_encode_lossless_prior(
            image.ctypes.data_as(ctypes.c_void_p), 43, 37, 1,
            out.ctypes.data_as(ctypes.c_void_p), out.size, 10,
        ), 0)

    def test_agms_flat_run_fast_path_roundtrip(self):
        image = np.full((48, 53, 3), (72, 101, 133), dtype=np.uint8)
        image[19:23, 24:29] = (0, 255, 17)
        out = np.empty(image.size * 2 + 128, dtype=np.uint8)
        decoded = np.empty_like(image)
        size = self.lib.agm_encode_lossless_prior(
            image.ctypes.data_as(ctypes.c_void_p), 53, 48, 3,
            out.ctypes.data_as(ctypes.c_void_p), out.size, 9,
        )
        self.assertGreater(size, 14)
        stream = out[:size].copy()
        status = self.lib.agm_decode_lossless(
            stream.ctypes.data_as(ctypes.c_void_p), size,
            decoded.ctypes.data_as(ctypes.c_void_p),
        )
        self.assertEqual(status, 0)
        np.testing.assert_array_equal(decoded, image)


if __name__ == "__main__":
    unittest.main()
