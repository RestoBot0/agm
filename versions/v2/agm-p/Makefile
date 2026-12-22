CC ?= cc
CFLAGS ?= -O3 -std=c99 -Wall -Wextra -Werror -fPIC
LDFLAGS ?=
OPENMP ?= 1

ifeq ($(OPENMP),1)
CFLAGS += -fopenmp
LDFLAGS += -fopenmp
endif

.PHONY: all clean
all: libagm_p2.so

libagm_p2.so: agm_codec.c agm_codec.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -shared agm_codec.c $(LDFLAGS) -lm -o $@

clean:
	rm -f libagm_p2.so
