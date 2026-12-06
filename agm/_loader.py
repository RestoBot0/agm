"""Internal file-path loader for versioned AGM components.

Several releases intentionally keep upstream filenames such as ``agm_codec.py``.
Loading each under a unique fully qualified module name keeps ``sys.modules``
collision-free without renaming upstream files or mutating ``sys.path``.
"""

from __future__ import annotations

import importlib.util
import sys
from pathlib import Path
from types import ModuleType

REPO_ROOT = Path(__file__).resolve().parents[1]


def load_component(qualname: str, rel_path: str) -> ModuleType:
    """Load ``REPO_ROOT / rel_path`` once under ``qualname``."""
    existing = sys.modules.get(qualname)
    if existing is not None:
        return existing
    path = REPO_ROOT / rel_path
    if not path.is_file():
        raise ImportError(f"AGM component source not found: {path}")
    spec = importlib.util.spec_from_file_location(qualname, path)
    if spec is None or spec.loader is None:
        raise ImportError(f"Cannot create import spec for AGM component {qualname!r} at {path}")
    mod = importlib.util.module_from_spec(spec)
    sys.modules[qualname] = mod
    try:
        spec.loader.exec_module(mod)
    except Exception:
        sys.modules.pop(qualname, None)
        raise
    return mod
