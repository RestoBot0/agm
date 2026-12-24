/* A finite impulse response filter. */
#include <stdio.h>

static double fir(const double *signal, int n, const double *taps, int m) {
    double total = 0.0;
    for (int i = 0; i < n; i++) {
        double acc = 0.0;
        for (int j = 0; j < m; j++) {
            int k = i - j;
            if (k >= 0) acc = acc + signal[k] * taps[j];
        }
        total += acc;
    }
    return total;
}

int main(void) {
    double signal[4000];
    for (int i = 0; i < 4000; i++) signal[i] = (i % 97) * 0.5 - 20.0;
    double taps[3] = {0.25, 0.5, 0.25};
    printf("%.10f\n", fir(signal, 4000, taps, 3));
    return 0;
}
