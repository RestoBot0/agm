#!/usr/bin/env python3
"""AGM-T V1: self-contained native general-purpose file compressor (.agmt).

Every frame is produced by AGM's own code (no lzma / zlib / bz2 / brotli).
The encoder evaluates native candidates and keeps the smallest frame:

    0  stored    -- byte-for-byte passthrough when nothing compresses smaller
    1  BWT+PPM   -- C99 radix-doubling BWT -> MTF/RLE -> C99 Method-D PPM
    2  XML       -- XML tokenizer + front-coded dict -> BWT -> MTF/RLE -> Method-D
    3  chunked   -- balanced <=4 MiB blocks of codec 1 or 4 (inputs over 8 MiB)
    4  AGM-CM    -- C99 bitwise context-mixing coder with logistic mixer + APM/SSE

Frames carry a 14-byte big-endian header (>4sBBII: magic, version=1, codec,
raw_len, crc32). AGM-T V1 is the first release of this format: there is no
earlier version to stay compatible with.

Usage:
    python3 agmt.py encode INPUT [OUTPUT]
    python3 agmt.py decode INPUT [OUTPUT]
    python3 agmt.py info INPUT
    python3 agmt.py test
"""
from __future__ import annotations

import binascii
import importlib.util
import struct
import sys
from pathlib import Path


def _load_sibling(stem: str):
    """Load a helper beside this file under a private name without mutating sys.path."""
    qualname = f"_agm_t_{stem}"
    mod = sys.modules.get(qualname)
    if mod is None:
        path = Path(__file__).resolve().with_name(f"{stem}.py")
        spec = importlib.util.spec_from_file_location(qualname, path)
        if spec is None or spec.loader is None:
            raise ImportError(f"Cannot load AGM-T helper {path}")
        mod = importlib.util.module_from_spec(spec)
        sys.modules[qualname] = mod
        spec.loader.exec_module(mod)
    return mod


agmt_codec = _load_sibling("agmt_codec")
ppm_backend = _load_sibling("ppm_backend")
cm_backend = _load_sibling("cm_backend")

MAGIC = b"AGMT"
VERSION = 1          # AGM-T V1: first release of this format
CODEC_STORED = 0     # raw passthrough
CODEC_BWT_PPM = 1    # BWT + MTF/RLE + Method-D PPM on raw bytes
CODEC_XML = 2        # XML tokenizer + front-coded dictionary + BWT + PPM
CODEC_CHUNKED = 3    # the same, split into contiguous blocks (files over 8 MiB)
CODEC_CM = 4         # AGM-CM: native context-mixing coder (imagery / records)

_BWT_HEADER = struct.Struct(">4sIIIBII")   # magic, raw_len, primary, mtf_len, order, bits, coded_len

_HEADER = struct.Struct(">4sBBII")   # magic, version, codec, raw_len, crc32


class AgmtError(ValueError):
    pass


def _is_xml_dense(raw: bytes) -> bool:
    """Density probe that decides whether the XML candidate is worth trying."""
    if not 100_000 <= len(raw) <= 8 * 1024 * 1024:
        return False
    head = raw[:65536]
    return head.count(b"<") >= 300 and head.count(b">") >= 300


_ORDERS = (1, 2, 3)
_LIMITS = (
    (0, 256, 16384, 16384, 16384, 8192, 4096, 2048, 1024),   # default
    (0, 256, 256, 16384, 16384, 8192, 4096, 2048, 1024),     # tight order-2 cap
)
_LIMIT_TAGS = {_LIMITS[0]: 0, _LIMITS[1]: 1}
_TAIL = 1024 * 1024   # blocks under this stay whole


_PROBE = 1536 * 1024     # sampled window used to choose parameters


def _pick_params(mtf: bytes) -> tuple[int, tuple, int]:
    """Choose PPM order + limits from a sample of the MTF stream, not the whole thing."""
    from collections import Counter
    sample = mtf[:_PROBE]
    if len(sample) >= 65536:
        stride = max(1, len(sample) // 65536)
        sample = sample[::stride][:65536]
    best = None
    for lim in _LIMITS:
        for order in _ORDERS:
            bits, coded = ppm_backend.encode(sample, order, 8192, lim, False)
            if best is None or len(coded) < len(best[0]):
                best = (coded, order, lim, bits)
    _, order, lim, _ = best
    return order, lim, 0


def encode_generic(raw: bytes) -> bytes | None:
    """BWT + MTF/RLE + Method-D PPM over raw bytes. Fully self-contained: native only."""
    if not 256 <= len(raw) <= 10 * 1024 * 1024:
        return None
    last, primary = ppm_backend.bwt_transform(raw)
    mtf = agmt_codec._mtf_rle_encode(last)
    order, lim, _ = _pick_params(mtf)
    bits, coded = ppm_backend.encode(mtf, order, 8192, lim, False)
    if len(coded) + _BWT_HEADER.size >= len(raw):
        return None
    tag = _LIMIT_TAGS[lim]
    return (_BWT_HEADER.pack(b"BWT1", len(raw), primary, len(mtf), order, bits, len(coded))
            + bytes((tag,)) + lim[2].to_bytes(2, "big") + coded)


def _decode_bwt_part(payload: bytes, expected_raw_len: int | None = None) -> bytes:
    base = _BWT_HEADER.size
    if len(payload) < base + 3:
        raise AgmtError("truncated generic BWT payload header")
    magic, raw_len, primary, mtf_len, order, bits, coded_len = _BWT_HEADER.unpack_from(payload)
    if magic != b"BWT1":
        raise AgmtError("bad generic BWT payload magic")
    if expected_raw_len is not None and raw_len != expected_raw_len:
        raise AgmtError(f"BWT raw_len {raw_len} does not match expected {expected_raw_len}")
    if raw_len < 1 or raw_len > 10 * 1024 * 1024 or primary >= raw_len:
        raise AgmtError("invalid BWT raw_len or primary index")
    if order not in _ORDERS or mtf_len < 1:
        raise AgmtError("invalid BWT PPM order or MTF length")
    tag = payload[base]
    cap2 = int.from_bytes(payload[base + 1:base + 3], "big")
    if tag >= len(_LIMITS):
        raise AgmtError("invalid BWT PPM limit tag")
    lim = _LIMITS[tag]
    # The order-2 cap field is informational: the tag is authoritative.
    if cap2 not in (lim[2], 256):
        raise AgmtError("invalid BWT PPM order-2 cap field")
    if len(payload) != base + 3 + coded_len:
        raise AgmtError("generic BWT payload length mismatch")
    coded = payload[base + 3:]
    mtf = ppm_backend.decode(bits, coded, mtf_len, order, 8192, lim, False)
    last = agmt_codec._mtf_rle_decode(mtf, raw_len)
    out = agmt_codec._bwt_inverse(last, primary)
    if len(out) != raw_len:
        raise AgmtError("inverse BWT length mismatch")
    return out


def decode_generic(payload: bytes, expected_raw_len: int | None = None) -> bytes:
    return _decode_bwt_part(payload, expected_raw_len)


_CHUNK = 4 * 1024 * 1024


def _chunk(raw: bytes) -> list[bytes]:
    """Split into contiguous blocks, balancing sizes so the tail is not tiny."""
    n = len(raw)
    count = max(1, -(-n // _CHUNK))          # ceil
    size = -(-n // count)                     # even split
    blocks, off = [], 0
    while off < n:
        end = min(off + size, n)
        blocks.append(raw[off:end])
        off = end
    # hard invariant: blocks must reconstruct the input exactly
    assert b"".join(blocks) == raw, "chunker produced non-contiguous blocks"
    return blocks


def encode_chunked(raw: bytes) -> bytes | None:
    """Split into contiguous blocks and compress each; lengths stored as uint32."""
    blocks = _chunk(raw)
    out = bytearray(len(blocks).to_bytes(4, "big"))
    for block in blocks:
        part = encode_generic(block)
        kind = CODEC_BWT_PPM
        alt = encode_cm(block)
        if alt is not None and (part is None or len(alt) < len(part)):
            part, kind = len(block).to_bytes(4, "big") + alt, CODEC_CM
        if part is None:
            return None
        out.extend(len(part).to_bytes(4, "big"))
        out.append(kind)
        out.extend(part)
    return bytes(out) if len(out) < len(raw) else None


def decode_chunked(payload: bytes, expected_raw_len: int | None = None) -> bytes:
    if len(payload) < 4:
        raise AgmtError("truncated chunked payload header")
    count = int.from_bytes(payload[:4], "big")
    if count < 1 or count > (len(payload) - 4) // 5:
        raise AgmtError("invalid chunked block count")
    offset = 4
    out = bytearray()
    for _ in range(count):
        if offset + 5 > len(payload):
            raise AgmtError("truncated chunked block header")
        # Layout per block (see encode_chunked): u32 len(part) + u8 kind + part
        length = int.from_bytes(payload[offset:offset + 4], "big")
        offset += 4
        if length < 1 or offset + 1 + length > len(payload):
            raise AgmtError("truncated chunked block payload")
        kind = payload[offset]
        part = payload[offset + 1:offset + 1 + length]
        offset += 1 + length
        remaining = None if expected_raw_len is None else expected_raw_len - len(out)
        if remaining is not None and remaining < 0:
            raise AgmtError("chunked payload exceeds expected raw length")
        if kind == CODEC_CM:
            chunk = cm_decode_raw(part, remaining)
        elif kind == CODEC_BWT_PPM:
            chunk = _decode_bwt_part(part)
        else:
            raise AgmtError(f"unsupported chunked sub-codec {kind}")
        if remaining is not None and len(chunk) > remaining:
            raise AgmtError("chunked block exceeds expected raw length")
        out.extend(chunk)
    if offset != len(payload):
        raise AgmtError("trailing bytes in chunked payload")
    if expected_raw_len is not None and len(out) != expected_raw_len:
        raise AgmtError(f"chunked length mismatch: expected {expected_raw_len}, got {len(out)}")
    return bytes(out)


def encode_cm(raw: bytes) -> bytes | None:
    """AGM-CM: bitwise context-mixing coder. Native, no external libraries."""
    if not 4_096 <= len(raw) <= 12 * 1024 * 1024:
        return None
    best = None
    for stride in (0, 6):
        (tbits, st), coded = cm_backend.encode(raw, 22, stride)
        if best is None or len(coded) < len(best[0]):
            best = (coded, tbits, stride)
    coded, tbits, stride = best
    body = bytes((tbits, stride)) + coded
    return body if len(body) < len(raw) else None


def _check_cm_params(tbits: int, stride: int) -> None:
    if not (16 <= tbits <= 24) or stride not in (0, 6):
        raise AgmtError(f"invalid AGM-CM parameters: tbits={tbits}, stride={stride}")


def cm_decode_raw(part: bytes, expected_raw_len: int | None = None) -> bytes:
    """Chunked CM part: raw_len(4) + tbits(1) + stride(1) + coded."""
    if len(part) < 6:
        raise AgmtError("truncated chunked AGM-CM header")
    raw_len = int.from_bytes(part[:4], "big")
    if raw_len < 1 or (expected_raw_len is not None and raw_len > expected_raw_len):
        raise AgmtError("invalid chunked AGM-CM raw length")
    _check_cm_params(part[4], part[5])
    return cm_backend.decode(part[6:], raw_len, part[4], part[5])


def encode(raw: bytes) -> bytes:
    """Compress bytes into a complete AGM-T frame. Always lossless."""
    best = None
    codec = CODEC_STORED
    if _is_xml_dense(raw):
        xml = agmt_codec.build_candidate(raw)
        if xml is not None:
            best, codec = xml, CODEC_XML
    generic = encode_generic(raw)
    if generic is not None and (best is None or len(generic) < len(best)):
        best, codec = generic, CODEC_BWT_PPM
    if len(raw) > 8 * 1024 * 1024:
        chunked = encode_chunked(raw)
        if chunked is not None and (best is None or len(chunked) < len(best)):
            best, codec = chunked, CODEC_CHUNKED
    cm = encode_cm(raw)
    if cm is not None and (best is None or len(cm) < len(best)):
        best, codec = cm, CODEC_CM
    if best is None:
        best, codec = raw, CODEC_STORED
    payload = best
    crc = binascii.crc32(raw) & 0xFFFFFFFF
    return _HEADER.pack(MAGIC, VERSION, codec, len(raw), crc) + payload


def decode(stream: bytes) -> bytes:
    """Restore the original bytes from an AGM-T frame."""
    if len(stream) < _HEADER.size:
        raise AgmtError("truncated AGM-T header")
    magic, version, codec, raw_len, crc = _HEADER.unpack_from(stream)
    if magic != MAGIC:
        raise AgmtError(f"not an AGM-T stream (magic {magic!r})")
    if version != VERSION:
        raise AgmtError(f"unsupported version {version} (this build writes {VERSION} only)")
    body = stream[_HEADER.size:]
    try:
        if codec == CODEC_STORED:
            out = body
        elif codec == CODEC_XML:
            out = agmt_codec.decode_candidate(body)
        elif codec == CODEC_CM:
            if raw_len < 1 or len(body) < 2:
                raise AgmtError("truncated AGM-CM frame")
            _check_cm_params(body[0], body[1])
            out = cm_backend.decode(body[2:], raw_len, body[0], body[1])
        elif codec == CODEC_BWT_PPM:
            out = decode_generic(body, raw_len)
        elif codec == CODEC_CHUNKED:
            out = decode_chunked(body, raw_len)
        else:
            raise AgmtError(f"unsupported codec {codec}")
    except AgmtError:
        raise
    except (struct.error, IndexError, ValueError, RuntimeError) as exc:
        raise AgmtError(f"malformed AGM-T payload: {exc}") from exc
    if len(out) != raw_len:
        raise AgmtError(f"length mismatch: header {raw_len}, decoded {len(out)}")
    if binascii.crc32(out) & 0xFFFFFFFF != crc:
        raise AgmtError("CRC mismatch — stream is corrupt")
    return out


def encode_file(src: Path, dst: Path | None = None) -> tuple[Path, int, int]:
    raw = src.read_bytes()
    frame = encode(raw)
    dst = dst or src.with_suffix(src.suffix + ".agmt")
    if dst.resolve() == src.resolve():
        raise AgmtError("output path would overwrite the input file")
    dst.write_bytes(frame)
    return dst, len(raw), len(frame)


def decode_file(src: Path, dst: Path | None = None) -> tuple[Path, int]:
    raw = decode(src.read_bytes())
    if dst is None:
        if src.suffix != ".agmt":
            raise AgmtError(f"{src} does not end in .agmt; pass an explicit OUTPUT path")
        dst = src.with_suffix("")
    if dst.resolve() == src.resolve():
        raise AgmtError("output path would overwrite the input .agmt stream")
    dst.write_bytes(raw)
    return dst, len(raw)


def _selftest() -> int:
    cases = []
    here = Path(__file__).resolve().parent
    bench = next(
        (p for p in (here / "benchmark", here.parents[2] / "benchmark") if p.is_dir()),
        here / "benchmark",
    )

    # 1. dense XML -> must take the compressed path
    xml = bench / "silesia_xml"
    if xml.exists():
        raw = xml.read_bytes()
        frame = encode(raw)
        codec = _HEADER.unpack_from(frame)[2]
        ok = decode(frame) == raw
        cases.append(("silesia_xml", len(raw), len(frame), codec, ok))

    # 2. non-XML -> must round-trip and must actually compress
    for name in ("dickens", "x-ray"):
        f = bench / name
        if f.exists():
            raw = f.read_bytes()
            frame = encode(raw)
            codec = _HEADER.unpack_from(frame)[2]
            ok = decode(frame) == raw and len(frame) < len(raw)
            cases.append((name, len(raw), len(frame), codec, ok))

    # 3. synthetic edge cases
    for label, raw in (("empty", b""),
                       ("one byte", b"x"),
                       ("small xml", b"<a><b/></a>" * 50),
                       ("binary", bytes(range(256)) * 40)):
        frame = encode(raw)
        cases.append((label, len(raw), len(frame), _HEADER.unpack_from(frame)[2],
                      decode(frame) == raw))

    print(f"{'case':16s} {'raw':>10s} {'frame':>10s} {'codec':>6s}  exact")
    print("-" * 56)
    allok = True
    for name, n, m, codec, ok in cases:
        allok &= ok
        print(f"{name:16s} {n:10,} {m:10,} {codec:6d}  {'yes' if ok else 'NO'}")
    print("-" * 56)
    print("ALL PASS" if allok else "FAILURES PRESENT")
    return 0 if allok else 1


def main(argv: list[str]) -> int:
    if len(argv) < 2:
        print(__doc__)
        return 2
    cmd = argv[1]
    if cmd == "test":
        return _selftest()
    if cmd == "encode":
        if len(argv) < 3:
            print("usage: agmt.py encode INPUT [OUTPUT]")
            return 2
        dst, n, m = encode_file(Path(argv[2]),
                                Path(argv[3]) if len(argv) > 3 else None)
        print(f"{dst}  {n:,} -> {m:,} B  ({m / n * 100:.1f}%)" if n else f"{dst}  0 B")
        return 0
    if cmd == "decode":
        if len(argv) < 3:
            print("usage: agmt.py decode INPUT [OUTPUT]")
            return 2
        try:
            dst, n = decode_file(Path(argv[2]),
                                 Path(argv[3]) if len(argv) > 3 else None)
        except AgmtError as exc:
            print(f"error: {exc}", file=sys.stderr)
            return 1
        print(f"{dst}  restored {n:,} B")
        return 0
    if cmd == "info":
        if len(argv) < 3:
            print("usage: agmt.py info INPUT")
            return 2
        stream = Path(argv[2]).read_bytes()
        if len(stream) < _HEADER.size:
            print("error: truncated AGM-T header", file=sys.stderr)
            return 1
        magic, version, codec, raw_len, crc = _HEADER.unpack_from(stream)
        if magic != MAGIC:
            print(f"error: not an AGM-T stream (magic {magic!r})", file=sys.stderr)
            return 1
        names = {CODEC_STORED: "stored", CODEC_BWT_PPM: "BWT+PPM", CODEC_XML: "XML",
                 CODEC_CHUNKED: "chunked", CODEC_CM: "AGM-CM"}
        ratio = f"{len(stream) / raw_len * 100:.1f}%" if raw_len else "n/a"
        print(f"AGMT v{version}  codec={codec} ({names.get(codec, 'unknown')})  "
              f"raw={raw_len:,} B  frame={len(stream):,} B ({ratio})  crc32=0x{crc:08x}")
        return 0
    print(f"unknown command {cmd!r}")
    return 2


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
