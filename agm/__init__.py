"""AGM (Anisotropic Geodesic Manifold) codecs — Python namespace.

Subpackages and component modules load lazily on first access, so ``import agm``
never compiles or loads a native library by itself.

Examples
--------
>>> from agm.v2 import agm_l, agm_p          # AGM-L V2 (impl 2.3ex), AGM-P V2 (AGM-P2)
>>> from agm.v1 import unified, agm_p, agm_t # V1 unified AGM-L/AGM-P, standalone AGM-P, AGM-T Lite V1

>>> stream = agm_l.encode_reftile(img, tile=(512, 512), threads=0)
>>> restored = agm_l.decode(stream, threads=0)
"""

from __future__ import annotations

import importlib
from typing import Any

__all__ = ["v1", "v2"]


def __getattr__(name: str) -> Any:
    if name in __all__:
        mod = importlib.import_module(f"{__name__}.{name}")
        globals()[name] = mod
        return mod
    raise AttributeError(f"module {__name__!r} has no attribute {name!r}")


def __dir__() -> list[str]:
    return sorted(set(globals()) | set(__all__))
