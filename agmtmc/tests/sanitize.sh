#!/bin/sh
# The sweep of the sanitizers.
#
# The suite is built twice: once with the address and the undefined
# behaviour sanitizer, once with the thread sanitizer. Both sweeps run
# the historical suite and the differential one.
#
# The native programs are machine code, so the sanitizer cannot
# instrument them; they load the runtime library, which is instrumented.
# The address sanitizer has to come first in the library list, and the
# leak check is left out: the native runtime leaves its heap to the
# process, which ends right after the program does.
#
#   ./tests/sanitize.sh            both sweeps
#   ./tests/sanitize.sh address    the address sweep alone
#   ./tests/sanitize.sh thread     the thread sweep alone

set -e

ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

# The static host of typed programs is linked -static and is never
# sanitized. The sweep turns it off, so a typed program loads the
# runtime library the sweep built and is checked with it.
export AGMT_NO_STATIC=1

WHICH=${1:-all}

build() {
    make clean >/dev/null
    make CFLAGS="$1" >/dev/null
    make CFLAGS="$1" runtime >/dev/null
}

address_sweep() {
    echo "== the address sanitizer =="
    build "-O1 -g -std=c11 -Wall -Wextra -Werror -fPIC -D_GNU_SOURCE -fsanitize=address,undefined -fno-omit-frame-pointer"
    ASAN=$(cc -print-file-name=libasan.so)
    AGMT_NATIVE_PRELOAD=$ASAN LSAN_OPTIONS=suppressions=$ROOT/tests/lsan.supp:detect_leaks=1:print_suppressions=0 \
        python3 tests/run_tests.py | tail -2
    AGMT_NATIVE_PRELOAD=$ASAN LSAN_OPTIONS=suppressions=$ROOT/tests/lsan.supp:detect_leaks=1:print_suppressions=0 \
        python3 tests/difftest.py | tail -1
}

thread_sweep() {
    echo "== the thread sanitizer =="
    build "-O1 -g -std=c11 -Wall -Wextra -Werror -fPIC -D_GNU_SOURCE -fsanitize=thread -fno-omit-frame-pointer"
    TSAN=$(cc -print-file-name=libtsan.so)
    AGMT_NATIVE_PRELOAD=$TSAN TSAN_OPTIONS=detect_leaks=0 python3 tests/run_tests.py | tail -2
    AGMT_NATIVE_PRELOAD=$TSAN TSAN_OPTIONS=detect_leaks=0 python3 tests/difftest.py | tail -1
}

case "$WHICH" in
    address) address_sweep ;;
    thread) thread_sweep ;;
    all) address_sweep; thread_sweep ;;
    *) echo "usage: $0 [address|thread|all]" >&2; exit 2 ;;
esac

# The build that stays behind is the plain one.
build "-O2 -std=c11 -Wall -Wextra -Werror -fPIC -D_GNU_SOURCE"
make runtime >/dev/null
echo "the plain build is back"
