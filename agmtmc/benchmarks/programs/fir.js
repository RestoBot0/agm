// A finite impulse response filter.
"use strict";

function fir(signal, taps) {
  const out = [];
  const n = signal.length;
  const m = taps.length;
  for (let i = 0; i < n; i++) {
    let acc = 0.0;
    for (let j = 0; j < m; j++) {
      const k = i - j;
      if (k >= 0) acc = acc + signal[k] * taps[j];
    }
    out.push(acc);
  }
  return out.reduce((a, b) => a + b, 0.0);
}

const signal = [];
for (let i = 0; i < 4000; i++) signal.push((i % 97) * 0.5 - 20.0);
const taps = [0.25, 0.5, 0.25];
console.log(fir(signal, taps));
