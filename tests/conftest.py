"""Pytest fixtures exposing AGM components through the public `agm` namespace."""

import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))


@pytest.fixture(scope="session")
def v1():
    from agm.v1 import unified
    return unified


@pytest.fixture(scope="session")
def pv1():
    from agm.v1 import agm_p
    return agm_p


@pytest.fixture(scope="session")
def l2():
    from agm.v2 import agm_l
    return agm_l


@pytest.fixture(scope="session")
def p2():
    from agm.v2 import agm_p
    return agm_p


@pytest.fixture(scope="session")
def agmt():
    from agm.v1 import agm_t
    return agm_t
