"""Mandelbrot escape-time kernel."""


def mandelbrot(width, height, max_iter):
    total = 0
    y = 0
    while y < height:
        x = 0
        while x < width:
            cr = x * 4.0 / width - 2.0
            ci = y * 4.0 / height - 2.0
            zr = 0.0
            zi = 0.0
            i = 0
            while i < max_iter:
                zr2 = zr * zr
                zi2 = zi * zi
                if zr2 + zi2 > 4.0:
                    break
                zi = 2.0 * zr * zi + ci
                zr = zr2 - zi2 + cr
                i = i + 1
            total = total + i
            x = x + 1
        y = y + 1
    return total


print(mandelbrot(200, 200, 60))
