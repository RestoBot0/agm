"""AGM-T V1 codec internals: BWT / MTF primitives and the XML candidate codec.

The XML candidate payload (magic ``XML1``) is laid out as:

    magic | raw_len | token_len | primary | mtf_len | dict_len | order(2) | bits
          | coded_len | dict_coded_len | dict_bits | dict_coded | coded
"""
from __future__ import annotations
import collections, importlib.util, re, sys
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


ppm_backend = _load_sibling("ppm_backend")

MAX_MATCH_BYTES = 8 * 1024 * 1024
XML_PPM_SORTED_LIMITS = (0, 256, 256, 16384, 16384, 8192, 4096, 2048, 1024)
# encode_ppm_method_d default when model_limits is omitted:
_DEFAULT_MODEL_LIMITS = (0, 256, 16384, 16384, 16384, 8192, 4096, 2048, 1024)

# Payload marker for the XML candidate (inside an ``AGMT`` frame).
XML_MAGIC = b"XML1"


def _put_varint(out: bytearray, value: int) -> None:
    while True:
        byte = value & 0x7F
        value >>= 7
        if value:
            out.append(byte | 0x80)
        else:
            out.append(byte)
            return


def _get_varint(data: bytes, offset: int):
    value = shift = 0
    while True:
        if offset >= len(data):
            raise ValueError("Truncated varint")
        byte = data[offset]
        offset += 1
        value |= (byte & 0x7F) << shift
        if not byte & 0x80:
            return value, offset
        shift += 7


def _mtf_rle_encode(data: bytes) -> bytes:
    symbols = list(range(256))
    out = bytearray()
    zero_run = 0
    for value in data:
        rank = symbols.index(value)
        if rank == 0:
            zero_run += 1
            continue
        if zero_run:
            out.append(0)
            _put_varint(out, zero_run)
            zero_run = 0
        out.append(rank)
        symbols.pop(rank)
        symbols.insert(0, value)
    if zero_run:
        out.append(0)
        _put_varint(out, zero_run)
    return bytes(out)


def _mtf_rle_decode(data: bytes, expected_size: int) -> bytes:
    symbols = list(range(256))
    out = bytearray()
    offset = 0
    while offset < len(data):
        rank = data[offset]
        offset += 1
        if rank == 0:
            run, offset = _get_varint(data, offset)
            out.extend(bytes((symbols[0],)) * run)
            continue
        value = symbols.pop(rank)
        symbols.insert(0, value)
        out.append(value)
    if expected_size is not None and len(out) != expected_size:
        raise ValueError(f"MTF/RLE output {len(out)} != {expected_size}")
    return bytes(out)


def _bwt_transform(data: bytes):
    return ppm_backend.bwt_transform(data)


def _xml_tokenize_sorted(block: bytes, max_words: int = 254):
    """XML tokens, lexical IDs, NUL-delimited front-coded dictionary."""
    if not 1 <= max_words <= 254:
        raise ValueError("XML vocabulary cap out of range")
    pattern = rb"</?[A-Za-z_:][A-Za-z0-9_.:-]{0,63}"
    counts = collections.Counter(m.group() for m in re.finditer(pattern, block))
    ranked = []
    for token, freq in counts.items():
        gain = (len(token) - 2) * freq - len(token) - 2
        if freq >= 2 and gain > 0:
            ranked.append((gain, token))
    ranked.sort(key=lambda item: (-item[0], item[1]))
    words = sorted(t for _g, t in ranked[:max_words])
    if len(words) < 4:
        return None
    match_pattern = re.compile(b"|".join(
        re.escape(t) for t in sorted(words, key=lambda x: (-len(x), x))))
    ids = {t: i + 1 for i, t in enumerate(words)}
    encoded = bytearray()
    pos = 0
    for m in match_pattern.finditer(block):
        encoded.extend(block[pos:m.start()].replace(b"\x00", b"\x00\x00"))
        encoded.extend((0, ids[m.group()]))
        pos = m.end()
    encoded.extend(block[pos:].replace(b"\x00", b"\x00\x00"))
    front = bytearray(len(words).to_bytes(2, "big"))
    previous = b""
    for token in words:
        prefix = 0
        while prefix < min(len(previous), len(token)) and previous[prefix] == token[prefix]:
            prefix += 1
        front.append(prefix)
        front.extend(token[prefix:])
        front.append(0)
        previous = token
    if len(encoded) + len(front) >= len(block):
        return None
    return bytes(encoded), bytes(front)


def _decode_xml_front_dictionary(data: bytes) -> bytes:
    if len(data) < 2:
        raise ValueError("Truncated front-coded dictionary")
    count = int.from_bytes(data[:2], "big")
    out = bytearray(data[:2])
    previous = b""
    offset = 2
    for _ in range(count):
        if offset >= len(data):
            raise ValueError("Invalid XML front-coded entry")
        prefix = data[offset]
        offset += 1
        end = data.find(b"\x00", offset)
        if end < 0 or prefix > len(previous):
            raise ValueError("Invalid XML front-coded entry")
        token = previous[:prefix] + data[offset:end]
        out.append(prefix)
        out.extend(data[offset:end])
        out.append(0)
        previous = token
        offset = end + 1
    return bytes(out)


def tokenize_words(front_dict: bytes):
    count = int.from_bytes(front_dict[:2], "big")
    words, previous, offset = [], b"", 2
    for _ in range(count):
        prefix = front_dict[offset]
        offset += 1
        end = front_dict.find(b"\x00", offset)
        words.append(previous[:prefix] + front_dict[offset:end])
        previous = words[-1]
        offset = end + 1
    return words


def _decode_xml_tokens(tokenized: bytes, dictionary: bytes, raw_len: int) -> bytes:
    words = tokenize_words(dictionary)
    out = bytearray()
    i = 0
    while i < len(tokenized):
        if tokenized[i] == 0:
            if i + 1 >= len(tokenized):
                raise ValueError("Truncated escape")
            token_id = tokenized[i + 1]
            i += 2
            if token_id == 0:
                out.append(0)
            elif token_id <= len(words):
                out.extend(words[token_id - 1])
            else:
                raise ValueError("Unknown token")
        else:
            out.append(tokenized[i])
            i += 1
    if len(out) != raw_len:
        raise ValueError(f"token decode {len(out)} != {raw_len}")
    return bytes(out)


def build_candidate(raw: bytes) -> bytes | None:
    """Build the XML candidate payload for ``raw`` (or ``None`` if it cannot help)."""
    pair = _xml_tokenize_sorted(raw)
    if pair is None:
        return None
    tokenized, front_dictionary = pair
    last_column, primary = _bwt_transform(tokenized)
    mtf = _mtf_rle_encode(last_column)
    bits, coded = ppm_backend.encode(mtf, 2, 8192, XML_PPM_SORTED_LIMITS, False)
    dict_bits, dict_coded = ppm_backend.encode(front_dictionary, 3, 8192,
                                           _DEFAULT_MODEL_LIMITS, False)
    return (XML_MAGIC + len(raw).to_bytes(4, "big") + len(tokenized).to_bytes(4, "big")
            + primary.to_bytes(4, "big") + len(mtf).to_bytes(4, "big")
            + len(front_dictionary).to_bytes(4, "big") + bytes((2,))
            + bits.to_bytes(4, "big") + len(coded).to_bytes(4, "big")
            + len(dict_coded).to_bytes(4, "big") + dict_bits.to_bytes(4, "big")
            + dict_coded + coded)


def decode_candidate(payload: bytes) -> bytes:
    if payload[:4] != XML_MAGIC:
        raise ValueError("not an XML candidate stream")
    raw_len = int.from_bytes(payload[4:8], "big")
    token_len = int.from_bytes(payload[8:12], "big")
    primary = int.from_bytes(payload[12:16], "big")
    mtf_len = int.from_bytes(payload[16:20], "big")
    dict_len = int.from_bytes(payload[20:24], "big")
    order = payload[24]
    bits = int.from_bytes(payload[25:29], "big")
    coded_len = int.from_bytes(payload[29:33], "big")
    dict_coded_len = int.from_bytes(payload[33:37], "big")
    dict_bits = int.from_bytes(payload[37:41], "big")
    dict_coded = payload[41:41 + dict_coded_len]
    coded = payload[41 + dict_coded_len:41 + dict_coded_len + coded_len]
    if order != 2:
        raise ValueError("unexpected order")
    dictionary = _decode_xml_front_dictionary(
        ppm_backend.decode(dict_bits, dict_coded, dict_len, 3, 8192,
                       _DEFAULT_MODEL_LIMITS, False))
    mtf = ppm_backend.decode(bits, coded, mtf_len, order, 8192,
                         XML_PPM_SORTED_LIMITS, False)
    last_column = _mtf_rle_decode(mtf, token_len)
    tokenized = _bwt_inverse(last_column, primary)
    return _decode_xml_tokens(tokenized, dictionary, raw_len)


def _bwt_inverse(last_column: bytes, primary: int) -> bytes:
    n = len(last_column)
    if not n or not 0 <= primary < n:
        raise ValueError("Invalid BWT primary index")
    freq = [0] * 256
    for v in last_column:
        freq[v] += 1
    first, total = [0] * 256, 0
    for v, f in enumerate(freq):
        first[v] = total
        total += f
    seen = [0] * 256
    nxt = [0] * n
    for row, v in enumerate(last_column):
        nxt[row] = first[v] + seen[v]
        seen[v] += 1
    out = bytearray(n)
    row = primary
    for i in range(n - 1, -1, -1):
        out[i] = last_column[row]
        row = nxt[row]
    return bytes(out)
