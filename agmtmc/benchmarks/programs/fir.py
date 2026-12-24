"""A finite impulse response filter."""


def fir(signal, taps):
    out = []
    n = len(signal)
    m = len(taps)
    for i in range(n):
        acc = 0.0
        for j in range(m):
            k = i - j
            if k >= 0:
                acc = acc + signal[k] * taps[j]
        out.append(acc)
    return sum(out)


signal = [(i % 97) * 0.5 - 20.0 for i in range(4000)]
taps = [0.25, 0.5, 0.25]
print(fir(signal, taps))
