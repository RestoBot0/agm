/* Mandelbrot escape-time kernel. */
#include <stdio.h>

static long mandelbrot(int width, int height, int max_iter) {
    long total = 0;
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            double cr = x * 4.0 / width - 2.0;
            double ci = y * 4.0 / height - 2.0;
            double zr = 0.0, zi = 0.0;
            int i = 0;
            while (i < max_iter) {
                double zr2 = zr * zr;
                double zi2 = zi * zi;
                if (zr2 + zi2 > 4.0) break;
                zi = 2.0 * zr * zi + ci;
                zr = zr2 - zi2 + cr;
                i++;
            }
            total += i;
        }
    }
    return total;
}

int main(void) {
    printf("%ld\n", mandelbrot(200, 200, 60));
    return 0;
}
