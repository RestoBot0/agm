PYTHON ?= python3
OPENMP ?= 1
NATIVE ?= 0
REPEATS ?= 3

SUBDIRS := versions/v1/unified versions/v1/agm-p versions/v1/agm-t versions/v2/agm-l versions/v2/agm-p

.PHONY: all build test test-unit test-agmt test-hashes benchmark benchmark-quick verify clean

all: build

build:
	@set -e; for d in $(SUBDIRS); do \
		echo "==> Building $$d"; \
		$(MAKE) -s -C $$d OPENMP=$(OPENMP) NATIVE=$(NATIVE); \
	done

test: build test-unit test-agmt test-hashes

test-unit:
	$(PYTHON) -m pytest -q tests

test-agmt:
	$(MAKE) -s -C versions/v1/agm-t test PYTHON=$(PYTHON)

# Verifies lossless + lossy streams against the frozen pre-hardening baseline manifest
# (subset in --quick mode; all 304 stream + sweep hashes in full mode).
test-hashes:
	$(PYTHON) benchmarks/benchmark_v2_vs_v1.py --quick --hashes-only \
		--check-hashes benchmarks/results/baseline_hashes.json

benchmark: build
	$(PYTHON) benchmarks/benchmark_v2_vs_v1.py --repeats $(REPEATS) --out-dir benchmarks

benchmark-quick: build
	$(PYTHON) benchmarks/benchmark_v2_vs_v1.py --quick --out-dir benchmarks/output/quick

verify:
	PYTHON=$(PYTHON) sh scripts/verify_all.sh

clean:
	@set -e; for d in $(SUBDIRS); do $(MAKE) -s -C $$d clean; done
	rm -rf .pytest_cache tests/__pycache__ tests/agm_l2/__pycache__
