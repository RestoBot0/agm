CC ?= cc
CFLAGS ?= -O3 -std=c99 -Wall -Wextra -Werror -fPIC
LDFLAGS ?=
NATIVE ?= 0

ifeq ($(NATIVE),1)
CFLAGS += -march=native
endif

.PHONY: all clean
all: libagm.so

libagm.so: agm_codec.c agm_codec.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -shared agm_codec.c $(LDFLAGS) -lm -o $@

clean:
	rm -f libagm.so
