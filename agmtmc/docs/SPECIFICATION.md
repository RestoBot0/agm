# The AGMtMC language

AGMtMC is the compiled/interpreted hybrid of the AGM project. A program
is written once and runs either on the bytecode machine (instant start) or
as a natively compiled program (peak speed). The two paths have the same
semantics; only the way the work is carried out differs.

This document is the language reference. It describes what a program means,
not how the machine implements it - the execution model is in
[SEMANTICS.md](SEMANTICS.md), the contract system in [CONTRACTS.md], and
the four mathematical pillars in [PILLARS.md](PILLARS.md).

## 1. Lexical structure

AGMtMC is **case sensitive**: `Value`, `value` and `VALUE` are three
different names.

### 1.1 Lines and blocks

A program is a sequence of logical lines. A line ends at a newline, unless
it is inside brackets or ends with a backslash:

```python
total = (1 +
         2 +
         3)
```

Blocks are introduced by a colon and are delimited by indentation:

```python
if x > 0:
    print("positive")
else:
    print("not positive")
```

The indentation of a block is the indentation of its first line. A block
that is not indented further than the statement that introduces it is an
error. Blank lines and lines that hold only a comment do not open a block.

### 1.2 Comments

A comment starts at `#` and runs to the end of the line.

### 1.3 Identifiers

An identifier starts with a letter or an underscore and continues with
letters, digits and underscores. It may not be a keyword.

### 1.4 Keywords

```
def  return  if  elif  else  while  for  in  break  continue
import  and  or  not  True  False  None
requires  ensures  assert  parallel  pass  global  is
```

`True`, `False` and `None` are the three literal values of the same name.

### 1.5 Numbers

Integers are written in decimal and may contain underscores as digit
separators (`1_000_000`). A number with a fraction or an exponent is a
float: `3.5`, `1e3`, `2.5e-3`.

Integer arithmetic is checked: an operation that would leave the range of a
64-bit signed integer raises an error instead of wrapping around.

### 1.6 Strings

Strings are written with single or double quotes and may span lines. The
escape sequences are `\n`, `\t`, `\r`, `\0`, `\\`, `\"` and `\'`.

Strings compare by content. `==` on two strings asks whether they are the
same text; `is` asks whether they are the same object.

## 2. Values and types

| Type    | Written as                | Notes                                  |
|---------|---------------------------|----------------------------------------|
| `None`  | `None`                    | the absence of a value                 |
| `bool`  | `True`, `False`           |                                         |
| `int`   | `42`                      | 64-bit, checked arithmetic             |
| `float` | `3.5`                     | IEEE double                            |
| `str`   | `"text"`                  | immutable, byte string                 |
| `bytes` | `agm.pack(...)`           | immutable, byte string                 |
| `list`  | `[1, 2, 3]`               | mutable, ordered                       |
| `dict`  | `{"a": 1}`                | mutable, insertion ordered             |
| `tuple` | `(1, 2)`                  | immutable, ordered                     |
| `func`  | `def`                     | a closure                              |
| `module`| `import math`             |                                         |

`type(x)` returns the name of the type as a string.

### 2.1 Truthiness

`None`, `False`, `0`, `0.0` and the empty string are false. Every other
value is true.

### 2.2 Equality and identity

`==` compares by value: numbers compare across `int` and `float`, strings
compare by content, lists and tuples compare element by element.

`is` compares by identity: it is true when both names refer to the same
object. `is` is the right test for `None`, for booleans and for checking
that a list was not copied.

### 2.3 Arithmetic

`+ - * / // % **` are the arithmetic operators. `/` always produces a
float; `//` rounds towards negative infinity; `%` takes the sign of the
divisor. `**` binds tighter than the other arithmetic operators and is
right associative, so `2 ** 3 ** 2` is `2 ** (3 ** 2)`.

Adding two strings concatenates them. Adding anything else to a string is
an error.

`*` repeats a list: `xs * 3` and `3 * xs` both build a list with three
copies of `xs`. Multiplying two lists is an error, because there is no
element-wise product; write the loop instead.

### 2.4 Names that were never given a value

Reading a name that no assignment has reached is an error, not `None`:

```
agmtmc: program.agmt: line 3: name 'total' is not defined
```

A name that is bound later in the program is still undefined when it is
read earlier, exactly as in Python.

## 3. Names and scopes

A program has one global scope. A `def` introduces a function scope. A
nested `def` introduces a closure that captures the names it uses from the
enclosing scopes.

* Reading a name that the current scope binds reads that binding.
* Assigning to a name that the current scope binds writes that binding.
* Assigning to a name that no scope binds creates a local of the current
  function, or a global at the top level of a program.
* A name that an enclosing function binds is captured: the closure and the
  enclosing function share one binding, so an assignment inside the closure
  is visible outside it.
* `global name` makes a name refer to the global binding inside a
  function.

```python
counter = 0

def bump():
    global counter
    counter = counter + 1
```

## 4. Expressions

```
or_expr   := and_expr ('or' and_expr)*
and_expr  := not_expr ('and' not_expr)*
not_expr  := 'not' not_expr | comparison
comparison:= sum (('=='|'!='|'<'|'<='|'>'|'>='|'in'|'not in'|'is'|'is not') sum)?
sum       := term (('+'|'-') term)*
term      := unary (('*'|'/'|'//'|'%') unary)*
unary     := ('-'|'not') unary | power
power     := postfix ['**' unary]
postfix   := primary ('.' name | '[' expr ']' | '(' args ')')*
primary   := literal | name | '(' expr ')' | list | dict | tuple | call
```

A conditional expression chooses between two values:

```python
label = "even" if n % 2 == 0 else "odd"
```

It binds looser than every binary operator.

### 4.1 Collections

```python
xs = [1, 2, 3]
d = {"a": 1, "b": 2}
t = (1, 2)
```

Indexing with a negative number counts from the end. `d["a"]` reads a key,
`d["a"] = 2` writes one, and `xs[0] = 9` writes an element.

`in` tests membership: `"a" in xs`, `"k" in d`. `not in` is its negation.

### 4.2 Builtins

```
print(...)   len(x)      range(stop)      range(start, stop[, step])
int(x)       float(x)    str(x)           bool(x)
abs(x)       min(...)    max(...)         sum(xs)
sorted(xs)   type(x)     isinstance(x, t) repr(x)
```

`min` and `max` take either several values or a single list.

## 5. Statements

### 5.1 Assignment

```python
x = 1
x += 1        # also -= *= /= %= **=
```

An assignment to `name[index]` or `name.attribute` writes through to the
collection.

### 5.2 Conditionals

```python
if a:
    ...
elif b:
    ...
else:
    ...
```

### 5.3 Loops

```python
for x in sequence:
    ...
    break
    continue

while condition:
    ...
```

`break` leaves the innermost loop, `continue` starts the next iteration.

### 5.4 Functions

```python
def name(parameters):
    ...
    return value
```

A function without a `return` returns `None`. Parameters may have default
values, which are evaluated when the `def` runs:

```python
def scaled(x, factor=2):
    return x * factor
```

The default values belong to the closure, so two closures made from the
same `def` may carry different defaults.

### 5.5 Assertions

```python
assert condition
assert condition, "message"
```

A false assertion stops the program with a non-zero exit status.

### 5.6 Imports

```python
import math
import agm
```

The modules that ship with the language are `math`, `time`, `rand` and
`agm`. See [PILLARS.md](PILLARS.md) for the `agm` module.

### 5.7 The reader

`agmtmc repl` starts a session on the bytecode machine.

* An expression shows its value, the way a reader is expected to.
* A block may be written over several lines; the reader asks for the
  next line with `...` until the block is finished.
* A name that was defined in an earlier line is still defined in a later
  one.
* A blank line ends the session.

### 5.8 Parallel loops

```python
results = parallel for item in sequence:
    work(item)
```

The body runs once per item, on several worker threads. The value of the
last expression of the body is the result of the iteration, and the
results are collected into a list that keeps the order of the sequence.

The body of a parallel loop has its own frame. A name that the body
assigns is local to the iteration and starts as a copy of the global of
the same name, so the body can read a value that was computed before the
loop without racing on it. A name that the body declares `global` is
shared by all the workers, and writing to it from more than one worker is
a race.

## 6. Contracts

A `def` may carry a precondition and a postcondition:

```python
def half(x):
    requires x >= 0
    ensures ret >= 0
    return x // 2
```

`requires` is checked before the body runs, `ensures` after it returns,
and `ret` is the returned value. A violation stops the program. The full
rules are in [CONTRACTS.md](CONTRACTS.md).

A function may carry several `requires` clauses and several `ensures`
clauses. Each clause is checked, and the clauses of one kind are
equivalent to a single clause that combines them with `and`; the first
one that does not hold is the one that is reported.

## 7. The `agm` module

```python
import agm

agm.grad(f, x)        # the partial derivatives of f at x
agm.pack(xs)          # a compressed, reversible encoding of a list of integers
agm.unpack(data, n)   # the list of n integers that pack produced
agm.stats()           # what the runtime measured
```

`agm.grad` returns a list with one entry per argument. `agm.pack` uses
the reversible wavelet and the adaptive range coder of Pillar IV.

`agm.stats()` returns a dictionary that describes the run so far:

| Key | What it holds |
|-----|---------------|
| `instructions` | the instructions the machine executed, workers included |
| `calls` | the calls the machine made |
| `seconds` | the wall-clock time of the run |
| `contracts` | whether the contracts are checked |
| `tier` | the tier the policy learner chose |
| `tier_name` | `"generic"` or `"specialised"` |
| `policy_measurements` | the measurements the policy learner took |
| `specialised_functions` | the functions that run specialised |
| `generic_cost` | the measured cost of the generic tier |
| `specialised_cost` | the measured cost of the specialised tier |

The instruction counter counts the work once: the workers of a
`parallel for` loop are counted once, so the serial and the parallel
form of the same work report the same number.

## 8. The `native` module

```python
import native

native.sum(xs)            # the sum of a list of numbers
native.mean(xs)           # the mean of a list of numbers
native.dot(a, b)          # the dot product of two lists of numbers
native.scale(xs, k)       # xs[i] = xs[i] * k, in place
native.scaled_add(a, b)   # a[i] = a[i] + b[i], in place
```

The `native` module is the offloading surface for library code. A
library such as NumPy or PyTorch is written in Python for its control
flow but reaches into a compiled backend -- C, C++, CUDA -- to do the
heavy numeric work. That compiled backend is the layer this module
replaces: the library's Python-level control flow runs unchanged inside
AGM, and where it would hand a buffer to its acceleration code it calls
one of these kernels instead. The kernel is a plain C function, so the
offloaded maths runs as native AGMtMC machine code rather than through
a foreign acceleration library. The library is not translated, not
rewritten, and not merely wrapped; only the call that would have gone
to C is redirected to the kernel.

The kernels are ordinary module functions, so they are reachable from
both tiers: the interpreter calls them through the module, and the
native tier calls the same C through the `agm_rt_*` entry points, which
is why the two tiers agree on every answer. `native.scale` and
`native.scaled_add` modify their first argument in place and return it,
the way a library's in-place kernel does, so the caller keeps its
buffer.

## 9. Reserved words and limits

The keywords in section 1.4 cannot be used as names. There are no other
reserved words.

* The call depth is limited to 400 frames.
* A parallel loop uses at most eight worker threads.
* `agm.pack` handles integers of 64 bits; the sample count travels in the
  header of the encoded stream.
