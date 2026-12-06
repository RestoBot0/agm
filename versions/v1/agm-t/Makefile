CC ?= cc
CFLAGS ?= -O2 -std=c99 -Wall -Wextra -Werror -fPIC
PYTHON ?= python3

.PHONY: all clean test
all: libagmt_md.so libagm_cm.so

libagmt_md.so: native_method_d_full.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -shared $< -o $@

libagm_cm.so: agm_cm.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -shared $< -o $@

test: all
	$(PYTHON) agmt_lite.py test

clean:
	rm -f libagmt_md.so libagm_cm.so
