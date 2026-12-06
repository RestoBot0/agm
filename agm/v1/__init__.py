"""AGM V1 components.

Attributes
----------
unified : module
    Original unified V1 codec (``AGML`` lossless at q=100, ``AGMP`` lossy at q=1..99).
agm_p : module
    Standalone AGM-P V1 lossy codec + PNG preconditioners (byte-identical ``AGMP``).
agm_t : module
    AGM-T Lite V1 general-purpose file compressor (``.agmt``).

``encode``, ``decode``, ``get_info``, ``encode_file``, and ``decode_file`` delegate
to :attr:`unified` for convenience.
"""

from __future__ import annotations

from typing import Any

from agm._loader import load_component

_COMPONENTS = {
    "unified": ("agm._components.v1_unified", "versions/v1/unified/agm_codec.py"),
    "agm_p": ("agm._components.v1_agm_p", "versions/v1/agm-p/agm_p.py"),
    "agm_t": ("agm._components.v1_agm_t", "versions/v1/agm-t/agmt_lite.py"),
}
_DELEGATES = ("encode", "decode", "get_info", "encode_file", "decode_file", "encode_lossless", "encode_lossy")

__all__ = ["unified", "agm_p", "agm_t", *_DELEGATES]


def __getattr__(name: str) -> Any:
    if name in _COMPONENTS:
        qualname, rel_path = _COMPONENTS[name]
        mod = load_component(qualname, rel_path)
        globals()[name] = mod
        return mod
    if name in _DELEGATES:
        return getattr(__getattr__("unified"), name)
    raise AttributeError(f"module {__name__!r} has no attribute {name!r}")


def __dir__() -> list[str]:
    return sorted(set(globals()) | set(__all__))
