CC ?= cc
CFLAGS ?= -O3 -std=c99 -Wall -Wextra -Werror -fPIC
LDFLAGS ?=
OPENMP ?= 0
NATIVE ?= 0

ifeq ($(NATIVE),1)
CFLAGS += -march=native
endif

ifeq ($(OPENMP),1)
CFLAGS += -fopenmp
LDFLAGS += -fopenmp
endif

.PHONY: all clean
all: libagm_p.so

libagm_p.so: agm_codec.c agm_codec.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -shared agm_codec.c $(LDFLAGS) -lm -o $@

clean:
	rm -f libagm_p.so
