"""ctypes binding for the AGM native context-mixing coder."""
import ctypes, os, subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
SRC = HERE / "agm_cm.c"
LIB = HERE / "libagm_cm.so"
_L = None


def build():
    subprocess.run([os.environ.get("CC", "cc"), "-O2", "-std=c99", "-Wall", "-Wextra",
                    "-shared", "-fPIC", "-o", str(LIB), str(SRC)], check=True)
    return LIB


def _needs_build() -> bool:
    return not LIB.exists() or (SRC.exists() and SRC.stat().st_mtime > LIB.stat().st_mtime)


def lib():
    global _L
    if _L is None:
        if _needs_build():
            build()
        L = ctypes.CDLL(str(LIB))
        L.agm_cm_encode.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_uint32,
                                    ctypes.c_uint32,
                                    ctypes.POINTER(ctypes.POINTER(ctypes.c_uint8)),
                                    ctypes.POINTER(ctypes.c_size_t)]
        L.agm_cm_encode.restype = ctypes.c_int
        L.agm_cm_decode.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_size_t,
                                    ctypes.c_uint32, ctypes.c_uint32,
                                    ctypes.POINTER(ctypes.POINTER(ctypes.c_uint8))]
        L.agm_cm_decode.restype = ctypes.c_int
        L.agm_cm_free.argtypes = [ctypes.c_void_p]
        _L = L
    return _L


def encode(data: bytes, tbits: int = 22, stride: int = 0):
    L = lib()
    out = ctypes.POINTER(ctypes.c_uint8)()
    n = ctypes.c_size_t()
    if L.agm_cm_encode(data, len(data), tbits, stride, ctypes.byref(out), ctypes.byref(n)):
        raise RuntimeError("agm_cm_encode failed")
    try:
        return (tbits, stride), ctypes.string_at(out, n.value)
    finally:
        L.agm_cm_free(out)


def decode(coded: bytes, size: int, tbits: int = 22, stride: int = 0):
    L = lib()
    out = ctypes.POINTER(ctypes.c_uint8)()
    if L.agm_cm_decode(coded, len(coded), size, tbits, stride, ctypes.byref(out)):
        raise RuntimeError("agm_cm_decode failed")
    try:
        return ctypes.string_at(out, size)
    finally:
        L.agm_cm_free(out)
