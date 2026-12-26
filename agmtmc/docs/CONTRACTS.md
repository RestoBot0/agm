# Contracts

A contract is an ordinary expression that states something about the
inputs or the output of a function. AGMtMC checks contracts at run time,
in the interpreter and in an ahead-of-time build alike.

```python
def half(x):
    requires x >= 0
    ensures ret >= 0
    return x // 2
```

`requires` is the precondition: it is checked before the body of the
function runs. `ensures` is the postcondition: it is checked after the
body returns, with `ret` bound to the returned value.

## 1. Where a contract goes

The contract clauses come first in the body of a `def`:

```python
def f(a, b):
    requires a > 0
    requires b > 0
    ensures ret > a
    return a + b
```

Several `requires` clauses are the same as one clause that combines them
with `and`. A function may have a precondition, a postcondition, both or
neither.

## 2. What a contract may mention

* The parameters of the function, by name.
* `ret`, in a postcondition: the value the function returned.
* A captured variable, in the contract of a closure:

  ```python
  def scaled_by(factor):
      requires factor > 0
      def scale(value):
          requires value >= 0
          ensures ret == value * factor
          return value * factor
      return scale
  ```

* Literals, and the operators of the language: arithmetic, comparison,
  `and`, `or`, `not`.

A contract may not call a function, index a collection, build a
collection or read an attribute. Those forms are rejected when the
contract is evaluated, with the line of the contract.

## 3. What happens when a contract fails

The program stops. The message names the clause:

```
agmtmc: program.agmt: line 12: contract violation: 'requires' failed
agmtmc: program.agmt: line 12: contract violation: 'ensures' failed
```

The exit status is 1 and nothing after the failure runs.

## 4. When contracts are checked

* A precondition is checked on every call, before the arguments are
  bound to the local slots of the frame.
* A postcondition is checked after the body returns, before the frame is
  unwound.
* A contract on a closure is checked when the closure is called, and it
  sees the captured bindings of that closure.

Contracts are checked in the bytecode machine and in the native program
alike: the native backend writes the check into the code of the
function, so a native program checks exactly the same clauses at
exactly the same moments. A precondition that does not hold is
reported at the line of the call that broke it, and a postcondition at
the line of the return that broke it, in both tiers.

## 5. The difference between a contract and a proof

A contract is a run-time check. It says that the property holds for
every call that actually happens, and it costs a little time on every
call. A proof obligation, in the sense of a compiler such as Rattle,
says that the property holds for every possible input, and it is
discharged once, before the program runs.

AGMtMC implements the first and not the second. When the documentation
says that a function is "checked", it means that the check runs at every
call, not that a proof exists.

## 6. Writing contracts that pay for themselves

A contract that mentions a parameter costs a comparison. A contract that
mentions several parameters costs several comparisons. The cost is
proportional to the size of the expression, and it is paid on every call,
so a contract on a function that is called in a tight loop is worth
measuring.

The contracts in the examples of this repository are deliberately small,
because the point of a contract is to be cheap enough to leave in.
