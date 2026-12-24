// Mandelbrot escape-time kernel.
"use strict";

function mandelbrot(width, height, max_iter) {
  let total = 0;
  for (let y = 0; y < height; y++) {
    for (let x = 0; x < width; x++) {
      const cr = (x * 4.0) / width - 2.0;
      const ci = (y * 4.0) / height - 2.0;
      let zr = 0.0;
      let zi = 0.0;
      let i = 0;
      while (i < max_iter) {
        const zr2 = zr * zr;
        const zi2 = zi * zi;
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

console.log(mandelbrot(200, 200, 60));
