/* Recursive Fibonacci. */
#include <stdio.h>

static long fib(int n) {
    if (n < 2) return n;
    return fib(n - 1) + fib(n - 2);
}

int main(void) {
    printf("%ld\n", fib(25));
    return 0;
}
