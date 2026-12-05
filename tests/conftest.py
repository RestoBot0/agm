"""Shared helpers for loading same-named AGM Python modules without sys.modules collisions."""

import importlib.util
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
AGMT_DIR = ROOT / "agm-t"
if str(AGMT_DIR) not in sys.path:
    sys.path.insert(0, str(AGMT_DIR))


def load_codec(alias: str, rel_path: str):
    """Load a codec module under a unique name (three components ship `agm_codec.py`)."""
    path = ROOT / rel_path
    spec = importlib.util.spec_from_file_location(alias, path)
    assert spec is not None and spec.loader is not None, path
    mod = importlib.util.module_from_spec(spec)
    sys.modules[alias] = mod
    spec.loader.exec_module(mod)
    return mod


@pytest.fixture(scope="session")
def v1():
    return load_codec("agm_v1_unified", "versions/v1/agm_codec.py")


@pytest.fixture(scope="session")
def pv1():
    return load_codec("agm_v1_standalone_p", "versions/v1/agm-p/agm_p.py")


@pytest.fixture(scope="session")
def l2():
    return load_codec("agm_v2_l", "versions/v2/agm-l/agm_codec.py")


@pytest.fixture(scope="session")
def p2():
    return load_codec("agm_v2_p", "versions/v2/agm-p/agm_codec.py")


@pytest.fixture(scope="session")
def agmt():
    return load_codec("agmt_lite_under_test", "agm-t/agmt_lite.py")
