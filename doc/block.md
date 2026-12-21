# Block Expressions (Closures)

A block expression defines an anonymous function value (closure) that can be
stored in a typed variable or passed to a function.

## Syntax

```ns
// define a function / block type
type op_fn = (i32, i32) -> i32

// inferred parameter types
let add: op_fn = { a, b in
    return a + b
}

// explicit parameter types and optional return type
let mul: op_fn = { a: i32, b: i32 -> i32 in
    return a * b
}

// zero-argument block
let answer: () -> i32 = { in
    return 42
}

fn sub(a: i32, b: i32) i32 {
    return a - b
}

fn do_op(a: i32, b: i32, op: op_fn) i32 {
    return op(a, b)
}

fn main() {
    let ret_add = do_op(1, 2, add)
    let ret_sub = do_op(2, 1, sub)
    // trailing block syntax
    let ret_tri = do_op(3, 4) { a, b in
        return a * b
    }
    print(`1 + 2 = {ret_add}`)
    print(`2 - 1 = {ret_sub}`)
    print(`3 * 4 = {ret_tri}`)
}
```

## Parsing

When parsing a block expression (`src/ns_ast_expr.c`):

- Create a new block scope.
- Align parameter types with the expected function type from the call argument
  or the explicit type annotation on a `let` binding; explicit parameter type
  annotations and `-> ret` override/supply those types directly.
- Inspect every variable reference inside the block: parameters, locals, and
  globals resolve normally, while references to outer local variables are
  recorded in the block's capture list.

## Evaluation and Compilation

- **Captures:** Plain value captures (numbers, bools, structs) are copied into
  the block's capture record; `ref` bindings and reference-backed containers
  (arrays, dicts, sets, strings) share their underlying storage.
- **AST interpreter (`src/ns_vm_eval.c`):** A capturing block allocates its
  capture record on the VM eval stack and binds the block value directly. When
  a block is passed across a task boundary via `dispatch` (`src/ns_task.c`),
  its capture record is snapshotted onto the heap so it outlives the spawning
  scope.
- **SSA / native / `ns_cpu` (`src/ns_ssa.c`):** Function values lower to heap
  objects `{code_ptr, captures...}`. Blocks become `$bN(env, args...)` and
  named functions used as values get a `$vName` trampoline that ignores `env`
  (see [ssa.md](ssa.md)).
