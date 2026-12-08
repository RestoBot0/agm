# Multi-component build, test, and benchmark entry point for the AGM namespace.
# Run from the repository root: make -C agm build && make -C agm test

ROOT := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/..)
PYTHON ?= python3
OPENMP ?= 1
NATIVE ?= 0
REPEATS ?= 3

SUBDIRS := \
	$(ROOT)/versions/v1/unified \
	$(ROOT)/versions/v1/agm-p \
	$(ROOT)/versions/v1/agm-t \
	$(ROOT)/versions/v2/agm-l \
	$(ROOT)/versions/v2/agm-p

.PHONY: all build test test-unit test-agmt test-hashes test-hashes-full benchmark benchmark-quick clean

all: build

build:
	@set -e; for d in $(SUBDIRS); do \
		echo "==> Building $${d#$(ROOT)/}"; \
		$(MAKE) -s -C $$d OPENMP=$(OPENMP) NATIVE=$(NATIVE); \
	done

test: build test-unit test-agmt test-hashes

test-unit:
	cd $(ROOT) && $(PYTHON) -m pytest -q tests

test-agmt:
	$(MAKE) -s -C $(ROOT)/versions/v1/agm-t test PYTHON="$(PYTHON)"

# Bitstream regression check against benchmarks/results/baseline_hashes.json
# (119-entry subset in --quick mode; all 304 stream + sweep hashes in full mode).
test-hashes:
	cd $(ROOT) && $(PYTHON) benchmarks/benchmark_v2_vs_v1.py --quick --hashes-only \
		--check-hashes benchmarks/results/baseline_hashes.json

test-hashes-full:
	cd $(ROOT) && $(PYTHON) benchmarks/benchmark_v2_vs_v1.py --hashes-only \
		--check-hashes benchmarks/results/baseline_hashes.json

benchmark: build
	cd $(ROOT) && $(PYTHON) benchmarks/benchmark_v2_vs_v1.py --repeats $(REPEATS) --out-dir benchmarks

benchmark-quick: build
	cd $(ROOT) && $(PYTHON) benchmarks/benchmark_v2_vs_v1.py --quick --out-dir benchmarks/output/quick

clean:
	@set -e; for d in $(SUBDIRS); do $(MAKE) -s -C $$d clean; done
	rm -rf $(ROOT)/.pytest_cache $(ROOT)/tests/__pycache__ $(ROOT)/tests/agm_l2/__pycache__
