CC ?= cc
CFLAGS ?= -O3 -std=c99 -Wall -Wextra -Werror -fPIC
LDFLAGS ?=
OPENMP ?= 1
NATIVE ?= 0
PYTHON ?= python3

ifeq ($(NATIVE),1)
CFLAGS += -march=native
endif

ifeq ($(OPENMP),1)
CFLAGS += -fopenmp
LDFLAGS += -fopenmp
endif

.PHONY: all clean test
all: libagm_l2.so

libagm_l2.so: agm_codec.c agm_codec.h agm_l1_core.c agm_l1_core.h agm_bilateral_lut.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -shared agm_codec.c agm_l1_core.c $(LDFLAGS) -lz -lm -o $@

clean:
	rm -f libagm_l2.so

test: libagm_l2.so
	PYTHONPATH=$(abspath ../../..) $(PYTHON) -m unittest discover -s ../../../tests/agm_l2 -v
