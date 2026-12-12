"""Optional SMT checks for the abstract updates in ns_vm_parse, ns_ssa and ns_json.

Run with Python and z3-solver. Assume successful allocations, representable
indices, stable names, and an initially well-formed list of distinct children.
These are local mathematical models, independent of the C memory model.
"""
from z3 import (And, Array, BitVecs, BoolSort, ForAll, If, Implies, Ints,
                IntSort, Not, Or, Solver, Store, ULT, unsat)


def prove(name, assumptions, claim):
    solver = Solver()
    solver.add(assumptions, Not(claim))
    if solver.check() != unsat:
        raise AssertionError((name, solver.sexpr(), solver.check()))
    print("proved", name)


# With one entry per prior symbol at most, a vacancy always exists.
used, prior, count, capacity = Ints("used prior count capacity")
prove("vacancy before insertion", And(0 <= used, used <= prior, prior < count,
                                      capacity >= 2 * count), used < capacity)
# Any vacant slot is reachable in fewer than capacity linear probes.
start, vacant, mask = BitVecs("start vacant mask", 64)
distance = (vacant - start) & mask
prove("masked probe reaches vacancy",
      And(mask & (mask + 1) == 0, mask + 1 != 0, start & mask == start,
          vacant & mask == vacant),
      And(ULT(distance, mask + 1), (start + distance) & mask == vacant))

# Induction step for the first matching symbol in each AST bucket.
# Zero denotes no match. Indices stored in the bucket are one-based.
bucket, index, j = Ints("bucket index j")
matches = Array("matches", IntSort(), BoolSort())


def first_match(slot, length):
    return And(0 <= slot, slot <= length, Implies(slot > 0, matches[slot - 1]),
               ForAll(j, Implies(And(0 <= j, j < length, matches[j]),
                                 And(slot > 0, slot <= j + 1))))


prove("empty definition index", True, first_match(0, 0))
next_slot = If(And(bucket == 0, matches[index]), index + 1, bucket)
prove("first matching definition wins", first_match(bucket, index),
      first_match(next_slot, index + 1))

# Appending an unattached node changes only the last edge of a nonempty list.
head, tail, child, other = Ints("head tail child other")
links = Array("links", IntSort(), IntSort())
updated = If(tail == 0, links, Store(links, tail, child))
new_head = If(tail == 0, child, head)
prove("append preserves prefix and terminates at new tail",
      And(Or(And(head == 0, tail == 0), And(head > 0, tail > 0, links[tail] == 0)),
          child > 0, child != tail, links[child] == 0),
      And(new_head > 0, updated[child] == 0,
          Implies(head == 0, new_head == child),
          Implies(head != 0, And(new_head == head, updated[tail] == child)),
          Implies(other != tail, updated[other] == links[other])))
