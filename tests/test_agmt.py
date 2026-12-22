"""AGM-T V1 general-purpose file compressor tests (all codecs + malformed frames)."""

import struct

import pytest


def _codec_of(agmt, frame: bytes) -> int:
    return agmt._HEADER.unpack_from(frame)[2]


@pytest.mark.parametrize(
    "payload",
    [
        b"",
        b"x",
        b"hello world",
        bytes(range(256)) * 4,
        (b"The quick brown fox jumps over the lazy dog.\n" * 5000),
        ("<root>" + "".join(f'<item id="{i}"><name>row {i}</name></item>' for i in range(4000)) + "</root>").encode(),
    ],
    ids=["empty", "one-byte", "tiny", "seq-1k", "text-225k", "dense-xml-168k"],
)
def test_roundtrip_common_payloads(agmt, payload):
    frame = agmt.encode(payload)
    assert agmt.decode(frame) == payload


def test_cm_codec_roundtrip(agmt):
    # Smooth 2D numeric records exercise AGM-CM's strided context model.
    raw = bytearray()
    for i in range(60000):
        raw.extend(((i >> 8) & 0xFF, i & 0xFF, (i >> 8) & 0xFF, 0, 0x55, 0xAA))
    raw = bytes(raw)
    cm = agmt.encode_cm(raw)
    assert cm is not None
    frame = agmt._HEADER.pack(agmt.MAGIC, agmt.VERSION, agmt.CODEC_CM, len(raw), __import__("binascii").crc32(raw)) + cm
    assert agmt.decode(frame) == raw


def test_bwt_order2_limit_tag_regression(agmt):
    """encode_generic must record lim[2] (not lim[1]=256) so tag-0 order>=2 streams decode."""
    backend = agmt.ppm_backend
    codec = agmt.agmt_codec

    raw = bytes(((i * 131 + (i >> 2) * 17 + (i >> 6) * 7) ^ (i >> 11)) & 0xFF for i in range(30000))
    last, _ = backend.bwt_transform(raw)
    mtf = codec._mtf_rle_encode(last)
    order, lim, _ = agmt._pick_params(mtf)
    part = agmt.encode_generic(raw)
    assert part is not None
    base = agmt._BWT_HEADER.size
    packed_order = agmt._BWT_HEADER.unpack_from(part)[4]
    assert packed_order == order
    assert part[base] == agmt._LIMIT_TAGS[lim]
    assert int.from_bytes(part[base + 1:base + 3], "big") == lim[2]
    assert agmt._decode_bwt_part(part) == raw
    if lim[2] != 256:
        # The order-2 cap field is informational; the tag decides how it is read.
        capped = part[:base + 1] + (256).to_bytes(2, "big") + part[base + 3:]
        assert agmt._decode_bwt_part(capped) == raw


def test_chunked_codec_roundtrip(agmt):
    # > 12 MiB disables whole-file BWT (<=10 MiB) and whole-file CM (<=12 MiB),
    # guaranteeing the balanced chunked container.
    block = bytes(((i * 131 + (i >> 2) * 17 + (i >> 6) * 7) ^ (i >> 11)) & 0xFF for i in range(65536))
    raw = block * 195  # 12,779,520 B
    frame = agmt.encode(raw)
    assert _codec_of(agmt, frame) == agmt.CODEC_CHUNKED
    assert len(frame) < len(raw)
    assert agmt.decode(frame) == raw


def test_xml_candidate_roundtrip(agmt):
    """The XML candidate must build, decode, and survive the frame layer."""
    raw = ("<root>" + "".join(f'<item id="{i}"><name>row {i}</name></item>' for i in range(6000)) + "</root>").encode()
    payload = agmt.agmt_codec.build_candidate(raw)
    assert payload is not None
    assert payload[:4] == b"XML1"
    assert agmt.agmt_codec.decode_candidate(payload) == raw

    crc = __import__("binascii").crc32(raw)
    frame = agmt._HEADER.pack(agmt.MAGIC, agmt.VERSION, agmt.CODEC_XML, len(raw), crc) + payload
    assert agmt.decode(frame) == raw


def _bwt_reference(data: bytes):
    """Pure-Python radix-doubling BWT, used as an oracle for the C transform."""
    n = len(data)
    order = sorted(range(n), key=data.__getitem__)
    classes = [0] * n
    class_id = 0
    for i in range(1, n):
        if data[order[i]] != data[order[i - 1]]:
            class_id += 1
        classes[order[i]] = class_id
    shift = 1
    while shift < n:
        shifted = [p - shift if p >= shift else p - shift + n for p in order]
        counts = [0] * (class_id + 1)
        for p in shifted:
            counts[classes[p]] += 1
        starts = [0] * (class_id + 1)
        for i in range(1, len(starts)):
            starts[i] = starts[i - 1] + counts[i - 1]
        new_order = [0] * n
        for p in shifted:
            g = classes[p]
            new_order[starts[g]] = p
            starts[g] += 1
        order = new_order
        new_classes = [0] * n
        new_id = 0
        for i in range(1, n):
            cur, prev = order[i], order[i - 1]
            cn = cur + shift
            if cn >= n:
                cn -= n
            pn = prev + shift
            if pn >= n:
                pn -= n
            if classes[cur] != classes[prev] or classes[cn] != classes[pn]:
                new_id += 1
            new_classes[cur] = new_id
        classes = new_classes
        class_id = new_id
        shift <<= 1
    last = bytes(data[(p - 1) % n] for p in order)
    return last, order.index(0)


def test_native_bwt_matches_python_reference(agmt):
    raw = bytes(((i * 131 + (i >> 2) * 17 + (i >> 6) * 7) ^ (i >> 11)) & 0xFF for i in range(5000))
    assert agmt.ppm_backend.bwt_transform(raw) == _bwt_reference(raw)


def test_malformed_frames_raise_agmt_error(agmt):
    raw = b"AGM-T malformed stream test payload. " * 1000
    good = agmt.encode(raw)
    magic, version, codec, raw_len, crc = agmt._HEADER.unpack_from(good)

    bad_frames = [
        b"",
        b"AGMT",
        good[:13],
        b"NOPE" + good[4:],
        agmt._HEADER.pack(magic, 99, codec, raw_len, crc) + good[14:],
        agmt._HEADER.pack(magic, version, 42, raw_len, crc) + good[14:],
        agmt._HEADER.pack(magic, version, agmt.CODEC_CM, raw_len, crc) + b"\x16",
        good[:-5],
        agmt._HEADER.pack(magic, version, codec, raw_len, crc ^ 1) + good[14:],
        agmt._HEADER.pack(magic, version, agmt.CODEC_CHUNKED, raw_len, crc) + b"\xff\xff\xff\xff",
        agmt._HEADER.pack(magic, version, agmt.CODEC_BWT_PPM, raw_len, crc) + b"BWT1" + b"\x00" * 30,
    ]
    for bad in bad_frames:
        with pytest.raises(agmt.AgmtError):
            agmt.decode(bad)


def test_decode_file_refuses_overwrite(agmt, tmp_path):
    raw = b"file overwrite protection\n" * 200
    src = tmp_path / "data.bin"
    src.write_bytes(raw)
    enc_path, _, _ = agmt.encode_file(src)
    assert enc_path.name == "data.bin.agmt"
    out_path, n = agmt.decode_file(enc_path)
    assert out_path == src and n == len(raw)

    # A stream without .agmt suffix requires an explicit output path.
    odd = tmp_path / "stream"
    odd.write_bytes(enc_path.read_bytes())
    with pytest.raises(agmt.AgmtError):
        agmt.decode_file(odd)
    with pytest.raises(agmt.AgmtError):
        agmt.decode_file(enc_path, enc_path)
