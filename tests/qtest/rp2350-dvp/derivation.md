# Camera capture test: where the expected bytes come from

`rp2350-dvp-test.c` captures the synthetic camera's image through real PIO and DMA. The
expected bytes in `rp2350-dvp-oracle.h` come from the two rules below, not from the
device.

## Capture program

The state machine reads GPIO0 to 7 as data, 8 as VSYNC, 9 as HREF and 10 as pixel clock:

| PC | Instruction | Encoding |
| --- | --- | --- |
| 0 | WAIT 0 PIN 8 | `2028` |
| 1 | WAIT 1 PIN 8 | `20a8` |
| 2, wrap target | WAIT 1 PIN 9 | `20a9` |
| 3 | WAIT 1 PIN 10 | `20aa` |
| 4 | IN PINS, 8 | `4008` |
| 5, wrap | WAIT 0 PIN 10 | `202a` |

It shifts right and pushes every 32 bits, so four samples b0 to b3 become the word
`b0 | b1 << 8 | b2 << 16 | b3 << 24`. DMA stores that word, which puts the bytes in memory
in the order they were sampled.

## Test pattern

`byte(x, y, n) = (37*x + 17*y + floor(x*y/8) + 29*n + 3) mod 256` for frame n, from 0.

SHA-256 of a whole 240x180 frame:

| n | SHA-256 |
| --- | --- |
| 0 | `d72d8c6e8b0ec63bed31bffd6e76678fe4deebe5af5a07bb2e8cea332274d024` |
| 1 | `91bcc64f808ba125ae17138ca06c30c648f0cc10f11f521f57f319a23b6b66c2` |

To check them without QEMU:

```python
import hashlib
for n in (0, 1):
    print(n, hashlib.sha256(bytes((37*x + 17*y + (x*y//8) + 29*n + 3) % 256
                                  for y in range(180) for x in range(240))).hexdigest())
```
