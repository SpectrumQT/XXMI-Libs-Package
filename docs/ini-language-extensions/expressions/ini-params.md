# Indexed IniParams

IniParams are stored as rows of four floats in `x, y, z, w` order. `param[index]` counts individual floats across rows. `x[index]`, `y[index]`, `z[index]` and `w[index]` count rows and select one component. The existing names still work. For example, `param[5]`, `y[1]` and `y1` address the same value.

```ini
[Constants]
global $object_row = 1
global $weight = 0.5
global $weight_index = 5
global $previous
global $default_weight = 1
param[0:5] = 0

[CommandListUpdateWeights]
y[$object_row] = $weight
$previous = param[$weight_index]
x[2:4] = $default_weight
```

On the left of an assignment, `[first:last]` fills both endpoints and every index between them with the result of one evaluation. `param[0:5]` fills `x0` through `y1` in two rows. `x[2:4]` fills `x2`, `x3` and `x4`. In expressions, use a single index to read a value.

A range of [pool variables](../pools/variables.md) as the whole right hand side copies one value to each index:

```ini
param[208:223] = $PoolFoo[0:15]
```

Here `param[208]` gets `$PoolFoo[0]` and `param[223]` gets `$PoolFoo[15]`, which fills `x52` through `w55`. The pool bounds are element indices on every pool type and wrap like `$PoolFoo[-1]`. If the pool range is reversed, is larger than the pool, has a NaN bound or a bound with a magnitude of 2^24 or more, or differs in size from the IniParam range, nothing is written and every run logs a warning. Compound operators and single index targets do not accept a pool variable range.

Compound operators work on indexed targets. `x[1] += 2` adds to one element, and `param[0:5] *= 2` evaluates the right hand side once and applies the operator to each element of the range.

Literal indices and bounds reserve their rows when the INI loads. To use runtime indices or bounds, reserve enough rows with a literal assignment, as in `[Constants]` above. Nonnegative fractional indices truncate to integers. Out-of-bounds IniParam indices and reversed IniParam ranges log a warning once and skip the entire write. An out-of-bounds read logs a warning once and evaluates to zero. If it occurs while evaluating an IniParam assignment, the write is skipped.
