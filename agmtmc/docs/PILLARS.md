# The Four Mathematical Pillars

AGM rests on four ideas. AGMtMC carries all four of them, and each one is
a module of the language rather than a library that a program has to
opt into.

| Pillar | The idea in AGM | In AGMtMC |
|--------|-----------------|-----------|
| I   | contracts | `requires` and `ensures` clauses, checked on every call |
| II  | automatic differentiation | `agm.grad`, dual numbers carried through the arithmetic |
| III | a policy learner that follows the workload | the recursive-least-squares filter that chooses the execution tier |
| IV  | a reversible wavelet with an adaptive entropy coder | `agm.pack` and `agm.unpack` |

## Pillar I: contracts

A contract is an expression that states a property of a call. It is
checked before the call and after it, in every tier, and a violation
stops the program.

```python
def half(x):
    requires x >= 0
    ensures ret >= 0
    return x // 2
```

The full rules are in [CONTRACTS.md](CONTRACTS.md).

## Pillar II: automatic differentiation

The AGM codecs estimate the residual of an image and refine it, which
needs the derivative of the predictor. AGMtMC uses the same idea for
programs: the runtime carries a dual number - a value and its
derivative - through every arithmetic operation, so a function written
with ordinary numbers becomes differentiable without an annotation.

```python
import agm

def polynomial(x):
    return 3.0 * x * x * x - 2.0 * x * x + x - 7.0

agm.grad(polynomial, 2.0)      # [29.0]
```

`agm.grad` replays the function with the argument replaced by a dual
number whose derivative part is one, and reads the derivative part of the
result. A function of several variables gives one partial derivative per
argument, in the order of the arguments.

The arithmetic has to stay generic for the derivative to survive. When a
dual number is on the stack, the machine uses the dual path of every
operation; when it is not, it uses the ordinary path. The cost of a
number is therefore the cost of the ordinary arithmetic plus the cost of
the dual bookkeeping on the operations that actually see a dual.

## Pillar III: the policy learner

The AGM image codec follows a slowly changing residual with a
preconditioned diagonal Kalman filter and a recursive-least-squares
update. AGMtMC uses the same filter for a different job: it follows the
*workload* of the running program.

The runtime measures the cost of each window of execution and feeds the
measurement to a recursive-least-squares filter over a feature vector
that describes the workload. The filter predicts what each execution tier
would cost on the workload that is running now, and the runtime keeps the
cheaper tier. A small amount of exploration keeps the model honest about
the tier it is not running.

```python
stats = agm.stats()
stats["tier_name"]             # "generic" or "specialised"
stats["policy_measurements"]   # windows the filter has seen
```

The details are in [SEMANTICS.md](SEMANTICS.md#3-the-two-tiers-of-a-running-program).

## Pillar IV: the reversible wavelet and the range coder

`agm.pack` decorrelates a sequence of integers with a reversible integer
wavelet and codes the coefficients with an adaptive range coder. The
transform is exact, so `agm.unpack` gives the original sequence back.

```python
import agm

signal = [0, 3, 6, 9, 12, 15, 18, 21]
packed = agm.pack(signal)
agm.unpack(packed, 8) == signal        # True
```

Three parts make this work.

**The wavelet.** One level of the transform predicts the odd samples from
their even neighbours and then corrects the even samples from the odd
ones. Both steps are exact integer operations, so the transform is
bit-exact reversible. The levels are applied to the low half of the
signal, which is what makes a smooth signal cheap: the detail
coefficients of a smooth signal are nearly zero.

**The context model.** A coefficient is coded by its class - the number
of its significant bits - followed by its sign and its remaining bits.
The models are chosen by the class of the preceding coefficient, so a
coefficient that follows a large one is expected to be large too. This is
the heteroscedastic assumption the AGM codecs are built on.

**The range coder.** The coder is the one the AGM V2 codec uses: a
carryless coder with a 64-bit low register and adaptive coarse/fine
probability pairs. Keeping the same coder means the pillar primitive is
the same arithmetic the image codec already validates, rather than a
second implementation that has to be trusted on its own.

A smooth ramp of 4 000 samples takes about 1 400 bytes, roughly a third
of a byte per sample. A pseudo-random signal of the same length does not
compress, and round-trips unchanged.
