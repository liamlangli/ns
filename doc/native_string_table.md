# Native string table invariants

A native object refers to literals and source locations by zero-based ID. The
C constructor must install the same byte sequence and length at each ID. A
byte sequence includes any embedded NUL. Missing source locations use ID
`-1`. An empty literal has a regular ID and length zero.

## Identities and lookup

Let `S` be the ordered array of byte sequences, `H` the hash, and `C` the
index capacity. The invariant is that the occupied slots point one-to-one
to the indices of `S`, and that every `S[i]` is reachable by probing from
`H(S[i]) mod C` before any empty slot. The index never exceeds half capacity.
The argument assumes allocation succeeds and the capacity and IDs fit their
integer types.

The empty table satisfies the invariant. Assume it holds before a lookup or
insertion:

1. A matching byte sequence has the same hash and follows the same probe
   path, so lookup reaches its existing ID. Equality also compares the byte
   length and every byte, so a hash collision cannot return an unrelated ID.
2. Linear probing visits every slot in at most `C` steps. With at least one
   empty slot, an absent sequence reaches an empty slot. Inserting there
   keeps all existing probe paths reachable and maps the new slot to the
   newly appended ID. Growth before insertion keeps the load at most half.
3. Growth inserts each occupied slot into a fresh index by the same probe
   rule, with enough space for every existing entry. It carries the original
   IDs and leaves the ordered array untouched. This reestablishes the
   invariant for the new capacity.

By induction, every literal and present source location gets the ID of its
first occurrence in the instruction scan. The Mach-O (`src/ns_macho.c`) and
ELF (`src/ns_elf.c`) emitters pass those same ordered arrays to the C
constructor writer; the Windows COFF emitter (`src/ns_coff.c`) embeds them
directly in `.rdata`/`.data` with a `.CRT$XCU` initializer calling
`ns_rt_set_strtab`. The writer emits an explicit
length and three-digit octal escapes for nonprintable and non-ASCII bytes
that lack a named escape. A following digit cannot extend such an escape.
Escaped question marks also prevent C17 trigraph substitution, which occurs
before C decodes string literals.

The previous CLI deduplicated its constructor entries independently using
`strncmp`. For `"a\0b"` followed by `"a\0c"`, the native object used two
IDs while the constructor retained only the first entry. The generated
parity test checks byte-for-byte output across NUL suffixes, UTF-8 followed
by hex digits, and repeated literals. The old constructor also emitted
`??/n` verbatim, which a C17 compiler can interpret as a newline. The test
compiles the generated constructor with trigraph warnings promoted to errors.
