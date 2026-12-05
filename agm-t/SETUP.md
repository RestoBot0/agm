# AGM-T Lite V1 — minimum setup

See [`README.md`](README.md) for the full format, selector, and hardening notes.

Required runtime files (7 source files, ~65 KB total):

```text
agmt_lite.py            encoder/decoder/CLI
x34.py                  BWT helpers, MTF/RLE, XML tokenizer, X34J wire format
backend.py              ctypes binding for C Method-D + BWT
cm_backend.py           ctypes binding for C context-mixing coder
native_method_d_full.c  C99 Method-D PPM range coder + radix-doubling BWT
agm_cm.c                C99 AGM-CM context-mixing coder
Makefile                -Werror build + selftest
```

Requirements: a C99 compiler (`cc` or `gcc`) and Python 3.10+ standard library only.

```sh
cd agm-t
make test
python3 agmt_lite.py encode myfile.bin       # -> myfile.bin.agmt
python3 agmt_lite.py info myfile.bin.agmt
python3 agmt_lite.py decode myfile.bin.agmt  # -> myfile.bin
```
