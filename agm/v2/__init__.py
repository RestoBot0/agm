"""AGM V2 components (published release: V2).

Attributes
----------
agm_l : module
    AGM-L V2 (product AGM-L2, implementation 2.3ex; ``AGM2`` container with
    RefTile / RefTile-EX / zlib engines, Gray/RGB/RGBA, CRC-32).
agm_p : module
    AGM-P V2 (AGM-P2; ``AGP2`` edge/flat/RGBA candidates with ``AGMP`` passthrough
    and ``AGML`` q=100 lossless Gray/RGB).
"""

from __future__ import annotations

from typing import Any

from agm._loader import load_component

_COMPONENTS = {
    "agm_l": ("agm._components.v2_agm_l", "versions/v2/agm-l/agm_codec.py"),
    "agm_p": ("agm._components.v2_agm_p", "versions/v2/agm-p/agm_codec.py"),
}

__all__ = ["agm_l", "agm_p"]


def __getattr__(name: str) -> Any:
    if name in _COMPONENTS:
        qualname, rel_path = _COMPONENTS[name]
        mod = load_component(qualname, rel_path)
        globals()[name] = mod
        return mod
    raise AttributeError(f"module {__name__!r} has no attribute {name!r}")


def __dir__() -> list[str]:
    return sorted(set(globals()) | set(__all__))
