Nano Script expression operators, from lowest to highest binding (matching the
operator token order in `include/ns_type.h` and `src/ns_ast_expr.c`). Binary
operators are left-associative; the prefix unary operators bind tighter than
any binary operator and may be stacked (`!!a`, `- -a`).

```ns
// assignment (lowest; compound assignment binds as loosely as =)
a = b
a += b   a -= b   a *= b   a /= b   a %= b
a &= b   a |= b   a ^= b   a <<= b  a >>= b

// logical (result: bool; || and && share one precedence level)
a || b            // or
a && b            // and

// equality (result: bool)
a == b   a != b   // also === / !== spellings

// relational (result: bool; binds tighter than == / !=)
a < b    a <= b   a > b    a >= b   // numbers, and strings (lexicographic)

// shifts (integers; binds looser than + / -)
a << b   a >> b

// additive
a + b    a - b            // + also concatenates strings

// multiplicative
a * b    a / b    a % b   // % is fmod for floats

// bitwise (integers; binds tighter than arithmetic and shifts)
a & b    a | b    a ^ b

// postfix / cast
a as T            // explicit cast or union narrowing
f(x)   a[i]   s.f

// prefix unary
-a        // arithmetic negation (numbers)
!a        // logical not (bool -> bool)
~a        // bitwise not / complement (integers -> same integer type)
ref a     // take a reference (see ref.md)
await a   // await a task handle (see async_and_task.md)
```

Unary operators accept a bare operand, a call/index/member operand, or a
parenthesised sub-expression, so all of these parse:

```ns
let ok = !ready()          // call operand
let hidden = !panel.open   // member operand
let outside = !(x == y)    // parenthesised compound operand
let neg = -(a + b)          // arithmetic negation of a group
let flip = !!enabled       // double negation
```

`!` requires a `bool` operand and yields a `bool`. Booleans are read through
their storage, so negating a variable (`!flag`) and negating a literal
comparison (`!(1 == 2)`) behave identically.

`~` requires an integer operand (`i8`..`u64`) and yields the same type; it is
rejected on `bool` and float operands. It composes with the other bitwise
operators, e.g. `x & ~mask` clears the bits of `mask`.
