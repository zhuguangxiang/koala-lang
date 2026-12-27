
# Koala Language Manual

Koala is a small, safe, efficient and modern programming language targeting application development,
high-performance computing and AI operator development. It combines the fluency of Python with
static, compile-time-enforced typing, and its whole design traces back to three supreme principles:

1. **Python inside a static language** — the semantic intuition follows Python (insertion-ordered
   dicts, dunder protocols, convenience methods), while static strong typing guards everything at
   compile time.
2. **Nothing hidden** — zero dark corners for the user: builtin types are declared in plain standard
   library sources, compiler behavior is visible in the generated tables, and every intermediate
   stage of the compiler can be dumped and inspected.
3. **Simplicity is mandatory** — simplicity constrains both the API surface and the compiler
   implementation; no hidden mechanism is ever introduced for superficial uniformity.

From these principles follow a number of advanced features that most languages do not offer:

- **Zero boxing with a universal `any` and generics.** Values enter the universal `any` type and
  generic containers without any boxing or identity change — a combination usually considered
  mutually exclusive. There is no autoboxing, no `Integer`-cache traps, no struct boxing.
- **Semi-automatic memory management.** Deterministic release is the main channel — explicit `free`
  plus `free` inserted by the compiler where lifetimes are obvious — with a collector kept as a
  safety valve. Deterministic *and* low-ceremony: Rust's ownership rituals and Go's stop-the-world
  nondeterminism are both avoided.
- **FFI without `unsafe`.** A `link` declaration plus `@native` functions is all there is; the
  compiler bridges the call, and objects allocated on the C side are managed by the same memory
  machinery as Koala objects. No handle tables, no manual reference counting, no marshaling.
- **Static interface dispatch, no lookup.** Interface tables (intf-tables) are built at compile
  time, so a trait call is one O(1) slot call and a class method call is a plain direct call.
  Partial trait implementation is allowed: unimplemented methods are filled with a placeholder and
  panic only if actually called.
- **Automatic root contracts.** Every class automatically conforms to `Equatable` / `Hashable` /
  `Printable` with identity defaults, while the root type `any` stays empty. This dissolves Java's
  `equals(Object)` problems — no type erasure, no `instanceof` boilerplate, no binding to a god
  class.
- **Operators as syntax hooks.** Implementing `__add__` grants `a + b` with no declaration
  ceremony, and operator dunders can never be called by name — the syntax is the only entry point.
  The traits `Arithmetic[T]` / `BitwiseOperators[T]` exist purely as generic constraints.
- **Errors are eliminated by design.** Expected failures are return values (C style); unexpected
  failures are panics — unrecoverable and uncatchable, a signal that the code must be fixed. No
  exceptions, no try/catch, no defer.
- **Null safety without ceremony.** There is no null in the language; optionality is expressed with
  `T?`, narrowed automatically in branches, and unwrapped with `if let` / `while let` /
  `let-else` at zero runtime cost.
- **Classes are always final.** No class inheritance exists; traits serve as interfaces, and trait
  inheritance is composition in essence.
- **Safe integer overflow.** Overflow is defined behavior under trap/wrap policies — never
  undefined behavior.

## Contents

- [Hello World](#hello-world)
- [Basics](#basics)
  - [Constants and Variables](#constants-and-variables)
  - [Comments and Doc Comments](#comments-and-doc-comments)
  - [Integers](#integers)
  - [Floating-Point Numbers](#floating-point-numbers)
  - [Integer Conversions](#integer-conversions)
  - [Integer-Floating-Point Conversions](#integer-floating-point-conversions)
  - [Booleans](#booleans)
  - [Tuples and Variadic Types](#tuples-and-variadic-types)
  - [Null Safety](#null-safety)
  - [Union Types](#union-types)
- [Strings and Characters](#strings-and-characters)
- [Containers](#containers)
- [Branching and Loops](#branching-and-loops)
- [Functions](#functions)
- [Classes and Interfaces](#classes-and-interfaces)
- [Generics](#generics)
  - [Invariance](#invariance)
  - [Inferring Type Arguments](#inferring-type-arguments)
  - [Generic Methods](#generic-methods)
  - [Instantiating Generic Functions](#instantiating-generic-functions)
- [Operator Overloading](#operator-overloading)
- [Error Handling](#error-handling)
- [Memory Management](#memory-management)
- [Package Management](#package-management)
- [Native Extensions](#native-extensions)

## Hello World

A Koala program may define a `main` function. The classic hello world looks like this:

```kl
func main() {
    print("hello, world")
}
```

Compile a source file with the command below; it produces a bytecode file with the `.klc` suffix:

```bash
koala -c hello.kl
```

Run a `.kl` source file directly:

```bash
koala hello.kl
```

Or run a compiled `.klc` bytecode file:

```bash
koala hello.klc
```

`koala` is the driver: it runs the compiler `koalac` on a `.kl` source and then executes the
result, and `koala -c` stops after compiling. `koalac` can also be called directly, which is what
the compiler's own tests do.

## Basics

Koala provides a rich set of basic data types — integers, floating-point numbers, booleans and
strings — as well as container types such as list, tuple, dict, set and range.

### Constants and Variables

Variables are declared with `let` (immutable binding) or `var` (mutable binding):

```kl
let name = "koala"      // type inferred as str, cannot be reassigned
var count = 0           // type inferred as int, can be reassigned
count = count + 1
```

An explicit type annotation may be given; the initializer must match it:

```kl
var total int = 0
let msg str? = nil
```

Local variables inside functions follow the same rules:

```kl
func foo(n int) {
    var i = 0
    while i < n {
        print(i)
        i += 1
    }
}
```

Every variable must be definitely assigned before it is read; the compiler rejects uses of
uninitialized values. There is no uninitialized-state undefined behavior.

Type inference works wherever an initializer or a context provides enough information: parameter
types may be omitted when a default value pins them down, and generic type arguments are inferred
from the call site (see [Generics](#generics)).

### Comments and Doc Comments

Line comments start with `//`, block comments are written `/* ... */`:

```kl
// a line comment
/* a block comment,
   spanning several lines */
```

Documentation comments use the Rust style `///`. They are bound to the declaration that immediately
follows them (a blank line breaks the binding) and are extracted by the documentation tool
`tools/kl-doc.py`:

```kl
/// Return the larger of two values.
///
/// Example:
///     print(max(3, 4))
func max(a int, b int) int {
    if a >= b { return a }
    return b
}
```

The first line is a summary written in the third person and verb-first. Label lines such as
`Example:`, `Note:`, `Precondition:`, `Panics:` and `See:` receive special rendering.

### Integers

The integer family is:

| Type | Description |
|------|-------------|
| `int` | machine-word signed integer (alias of `int64`) |
| `int8`, `int16`, `int32`, `int64` | signed integers of 8/16/32/64 bits |
| `uint8`, `uint16`, `uint32`, `uint64` | unsigned integers of 8/16/32/64 bits |

Integer literals are written in decimal, binary, octal or hexadecimal, and negative literals are
supported. A literal is `int` (int64) by default, whatever base it is written in. It only becomes
`uint64` when its value does not fit into int64, and a negative literal below INT64_MIN is rejected:

```kl
let a = 100                // int (int64)
let b = 0xFF               // int (int64), value 255
let c = 0b1010             // int (int64), value 10
let d = 0o17               // int (int64), value 15
let e = 0xFFFFFFFFFFFFFFFF  // uint64, does not fit into int64
let f int8 = -128          // narrow literal accepted at initialization
```

A sign is not part of the literal token: `-1` is the unary `-` operator folded back into the
literal `1` at parse time, so it keeps the literal typing rules above. A binary `+`/`-` therefore
needs no space before the next number (`1+1`, `s[i+1:]`). A method call binds tighter than the
sign: write `(-1).to_str()`, because `-1.to_str()` means `-(1.to_str())` and negating a string is
a type error.

When a literal appears where a type is expected, that type wins: the value is checked against the
target range, and a non-decimal literal is read as a bit pattern, so `0xFF` is -1 when it is
initialized as an `int8`.

Narrow integer types store a value at a smaller width. Nothing is promoted behind the scenes: the
classes in `std/builtin/number.kl` declare what each operator takes and returns, and an operator is
a method of its left operand:

| Left operand | Right operand | Arithmetic result |
| --- | --- | --- |
| `int8`, `int16`, `int32`, `uint8`, `uint16`, `uint32`, `int64` | up to `int64`, or a literal | `int64` |
| `uint64` | `uint8`, `uint16`, `uint32`, `uint64`, or a literal | `uint64` |

```kl
let a = int8(100)
let b = uint8(2)

let c = a + b           // int64, value 102
let d = b - uint8(3)    // int64, value -1
let e = uint64(5) + b   // uint64, value 7
let f = a < b           // false, both are compared as int64

let g = b + uint64(5)            // error: uint64 does not fit the int64 parameter
let h = int64(1) + uint64(1)     // error: int64 and uint64 cannot mix
let i int8 = a + b               // error: the int64 result does not narrow implicitly

var j = int8(1)
j += 1                           // error, for the same reason
```

Integer overflow is safe by definition. The implementation provides trap and wrap overflow
policies, controlled at the compiler/VM level; literal values that do not fit the annotated type are
rejected at compile time:

```kl
let x int8 = 300    // compile-time error: overflows 'int8' range
```

### Floating-Point Numbers

The floating-point family is `float16`, `float32` and `float64`; `float` is an alias of `float64`:

```kl
let pi = 3.14159     // float (float64)
let eps float32 = 0.001
```

The narrow float types work the same way: `float16`, `float32` and `bfloat16` declare their
operators with `float64` parameters and `float64` results. Floating-point overflow behavior is
likewise a defined trap/wrap policy, not undefined behavior.

### Integer Conversions

Conversions between integer types are explicit and use constructor-call syntax. Narrowing always
requires an explicit conversion:

```kl
func wrap(n int) int8 { return int8(n)        // explicit narrowing conversion }

func widen(n int16) uint32 { return uint32(n)      // explicit conversion between integer types }
```

Widening is implicit where a wider type is expected: between integer widths of the same sign, from
an unsigned type to a wider signed type, and to a wider float type. A widened value keeps its own
type at run time, and the VM works with it by value: an `int8` appended to a `list[int64]` has
`typeof` `int8`, and it still adds, compares and hashes as the number it is. `is` follows the
declared type of a number variable; on an `any` it sees the type at run time.

Conversions that lose information are checked: converting a value that does not fit the target range
produces a runtime panic (for example, casting `300` to `int8`).

### Integer-Floating-Point Conversions

Conversions between integers and floating-point numbers are always explicit:

```kl
let n = int(3.9)        // float -> int
let f = float(42)       // int -> float
let g = float32(2.5)    // to a narrower float type
```

No silent precision loss happens through implicit conversion: the programmer states the intent, the
compiler checks the rest.

### Booleans

The boolean type is `bool` with the two values `true` and `false`. Boolean operators are `&&`,
`||` and `!`, with short-circuit evaluation; comparison operators produce `bool`:

```kl
let ok = a > 0 && b < 10
let flag = !ok || c == 0
```

A `bool` value is also what `if` and `while` conditions expect.

There is no implicit conversion between `bool` and integers, and the integer constructors do not
take a `bool`. `b.to_int()` gives `1` or `0` (an `int`), e.g. for a C flag argument; other widths
convert from it, `uint8(b.to_int())`.

### Tuples and Variadic Types

Tuples are written with parentheses and may mix element types:

```kl
let t = (1, "a", true)
let pair = (6, 7)
```

Tuple types appear in signatures both for parameters and for multiple return values:

```kl
func foo(x int, y int, z (int, int)) (int, int, int, int, (int, int)) {
    return (x, y, x + y, x - y, (x * y, x / y))
}
```

**Destructuring.** A tuple can be unpacked into one variable per element with `let` or `var`;
`_` skips an element:

```kl
func divmod(a int, b int) (int, int) {
    return (a / b, a % b)
}

let (q, r) = divmod(17, 5)       // q is int, r is int
var (n, s) = (1, "x")            // both mutable
let (first, _) = divmod(17, 5)   // the second element is skipped
```

The types come from the tuple. A name may carry a type when the element needs one, such as `nil`
or a narrow literal; it is the expected type of that element, as in a plain `let`:

```kl
let (a int8, b uint8) = (1, 200)
let (x, y int?) = (1, nil)
```

The value must be a tuple with as many elements as there are names, the names must be distinct,
and at least two names are required; all of this is checked at compile time. Destructuring is
available for local variables only.

Variadic arguments are declared with `...` after the parameter name. Inside the function the
collected arguments behave as a tuple:

```kl
func log(msgs ..., sep = ' ') {
    // msgs is a tuple of all collected arguments
}
```

The `print` builtin is the canonical example: `print(objs ..., sep = ' ', end = '\n')`.

### Null Safety

Koala is null-safe: there is no null pointer at the type level. A value that may be absent is
declared with a trailing `?` on its type, such as `int?` or `str?`. The empty value is written
`nil`:

```kl
let v int? = 100
let empty str? = nil
```

**Automatic unwrapping.** A `T?` value can be compared against `nil` directly; inside the branch
where the value is known to be present, it is used as the unwrapped type automatically — no
explicit unwrap needed:

```kl
func show(msg str?) {
    if msg == nil {
        print("no message")
    } else {
        // msg is narrowed from str? to str here
        print(len(msg))
        print(msg)
    }
}
```

The same narrowing works with `!=`:

```kl
func first_char(msg str?) {
    if msg != nil {
        // msg is str inside this branch
        print(msg[0])
    }
}
```

An `if` expression narrows its branches the same way (see [Branching and Loops](#branching-and-loops)):

```kl
func size(msg str?) int = if msg == nil { 0 } else { msg.len() }
```

**`if let`.** `if let` binds the unwrapped value to a new name for the branch; the binding has
type `T` and costs nothing at runtime:

```kl
func foo(v int?) int {
    if let x = v {
        return x
    } else {
        return 0
    }
}

func double_or_default(v int?, d int) int {
    if let x = v {
        return x * 2
    }
    return d
}
```

**`while let`.** `while let` unwraps repeatedly until the value becomes `nil`, which makes it
the idiomatic way to walk nullable chains such as linked-list nodes:

```kl
class ListNode {
    let value int
    var next ListNode?

    func __init__(_value int) {
        value = _value
        next = nil
    }
}

func find_tail(head ListNode?) ListNode? {
    if head == nil {
        return nil
    }
    var curr = head
    // next has type ListNode inside the loop body
    while let next = curr.next {
        curr = next
    }
    return curr
}
```

**`let-else`.** `let v = expr else { ... }` unwraps a `T?` value for the rest of the enclosing
scope: if `expr` is `nil` the `else` block runs, otherwise `v` has type `T` from the next statement
on. It is the early-exit counterpart of `if let`, and keeps the main path unindented:

```kl
func find(key str) int? { ... }

func lookup(key str) int {
    let v = find(key) else { return -1 }
    return v + 1                  // v is int here
}

func sum_found(keys list[str]) int {
    var total = 0
    for k in keys {
        let v int? = find(k) else {
            print("missing", k)
            continue
        }
        total += v
    }
    return total
}
```

Three rules apply, all checked at compile time:

- The `else` block must exit the current scope — end with `return`, `break`, `continue`,
  `panic(...)` or `unreachable()`. A block that can fall through is an error, because `v` would then be `nil` while
  typed `T`.
- `expr` must be optional; `let v = 42 else { ... }` is an error.
- A single name is bound with `let` only (no `var v = ... else`). To bind several names, use the
  tuple form below.

A type annotation, when given, is the optional type itself (`let v int? = ... else { ... }`); `v`
is narrowed to `int` after the statement. `let-else` costs nothing at runtime — it is the same
`if v == nil { ... }` early-exit narrowing described above.

**Tuple `let-else`.** `let (a, b) = expr else { ... }` (or `var (a, b) = ...`) combines `let-else`
with tuple destructuring: `expr` must be an optional tuple `(T1, T2, ...)?`. If it is `nil` the
`else` block runs and must exit, as above; otherwise the tuple is destructured exactly like
`let (a, b) = t` — `_` skips a field, a name may give its type, and the number of names must match
the size of the tuple. The names are not visible inside the `else` block.

```kl
func split_host_port(url str) (str, int)? { ... }

func connect(url str) str? {
    let (host, port) = split_host_port(url) else { return nil }
    return host + ":" + str(port)
}
```

**Member access requires an unwrapped value.** A `T?` value cannot be used with the plain dot
operator — accessing a field or calling a method on it is a compile error:

```kl
class Box {
    var value int = 0

    func get() int {
        return value
    }
}

let b Box? = Box()

let v1 = b.get()     // compile error: optional cannot use dot operator.
```

Force-unwrapping with `!` followed by `.` calls directly:

```kl
let v3 = b!.get()    // OK, v3 has type int; panics if b is nil
```

Optional chaining `?.` (`b?.get()`, passing `nil` through as an optional result) is **not
supported yet**: it is reserved in the grammar but reports "'?.' is not supported yet, use
'if let' or '!.'." Use `!.` when the value is known to be present, or narrow it first.

Narrowing first works too — inside the branch the value is already unwrapped:

```kl
if let x = b {
    print(x.get())   // x is Box here
}
```

The postfix `!` forces an unwrap where the caller knows the value is present; forcing a `nil`
value panics:

```kl
func must(v int?) int {
    return v!
}
```

The `??` operator coalesces: `a ?? b` yields `a` when `a` is non-nil and otherwise `b`. The
left operand is evaluated exactly once, the right operand only when the left is `nil`:

```kl
func name_of(u User?) str {
    if let v = u {
        return v.name ?? "anon"   // "anon" when u.name is nil
    }
    return "anon"
}

let limit int? = nil
let timeout = limit ?? 30         // int; the default is evaluated lazily
```

`T? ?? T` has the unwrapped type `T`; when both operands stay optional (`T? ?? U?`) the result
is optional again, so `??` chains: `a ?? b ?? c`. A `nil` operand is folded at compile time —
`nil ?? x` is `x` and `x ?? nil` is `x`.

### Union Types

A union type `A | B` lets a value be one of several concrete types. It is the sanctioned way to
accept heterogeneous inputs without overloading or `any`:

```kl
pub func __init__(s str | bytes) {}                          // str accepts bytes too
pub func open(path_or_fd str | int, mode = "r") File? {}     // a path or an open descriptor
```

Every member of a union must be a final class — traits are never allowed as union members. Since
all Koala classes are final by construction, the constraint is naturally satisfiable; it simply
keeps unions concrete and statically checkable.

| Member | Allowed |
| --- | --- |
| a class: `int`, `str`, `Dog` | yes |
| a generic class: `Box[int]`, `list[str]`, `Box[int?]` | yes |
| a generic class of a type parameter: `Box[T]`, `list[T]` | yes |
| a tuple: `(int, str)` | yes |
| a trait, an enum, `any` | no |
| a type parameter itself: `T` | no |
| an optional: `int?` | no — make the whole union optional: `(int \| str)?` |
| a union, a function type | no |

A member that uses a type parameter takes it from its owner. In a method the class's (or the
trait's) type parameter is bound by the instance; in a generic function it is inferred from the
member the argument is:

```kl
class Tensor[T] {
    func add(rhs Tensor[T] | float64) Tensor[T] { ... }   // on Tensor[float32]: Tensor[float32] | float64
}

func kind[T](x Box[T] | int) str { ... }
kind(Box("a"))      // T is str
kind(3)             // error: cannot infer type parameter 'T', write kind[str](3)
```

A union is written as a parameter type only: not as a variable, field, return or type argument
type.

A union-typed value must be narrowed before use: comparing values of different static types
(such as `1 == "abc"`) is a compile error, and the value must be narrowed to a member type before
its type-specific operations become available.

A literal narrows to the first union member that can hold it, so union-typed parameters accept
literals directly. `bytes.__contains__` takes `uint8 | bytes`, which makes all three of
`97 in bs`, `'a' in bs` and `b"bc" in bs` well typed — the integer and char literal become the
`uint8` member — while `300 in bs` is rejected at compile time, because no integer member can hold
it. The check is therefore static: bytes never truncate a value that is out of range.


## Strings and Characters

The string type is `str` — an immutable sequence of UTF-8 characters. String literals use single or
double quotes:

```kl
let s1 = "hello world"
let s2 = 'koala'
```

Strings support length, indexing and searching:

```kl
let s = str("hello world")
print(len(s))            // 11
print(s[0])              // first character
print(s.find("world"))   // position of a substring
```

A `str` counts, indexes and slices by character (Unicode code point), as Python does:
`"你好".len()` is 2, `s[i]` is the i-th character as a one-character `str`, `for c in s` yields one
character per step, and `s[a:b]`, the positions taken and returned by `index`, `rindex` and
`count`, the offsets of `koala/re` and the widths of `format` are all in characters. The text is
stored as UTF-8: `s.to_bytes()` gives the bytes, and its `len()` is the size in bytes. A `str`
made from invalid UTF-8, as by `bytes.to_str()` on data read from a file or a socket, has U+FFFD
in place of each invalid byte, so every `str` is valid UTF-8. `bytes.to_str()` decodes the entire
byte sequence, including NULs; it is lossy for invalid UTF-8. Keep binary data as `bytes`.

On an all-ASCII `str`, `s[i]` is direct. On other text it starts from the last index used, so
walking a string forward or backward costs O(1) per step, and a random index scans at most 64
characters from a checkpoint.

Strings are values of the `str` class declared in the standard library itself — like every builtin
type, it has no hidden compiler magic and its full API is visible in `libs/std/builtin/str.kl`.

## Containers

Koala ships the usual container family, all declared in the standard library:

| Type | Description |
|------|-------------|
| `list` | dynamic array |
| `tuple` | immutable fixed-size sequence |
| `dict` | hash map preserving insertion order |
| `hashset` / `TreeSet` | sets with algebra operations |
| `range` | integer interval, used heavily by `for` |
| `bytes` | fixed-length byte array |
| `ByteBuf` | mutable byte buffer |

List literals and generic instantiation:

```kl
let nums = [1, 2, 3]
let more list[int] = list[int]()
```

`dict` literals are written `{key: value}` and preserve insertion order, just like Python:

```kl
let m = {1: 2, 3: 4}
```

A literal's element type comes from its elements: `[1, 2]` is a `list[int]`, `[1, "s"]` a
`list[any]`, and a `nil` element makes the element type optional, so `[1, nil]` is a
`list[int?]` and `[nil]` a `list[any?]`. Where a list or dict type is expected, a literal whose
elements fit it takes that type instead, nested literals included:

```kl
func run(sql str, params list[any?]) {}
func run_many(sql str, rows list[list[any?]]) {}

run("insert into t values (?, ?)", ["ann", 30])   // a list[any?], not a list[any]
run_many("insert into t values (?)", [["a"], [nil]])
let named dict[str, any?] = {"id": 1}

let values = ["ann", 30]                            // a list[any]: a variable keeps its type
run("...", values)                                  // error: list[any] is not list[any?]
```

Containers are indexed and sliced with the usual syntax; slicing bounds follow the half-open
`[start, end)` convention:

```kl
let head = nums[0]
```

Iterating containers is covered in [Branching and Loops](#branching-and-loops): `for` accepts ranges, tuples, lists,
dicts and anything implementing the iterator protocol.

## Branching and Loops

Conditions use the C-family keywords; braces are mandatory:

```kl
if a > b {
    print(a)
} else if a == b {
    print("equal")
} else {
    print(b)
}
```

A line break ends a statement after a name, a literal, `)`, `]`, `}` and a few keywords, as if a
`;` were written. Two exceptions keep short code readable:

- `else` may start a new line after the `}` of its `if`, with only spaces, blank lines and
  comments between them:

  ```kl
  if i > 1 { print("i > 1") }
  else if i == 1 { print("i == 1") }
  else { print("i < 1") }
  ```

- the `;` of the last statement before a `}` may be left out, so a block fits on one line:

  ```kl
  loop {
      if ln.len() == 0 { i += 1; continue }
  }
  ```

**`if` as a value.** Koala has no `?:` operator. Instead, `if ... else ...` gives a value where a
single value is expected: a `let` / `var` initializer, the right side of `=` or of a compound
assignment (`+=`, `-=`, ...), after `return`, and as a `= expr` function body:

```kl
let sign = if n < 0 { -1 } else if n == 0 { 0 } else { 1 }
var label str = if ok { "yes" } else { "no" }
label = if done { "done" } else { label }
total += if big { 10 } else { 1 }
func abs(n int) int = if n < 0 { -n } else { n }
func name(n int) str {
    return if n == 1 { "one" } else { "many" }
}
```

- `else` is required, so every path has a value. Each branch holds one expression, which may be
  another `if` expression; `else if` is the same as `else { if ... }`.
- With a declared type (a typed `let` / `var`, `return`, a function body) each branch must fit
  it: `let f Fly = if c { Bird() } else { Plane() }`. Without one, the branches must have the same
  type, or `T` and `nil` (giving `T?`), or one must fit the other (`T` and `T?` give `T?`).
- Only the taken branch is evaluated.
- The condition narrows the branches as in an `if` statement: with `v == nil` / `v != nil` on a
  `T?` variable, `v` is `T` in the branch where it is present (`if v == nil { 0 } else { v.len() }`),
  and `x is T` narrows `x` to `T`. The narrowing stays inside the branch; only a single comparison
  narrows, not one combined with `&&` / `||`.
- It is not allowed inside other expressions (`print(if ...)`, `1 + if ...`): bind it with `let`
  first. `else` may start a new line, as above.

Loops come in two forms. `while` repeats on a condition, and `while let` repeats on a `T?` value:

```kl
var i = 0
while i < n {
    i += 1
}

while let x = next_node {
    // x has the unwrapped type here
}
```

`for` iterates ranges, containers and iterators. A `range` loop is compiled directly into loop
code — no range object and no iterator dispatch are created on this hot path:

```kl
for i in range(0, 10) {
    if (i % 2 == 0) { print(i) }
}

for i in range(n) {
    // range(n) is completed by the compiler to range(0, n)
}
```

`for` also iterates user types through the iterator protocol (`iter()` / `has_next()` /
`next_strict()`). Loop bodies may use `break` and `continue`.

**Unpacking tuple elements.** When the elements are tuples, `for` binds one variable per field.
The parentheses are optional, as in Python:

```kl
let pairs = [(1, "a"), (2, "b")]
for (n, s) in pairs {        // n is int, s is str
    print(n, s)
}
for n, s in pairs {          // same loop, without parentheses
    print(s, n)
}

let d = {"x": 1, "y": 2}
for (k, v) in d.items() {    // dict items are (K, V) tuples
    print(k, v)
}
```

The element type must be a tuple with exactly as many fields as there are variables, and the names
must be distinct; both are checked at compile time. Each tuple field is read once per iteration,
straight into its variable.

**`_` placeholder.** `_` skips a value without binding a name. It works for a single loop variable
and inside a tuple, and may appear any number of times:

```kl
for _ in range(3) {          // repeat three times
    print("hi")
}
for (_, v) in d.items() {    // values only
    print(v)
}
```

`_` costs nothing: no variable is created and the skipped field is never read. Over an iterator,
`for _ in it` still advances the iterator once per iteration.

Loop variables carry no type annotation — `for (k str, v int) in m` is not valid syntax. Their types
always come from the iterable, as in Python, Go and Rust.

Iteration combinators live in the `std/itertools` package (import them explicitly):

```kl
from "std/itertools" import enumerate, zip, filter, take

for (i, x) in enumerate([10, 20, 30]) {   // (0, 10), (1, 20), (2, 30)
    print(i, x)
}
for (x, y) in zip([1, 2, 3], "ab") {      // (1, "a"), (2, "b") — stops at the shorter
    print(x, y)
}
```

| Function | Result |
|---|---|
| `enumerate(obj)` | `(index, element)` pairs, numbered from 0 |
| `zip(a, b)` | `(left, right)` pairs, stops at the shorter |
| `map(obj, fn)` | `fn` applied to each element (element type may change) |
| `flat_map(obj, fn)` | `fn` (returning `Iterable[U]`) applied to each element, results flattened |
| `filter(obj, pred)` | elements satisfying `pred` |
| `take_while(obj, pred)` | leading elements while `pred` holds; stops at the first failure |
| `take(obj, n)` | first `n` elements |
| `skip(obj, n)` | elements after the first `n` |
| `chain(a, b)` | elements of `a` then `b` |
| `count(start=0, step=1)` | infinite progression `start, start+step, ...` |
| `repeat(value, n=nil)` | `value` repeated `n` times (`nil` = infinite) |
| `reduce(obj, init, fn)` | folds to a single value (eager, not an iterator) |

Except for `reduce`, each returns a lazy, single-pass iterator that is itself iterable,
so they compose: `take(filter(xs, pred), 3)`, `enumerate(chain(a, b))`. On an iterator,
`next_strict()` panics when exhausted and `next()` returns `nil`. `enumerate` numbers
from 0; to start elsewhere, construct `Enumerate[T](obj, start)` directly. `reduce`'s
accumulator type is inferred from `init` and may differ from the element type.
`count` and `repeat` are infinite generators — bound them with `take`, e.g.
`take(count(1, 2), 5)`, or pair them with a finite source via `zip(count(0), xs)`.
`flat_map`'s function must declare its return type as `Iterable[U]` (not `list[U]`),
since function types are invariant in their return type; `take_while` differs from
`filter` in that it stops permanently at the first element failing the predicate.

### The switch Statement

`switch` matches a subject against a list of `case` clauses. The subject is evaluated once;
the first clause with a matching pattern runs, and there is no fallthrough:

```kl
func classify(x int) int {
    switch x {
        case 1: return 10
        case 2, 3: return 20      // any of several patterns, comma-separated
        case -1: return 30
        case _: return -1         // default
    }
}
```

A pattern is one of:

- a value: a literal or a `const`, compared with `==` (`case 1`, `case "a"`, `case TEN`).
- `is T`: matches when the subject is a `T`. A variable subject is narrowed to `T` inside
  the case, so its members can be used directly:

  ```kl
  func area(sh Sq | Ci) int {
      switch sh {
          case is Sq: return sh.area()   // sh is Sq here
          case is Ci: return sh.area()
      }
  }
  ```
- `in container`: matches when the container's `__contains__` accepts the subject
  (`case in [1, 2, 3]`).
- `_`: the default, matching anything. It must be the last clause and the only pattern of
  its clause.

The subject may be an integer, `bool`, `str`, a float, an `enum`, a class / trait, `any`, a
union, or a generic reference. An **optional** subject (`T?`) is not allowed; unwrap it first
with `if let` or `let-else`.

`enum`, `bool` and union subjects must be exhaustive — every member / value covered — or
have a `case _`:

```kl
func name(c Color) str {
    switch c {
        case Color.RED: return "red"
        case Color.GREEN: return "green"
        case Color.BLUE: return "blue"   // exhaustive: no default needed
    }
}
```

- `break` and `continue` inside a case target the enclosing loop, not the switch.
- A switch that is exhaustive and whose every case terminates (returns, breaks, ...) is
  itself terminal, so it can end a function that returns a value.
- Duplicate case values, a `case _` that is not last or not alone, and a case after `_` are
  errors.

### The `with` Statement

`with` runs a block between a resource's `__enter__()` and `__exit__()`. The resource type conforms
to the builtin trait `Withable`:

```kl
pub trait Withable {
    func __enter__()
    func __exit__()
}
```

Three forms are available:

```kl
// with expr { ... }: 'expr' is any resource, a variable 'r' is used by its name in the block
let f = open("a.txt")
with f {
    print(f.read())
}

// with v = expr { ... }: 'v' is a new variable bound to the resource 'expr'
with conn = pool.acquire() {
    conn.query("...")
}

// with let v = expr { ... } else { ... }: 'expr' is optional, unwrapped as with `if let`
with let conn = pool.try_acquire() {
    conn.query("...")
} else {
    print("no connection")
}
```

`with let` requires an optional resource `R?`; `v` has type `R`. When the value is `nil`, the
block is skipped, neither `__enter__()` nor `__exit__()` is called, and the `else` block (which may
be omitted) runs. `v` is not visible in the `else` block, and jumps out of the `else` block call no
`__exit__()`.

- The resource is evaluated once; `__enter__()` and `__exit__()` are called on that same object.
- The name is the resource itself, immutable in the block and visible only there; it shadows an
  outer name.
- `__exit__()` is called on every exit of the block, innermost first: the end of the block,
  `return` (its value is computed first), `break` and `continue` (only the `with` blocks inside the
  target loop are left).
- `with expr` takes any expression of a `Withable` type, e.g. `with f`, `with pkg.res`,
  `with open("a.txt")`; bind it with `with v = expr` to use it in the block.
- For `with r` and `with v = expr` the resource must not be optional: an optional resource is
  unwrapped with `with let`, which conversely requires an optional one.
- Only one resource per `with`; nest `with` statements for more.
- `__enter__` and `__exit__` can only be invoked by `with`, never called by name.

## Functions

Functions are declared with `func`. The return type may be omitted when the function returns
nothing:

```kl
func add(a int, b int) int {
    return a + b
}

func greet(name str) {
    print("hello", name)
}
```

A function whose body is one expression may be written `= expr`. The value is returned, and when
no return type is declared it is the expression's type. Only `= expr` does this: a block body is
statements, even a block of one expression, so it returns a value only with `return`, and without
a declared return type it returns nothing:

```kl
func double(n int) = n * 2          // returns int
func area(w int, h int) int = w * h

func log(msg str) { write(msg) }    // returns nothing, even if write() returns a value
func triple(n int) int { return n * 3 }
```

A function with a return type must not reach the end of its body: every path ends in `return`,
`panic()` / `unreachable()`, or a loop that never exits. Otherwise it is an error:

```kl
func half(n int) int {
    if n > 0 { return n / 2 }
}       // error: missing return in function 'half', which returns 'int64'.
```

Parameters with default values omit the type annotation — the default pins the type:

```kl
func foo(n int, msg = "hello") {
    // msg is str, defaults to "hello"
}

foo(5, "hi")     // positional
foo(5)           // msg defaults to "hello"
```

A default value is a literal or a `const` (also an imported one, `io.SEEK_CUR`); it is a
compile-time value, so a `let` / `var`, a call or an expression is an error. A type may still be
given, and the default then takes that type:

```kl
const COMMA = 44
func parse(text str, delimiter uint8 = COMMA) { ... }   // delimiter is uint8, defaults to 44
```

Arguments may also be passed by name:

```kl
print("hello", "world", sep=',', end='\n')
```

Multiple values are returned as tuples:

```kl
func split(x int) (int, int) {
    return (x / 2, x % 2)
}
```

Named functions can be used as values. A function type specifies its parameter and return types;
the signatures must match exactly. Function values can be stored in locals or globals, passed as
arguments, returned, and called. Both Koala functions and native functions can be used this way,
including functions imported from another module:

```kl
type IntFn = func(int) int

func increment(x int) int { return x + 1 }
var current IntFn = increment

func apply(f IntFn, x int) int { return f(x) }
func choose() IntFn { return current }

print(apply(increment, 2))  // 3
print(choose()(4))          // 5
```

Function types do not carry parameter names or default argument values, so calls through a
function value supply the arguments specified by its type. Printing or formatting a function
value shows its name and module, identifying Koala functions as `function(code)` and native
functions as `function(native)`. Class names cannot currently be passed directly as values, for
example to `print`; class instances and the result of `typeof` can be printed.

Generic functions constrain their type parameters with traits; see [Generics](#generics).

An anonymous function can use a single expression as its body:

```kl
let twice = { |x int| x * 2 }
let get_answer = { || 42 }
```

Its parameter types must be specified unless an expected function type supplies them. The body
can access module globals, but capturing local variables, parameters or `self` is not implemented
yet. The compiler does not require the body to be side-effect-free. Statement bodies and bound
method values are also not supported.

## Classes and Interfaces

Classes are declared with `class`. A class is always final: no class may inherit from another.
Fields are declared with `var`, and `__init__` is the initializer:

```kl
class Counter {
    var count int = 0

    func __init__(count int) {
        self.count = count
    }

    func incr() {
        count += 1
    }
}

let c = Counter(10)
c.incr()
print(c.count)          // 11
```

Inside a method, fields and methods are reached by their bare name or through `self`
(`self.count`, `self.incr()`). A bare name is looked up from the innermost scope outwards: block
locals, then parameters, then the fields and methods of the class, then module globals. So a
parameter may be named like a field and shadows it — the bare name is the parameter, `self.count`
the field. Parameters are immutable, which makes the slip `count = count` a compile error rather
than a silent no-op.

`self` is not available in a static method (calling a static method through `self` is an error
too), and a lambda cannot capture it yet. A `let` field may be assigned only in `__init__`, and
only on the object being built (`x = v` or `self.x = v`, not `other.x = v`).

Classes may also take type parameters; see [Generics](#generics).

Traits serve as interfaces and are the only form of subtype relationship. A class conforms to a
trait by listing it after `:`; trait inheritance is composition:

```kl
trait Fly {
    func fly() str
}

class Foo : Fly {
    func fly() str {
        return "Foo is flying"
    }
}
```

Dispatch is fully static: every type carries an intf-table built at compile time, so a trait call
is one indirect slot call (O(1), no lookup), and a direct class method call is a plain direct call.
Partial trait implementation is allowed: a conforming class may leave some methods unimplemented;
they are filled with a placeholder and panic only if actually called.

A class implements a generic trait with one list of type arguments: `class C : G[int] & G[str]` is a
compile error, whether `G` is declared directly or reached through another trait.

A method a class implements must have the signature the trait declares, with `T` bound to the type
argument. Parameters and the return type are invariant: the class cannot narrow or widen them, and
a mismatch is a compile error. Parameter names and default values may differ. The one allowance is a
union parameter that takes everything the trait's parameter declares:

```kl
trait Maker { func make() Set[int] }

class HashMaker : Maker {
    pub func make() Set[int] { return hashset[int]() }    // ok: builds a concrete value
}

class Wrong : Maker {
    pub func make() hashset[int] { return hashset[int]() }    // error: return type
}

trait Taker { func take(x int) int }

class WideTaker : Taker {
    pub func take(x int | str) int { return 1 }    // ok: the union takes an int
}

class AnyTaker : Taker {
    pub func take(x any) int { return 1 }    // error: parameter 1
}
```

Generics are written with square brackets and constrained with trait bounds. Bare conformance infers
the self type automatically (a class conforming to `Equatable` becomes `Equatable[Self]` without
spelling it out):

```kl
func max[T : Comparable](a T, b T) T {
    if a >= b { return a }
    return b
}
```

Operators are syntax hooks: implementing `__add__` makes `a + b` work, with no declaration ceremony.
Operator dunders may never be called by name — the syntax is the only entry point. The traits
`Arithmetic[T]` and `BitwiseOperators[T]` exist as generic constraints, so a generic function may
require operator capabilities of an unknown type (see [Operator Overloading](#operator-overloading)).

A concrete value can be used wherever a trait instance is expected; the value is widened to the
trait type (for example `int` where `Arithmetic[int]` is required). The reverse direction —
recovering the concrete type from a trait value — is not allowed.

Every class automatically conforms to the root contracts `Equatable` / `Hashable` / `Printable`
with identity defaults; value types override them with value semantics. The empty trait `any` is the
universal root type.

The error model — expected failures as return values, unexpected failures as panics — is covered
in its own chapter: [Error Handling](#error-handling).

## Generics

Generic classes and functions declare type parameters in square brackets:

```kl
class Foo[T] {
    var value T

    func __init__(_value T) {
        value = _value
    }

    func get_value() T {
        return value
    }
}

func add_pair[T : Arithmetic](a T, b T) T {
    return a + b
}
```

A trait bound such as `T : Arithmetic` states what the unknown type must be able to do. The rule has
no exceptions:

- A type parameter can only use what its bound provides. Calling a method on a `T` or applying an
  operator to it needs a bound that declares it.
- A type argument satisfies a bound only by having that trait: declared in its base list, or added
  automatically. Having the methods is not enough, and inferred type arguments are checked too.
- The automatic traits count as having the bound. Every class has `Equatable`, `Hashable` and
  `Printable`, so a plain `T` can already use `==`, `!=`, `hash()` and `fmt()`.

```kl
class Score {
    func __lt__(rhs Score) bool { ... }
}

func less[T : Comparable](a T, b T) bool { return a < b }

Score(1) < Score(2)         // ok: a concrete type only needs the method
less(Score(1), Score(2))    // error: Score does not declare Comparable
```

**Type arguments are inferred.** Koala performs generic inference so that type arguments are
written only when necessary:

- At a call site, the type argument is inferred from the arguments — the caller writes nothing:

```kl
print(add_pair(3, 4))        // T inferred as int
let foo = Foo(42)            // T inferred as int
let bar = Foo("koala")       // T inferred as str
```

- In a base list, a generic trait may be written **bare** — the type argument is inferred as the
  conforming type itself. `Comparable` means `Comparable[int64]` on `int64`; there is no `Self`
  keyword because none is needed. This is how the standard library declares the numeric types:

```kl
pub class int64 : Comparable & Arithmetic & BitwiseOperators { ... }
pub class float64 : Comparable & Arithmetic { ... }
```

  Explicit instantiation remains available when the argument differs from the conforming type,
  for example `Equatable[int]`.

**Four conformances are added automatically.** Every class automatically conforms to `any`,
`Equatable`, `Hashable` and `Printable` — they are never written in the base list. The three
contracts start with identity defaults (`__eq__` compares pointers, `hash()` derives from the
pointer, `fmt()` prints `Foo@0x7fXXXX`), and a class may override any of them with value
semantics; overriding `__eq__` without overriding `hash()` produces a compiler warning. The
automatic conformances are visible through type introspection — nothing is hidden.

Because every type has them, a type parameter can use `==`, `!=`, `hash()` and `fmt()` without
declaring `Equatable`, `Hashable` or `Printable` in its bound — `T: Hashable & Equatable[T]` is
never needed:

```kl
func same[T](a T, b T) bool {
    return a == b && a.hash() == b.hash()   // the value's own __eq__ and hash()
}

func show[T](a T) str {
    let f = Formatter()
    a.fmt(f)                                // the value's own fmt()
    return f.result()
}
```

The builtin `hash(x)` returns the hash of any value, like `x.hash()`. Ordering (`<`, `>`, ...) is
not automatic: it still needs a `Comparable` bound.

Where inference cannot apply, the argument is spelled out — for instance, instantiating a generic
class without arguments to infer from:

```kl
let foo = Foo[int](42)
let empty list[int] = list[int]()
```

Note the asymmetry for parameter types: a bare trait name is not a valid parameter type —
concrete trait instances such as `Arithmetic[int]` must be spelled out there.

A type parameter has at most one bound: `T : Comparable` is valid, `T : Shape & Comparable` is a
compile error. To require several capabilities, declare a trait that inherits them and use it
as the bound.

### Invariance

A generic type equals another only when all their type arguments are equal, at every level.
Koala has no covariance and no contravariance, not even for read-only traits such as `Iterable`:

```kl
trait Animal { func name() str }
class Dog : Animal { ... }
class Cat : Animal { ... }

let dogs = [Dog()]                          // a list[Dog]
let a list[Animal] = dogs                   // error: list[Dog] is not list[Animal]
let b Iterable[Animal] = dogs               // error: list[Dog] is not Iterable[Animal]
let c list[list[Animal]] = [dogs]           // error: list[list[Dog]] is not list[list[Animal]]
let d list[any] = [1, 2]                    // ok: a new literal, see below
let e list[any] = list[int]()               // error: list[int] is not list[any]
let f list[int?] = list[int]()              // error: list[int] is not list[int?]
```

There are two reasons:

- **Safety.** If a `list[Dog]` could be used as a `list[Animal]`, a `Cat` could be appended through
  the second name, and the first one would hold a `Cat`.
- **Nothing hidden.** A trait value carries the interface table of its class, so a `list[Animal]`
  and a `list[Dog]` hold different values. Converting one into the other means building a new list,
  and an assignment never copies a container behind your back.

To convert an existing container, build the new one explicitly:

```kl
let animals = list[Animal]()
for x in dogs { animals.append(x) }
```

**Only values are converted.** A class value goes into a trait type wherever it is put into a
slot of that type: a variable, an argument, a `return`, a field, an element of a new `list` or
`dict` literal, or the `T` argument of a generic class constructed with a trait type argument.
The containers and generic instances around it are never converted:

```kl
let x Animal = Dog()                            // the value is converted
let xs list[Animal] = [Dog(), Cat()]            // a new list[Animal]: each element is converted
let zoo dict[str, Animal] = {"d": Dog()}        // the same for a dict value
let grid list[list[Animal]] = [[Dog()], [Cat()]]  // nested new literals
let foo = Foo[Animal](Dog())                    // the argument goes into a T = Animal slot
let foos list[Foo[Animal]] = [Foo[Animal](Dog())]

let ys list[Foo[Animal]] = [Foo[Dog](Dog())]    // error: Foo[Dog] is not Foo[Animal]
```

A `list` or `dict` literal is new, so it takes the expected type when every element fits it (see
[Containers](#containers)). A tuple literal does not: `let t (Animal, int) = (Dog(), 1)` is an
error, because `(Dog, int)` is not `(Animal, int)`.

### Inferring Type Arguments

Type arguments are inferred from the arguments of the call first. When the inferred type is not
the one you want, write the type argument:

```kl
func make[T](x T) list[T] = [x]

let a Foo[Animal] = Foo(Dog())                  // error: Foo(Dog()) is a Foo[Dog]
let b = Foo[Animal](Dog())                      // ok
let c list[Animal] = make(Dog())                // error: make(Dog()) is a list[Dog]
let d = make[Animal](Dog())                     // ok
```

A type parameter of a function that **no argument gives** is inferred from the **expected type**:
the type the call result goes to. The expected type comes from a typed variable, an assignment,
a parameter (positional or keyword), a field or a `return`:

```kl
func empty[U](n int) list[U] = list[U]()
func take(xs list[float32]) int = xs.len()

let a list[float32] = empty(3)                  // U is float32
var b list[str] = empty(0)
b = empty(5)                                    // U is str
take(empty(3))                                  // U is float32
func names() list[str] { return empty(0) }      // U is str

let z Tensor = Tensor.zeros(3, 4)               // U is float32
```

- The arguments come first: the expected type only fills in the type parameters they leave out.
  It never changes a type parameter an argument gives, and never overrides an explicit type
  argument (`let d list[float32] = empty[int](3)` is an error).
- A class constructor is not inferred this way: `Foo(...)` takes its type arguments from the
  `__init__` arguments only.
- When there is no expected type, or it is `any`, or it does not fit the return type, the call
  is an error:

```kl
let e = empty(3)                                // error: cannot infer type parameter 'U'
let f any = empty(3)                            // error: cannot infer type parameter 'U'
print(empty(3))                                 // error: print takes `...any`
```

All the arguments that give the same type parameter must have the same type. The compiler does not
look for a common type:

```kl
func pick[T](a T, b T) T = a

pick(1, 2)                  // T is int
pick(1, 2.5)                // error: T is inferred as int, but got float
pick(Dog(), Cat())          // error: T is inferred as Dog, but got Cat
pick[Animal](Dog(), Cat())  // ok
pick[int?](1, nil)          // ok
```

This differs from a literal: the element type of a literal is the common type of its elements,
for example `[1, nil]` is a `list[int?]`. The common type of two classes is `any`, not a trait they
share, so `[Dog(), Cat()]` alone is a `list[any]`. Give the literal a type to get a `list[Animal]`.

### Generic Methods

A method may declare type parameters of its own, in a plain class or a generic class, static or
not, with bounds like a function's. Its type arguments are inferred from the call or written out:

```kl
class Box {
    func pass[T](x T) T { return x }
    func same[T : Equatable](a T, b T) bool { return a == b }
    static func make[T](x T) T { return x }
}

class Cell[T] {
    let value T
    func __init__(v T) { value = v }
    func pair[U](u U) (T, U) { return (value, u) }
}

let b = Box()
b.pass(1)               // T inferred as int
b.pass[str]("koala")    // T written out
Box.make[int](7)
Cell(5).pair("x")       // (5, "x"): T is the class's, U is the method's
Cell[int](5).pair[str]("x")
```

This works the same for a class imported from another package. Generic methods always use type
erasure, and a call is never routed to a specialized function (see below): a top-level function
named `pass_int64` is not taken for `b.pass(1)`.

### Instantiating Generic Functions

These rules cover top-level generic functions only; generic classes, traits and methods are not
specialized, they always use type erasure.

**Erased by default.** A generic function is compiled once, and that one body serves every type
argument; operations on a `T` value are dispatched at run time by the value's own type. Nothing is
instantiated implicitly.

**A call is routed by name to a specialized function.** When all type arguments of a call are
concrete — inferred or written explicitly — the call goes to the function named after the generic
function and its type arguments, if one exists; otherwise it calls the erased generic function.
The name is the function name followed by `_` and the name of each type argument:

| Generic call | Routed to |
|--------------|-----------|
| `abs(10)`, `abs[int](10)` | `abs_int64` |
| `max(2.5, 1.0)` | `max_float64` |
| `pow(2.0, 10)` (`pow[T, U]`) | `pow_float64_int64` |
| `describe(Point(1))` | `describe_Point` |

Type arguments are named by their canonical type: `int`, `uint` and `float` are `int64`, `uint64`
and `float64`; the other primitive types keep their names (`int8`, `uint32`, `float32`,
`bfloat16`, `bool`, `str`), and a class is named by its class name. The name is looked up in the
calling module first, then in the generic function's package.

The specialized function is an ordinary function whose signature is the generic signature with the
type arguments substituted. It can be written by hand, with no annotation: the standard library's
`abs` and `pow` are generic "shells" whose generic body only panics, and every supported type is a
hand-written function:

```kl
pub func abs[T](a T) T {
    panic("abs is not implemented for this type")
}

pub func abs_int64(a int) int {
    if a < 0 { return 0 - a }
    return a
}

print(abs(-7))      // calls abs_int64
```

Supporting a new type means writing one more function with the right name, in the module that
calls it or in the generic function's package.

**`@specialized` generates the specialized functions.** On a generic function, `@specialized`
lists the instantiations the compiler generates from the generic body; each one is the function
of the routed name, as if written by hand:

```kl
@specialized(int, uint, float)
pub func max[T : Comparable](x T, y T) T {
    if x > y { return x }
    return y
}
// generates max_int64, max_uint64 and max_float64; max(10, 20) calls max_int64
```

- Each entry gives one type argument per type parameter; with several type parameters an entry is
  a bracketed list: `@specialized([int, float], [float, float])` on `scale[T, U]` generates
  `scale_int64_float64` and `scale_float64_float64`.
- Only primitive types may be listed (integers, floats, `bool`); other types use the erased body
  or a hand-written function.
- Only top-level generic functions are specialized. On a generic class or a method the
  annotation is not supported: the compiler warns and ignores it, and the class or method keeps
  using type erasure (traits take no annotation).
- A generated function and a hand-written function of the same name are a redefinition error.
- A generated function is an ordinary function: it may be called before the generic function is
  declared, and by its name (`max_int64(1, 2)`).

**A generated function works on concrete values.** Its body is the generic body in which every
value of a type parameter is a value of the type argument:

- operators on `T` become the operations of the concrete type (`x > y` on `int64` is an integer
  comparison);
- a trait method called on a `T` value calls the type's own method (`x.to_str()` with
  `T : ToString` calls `int64.to_str`), and a `T` value passed or assigned to a trait type is
  converted to that trait;
- a generic instance in the body is the instance for the type argument (`list[T]` is
  `list[int64]`, `Box[T]` is `Box[int64]`), as in code written for that type; generic classes and
  traits are still not specialized, so their methods are the same erased ones;
- a call to another generic function is routed again with the concrete type arguments, so it
  reaches that function's specialized or hand-written version, and a recursive call calls the
  generated function itself:

```kl
func twice[T](x T) T {
    return x
}

func twice_int64(x int) int {
    return x * 2
}

@specialized(int, float)
func quad[T](x T) T {
    return twice(twice(x))
}

print(quad(3))      // 12: quad_int64 calls twice_int64
print(quad(1.5))    // 1.5: quad_float64 calls the erased twice, there is no twice_float64
```

In the erased body itself, a call whose type arguments contain a type parameter (`twice(x)` with
`x T`) is never routed: it calls the erased generic function, and only a generated function routes
it with concrete types.

## Operator Overloading

Operator overloading in Koala is a *syntax hook*: the capability is granted by the dunder method
itself, not by any trait declaration. Implementing `__add__` makes `+` work on your type — there is
no conformance ceremony for a concrete type. A generic bound is different: to pass `Point` to
`T : Arithmetic`, `Point` has to declare `Arithmetic`, and having the dunders is not enough (see
[Generics](#generics)).

```kl
class Point {
    var x int = 0
    var y int = 0

    func __init__(_x int, _y int) {
        x = _x
        y = _y
    }

    func __add__(other Point) Point {
        return Point(x + other.x, y + other.y)
    }

    func __sub__(other Point) Point {
        return Point(x - other.x, y - other.y)
    }

    func __neg__() Point {
        return Point(-x, -y)
    }

    func __eq__(other Point) bool {
        return x == other.x && y == other.y
    }

    // Printable: how print shows a Point
    func fmt(f Formatter) {
        f.write_fmt("Point({}, {})", x, y)
    }
}

let p = Point(1, 2)
let q = Point(3, 4)
print(p + q)        // Point(4, 6)
print(p - q)        // Point(-2, -2)
print(-p)           // Point(-1, -2)
print(p == q)       // false
```

Each type defines the operand types of its operators freely; the result type is taken from the
dunder's return type. The dunder families are:

| Operators | Dunder methods |
|-----------|----------------|
| `+ - * / %` | `__add__` `__sub__` `__mul__` `__div__` `__mod__` |
| unary `-` | `__neg__` |
| `+= -= *= /= %=` | `__iadd__` `__isub__` `__imul__` `__idiv__` `__imod__` |
| `& \| ^ ~ << >>` | `__bitand__` `__bitor__` `__bitxor__` `__bitnot__` `__shl__` `__shr__` |
| `== != < <= > >=` | `__eq__` `__ne__` `__lt__` `__le__` `__gt__` `__ge__` |
| `x[i]`, `x[i] = v` | `__getitem__`, `__setitem__` |
| `x[a:b]`, `x[a:b] = v` | `__getslice__`, `__setslice__` |
| `obj(...)` | `__call__` |
| `x in seq` | `__contains__` |

Operator dunders can never be called by name — the corresponding syntax is the only entry point,
and an explicit call is a compile error:

```kl
p.__add__(q)        // compile error: use the '+' operator instead
```

Compound assignment uses the matching in-place dunder when the type defines one. If it does not,
it falls back to the corresponding binary operator and assigns its result back to the left-hand
side. If neither operator is defined, compilation fails.

Protocol methods such as `len()`, `hash()`, `fmt()` and the iterator methods (`iter()`,
`has_next()`, `next_strict()`) are not operator hooks; they are ordinary methods and may be called
normally.

The traits `Arithmetic[T]` and `BitwiseOperators[T]` do not grant operator capability; they exist
purely as generic constraints. A function that wants to use operators on an unknown type states
the bound once, and the caller writes nothing extra — the type argument is inferred. With
`add_pair` from [Generics](#generics):

```kl
print(add_pair(3, 4))        // T inferred as int; prints 7
print(add_pair(p, q))        // error: Point does not declare Arithmetic
```

On a trait-typed value, operators follow the substituted instance signature: with
`a Arithmetic[int]`, the expression `a + 100` is valid because `100` matches the right-hand type
`int`, while `a + b` with another trait value `b` is a natural type error.

## Error Handling

Koala's error model is a deliberate design, not a missing feature. There are exactly two kinds of
failure, and each has exactly one mechanism:

**Expected failures are return values.** When a failure is part of the normal contract — a lookup
that may miss, a parse that may reject — the function reports it through its return value, C
style: an int-returning function returns `-1`, a lookup returns a caller-provided default:

```kl
// str.to_int() panics on invalid input; to_int_or returns the default instead
let n = "42".to_int_or(0)

// dict access: get_or never panics on a missing key
let v = m.get_or(key, -1)
let old = m.remove_or(key, 0)
```

**Unexpected failures are panics.** A panic means the code is wrong — an out-of-range index, a
forced unwrap of `nil`, a violated precondition. Panics are lightweight, unrecoverable and
uncatchable: there is no try/catch and no error propagation ceremony. The fix is always to fix the
code.

This model works because memory never depends on stack unwinding: the semi-automatic memory
management (see below) means a panic can simply stop the program — no destructors to run, no
resources to leak, no unwind tables to maintain. That is what keeps panics truly lightweight.

The fallible-conversion idiom is uniform across the standard library: a panic-on-failure primary
method plus a `_or(default)` variant — `to_int()` / `to_int_or(0)`, `to_float()` /
`to_float_or(0.0)`, `get()` / `get_or()`, `remove()` / `remove_or()`.

Explicitly rejected alternatives: Java-style try/catch, Go-style defer, and Result-type
composition — none of them was found to beat return values plus panic on clarity.

## Memory Management

> **Status: not yet implemented.** The model below is the announced design target of Koala's memory
> management; its pieces are on the roadmap rather than shipped behavior. Do not rely on any of it
> in current code.

Koala's memory model is officially named **semi-automatic**: deterministic release is the main
channel, and a collector exists as a safety valve rather than the primary mechanism.

**Explicit `free`.** When the lifetime of an object is known, the programmer may reclaim it
early:

```kl
free(obj)
```

**Compiler-inserted `free`.** Where lifetimes are self-evident, the compiler does the work — no
programmer attention required:

- Short-lived temporaries produced inside `for` loop iterations are reclaimed per iteration, so
  hot loops never accumulate garbage.
- Variadic arguments are automatically boxed into a tuple object; that tuple is freed
  automatically after the call. The hidden allocation and the hidden release are paired — the
  programmer never tracks either.

**Escape analysis and `noesc`.** The compiler tracks whether objects escape their scope; objects
marked `noesc` stay out of the collector's jurisdiction entirely.

**A CMS collector stands by.** A concurrent mark-sweep implementation exists in the repository but
is not enabled — the deterministic channel is the design intent, and the collector's dormant state
is public knowledge, not a secret.

The payoff is a flat memory profile: hot loops with many short-lived objects reclaim them on the
spot instead of piling pressure toward a stop-the-world pause. In design-space terms, Koala lands
in the unoccupied zone between Rust/C++ (deterministic but ceremony-heavy) and Go/Java
(ceremony-free but nondeterministic): deterministic *and* low-ceremony, because the compiler
inserts `free` where no thinking is needed and the programmer intervenes only for earlier
reclamation.

## Package Management

Packages are imported by path; an alias may be attached with `as`:

```kl
import "test_pkg/pkg1"
import "test_pkg/pkg1" as z
```

Imported symbols are accessed through the package name:

```kl
pkg1.hello()
let p = pkg1.Point(1, 2)
let fly pkg1.Fly = foo      // a value typed as an imported trait
```

Visibility is controlled with `pub` (public). Symbols without `pub` stay inside their package.

The standard library is a regular package (`std/builtin`) written in Koala itself: every builtin
type is declared in plain `.kl` sources under `libs/std/builtin`, so the language core contains no
hidden compiler magic. Package layout follows two simple rules: a simple package is a single
`xxx.kl` file; a complex package is a directory whose name is the package name, with
`__<package>__.kl` as the entry file holding only `link` statements, global variables and top-level
functions, and one class or trait per `xxx.kl` file.

Native code is attached with a `link` declaration and `@native` functions:

```kl
link "koala_ext_native"

@native
pub func pretty(s str) str {}
```

The compiler bridges the call; there is no `unsafe` and no manual marshaling, and objects allocated
on the native side are managed by the same memory machinery as Koala objects.

## Native Extensions

Native code ships as shared libraries (`.so`). This section shows how to build one and which C
interfaces are involved.

### The Koala side

A package declares the library with `link` and the foreign functions with `@native` — the body
stays empty, the ordinary Koala signature is the whole contract:

```kl
link "pkg1_native"

@native
pub func test_pkg_foo(a Animal) {}
```

When the module is loaded, the VM `dlopen`s `libpkg1_native.so` and looks up an initializer named
after the last package segment plus `_native_lib_init` — for this package, `pkg1_native_lib_init`.

### The C side

Native functions share one signature — `self`, an argument array, and an argument count, returning
a `TValue`:

```c
#include "object.h"

// func swim(name str, age int) str
TValue foo_swim_func(TValue *self, TValue *args, int nargs)
{
    TValue *name = &args[0];
    TValue *age = &args[1];

    char *_name = STR_BUF(to_obj(name));
    int _age = to_int64(age);

    Object *s = kl_new_fmt_str("<%s is swimming, age %d>", _name, _age);
    return obj_value(s);
}
```

The initializer registers everything the library provides:

```c
void pkg1_native_lib_init(NativeLib *lib)
{
    kl_reg_func(lib, "test_pkg_foo", test_pkg_foo_func);   // a top-level function
    kl_reg_meth(lib, "Foo", "swim", foo_swim_func);        // a method on class Foo
    kl_reg_type(lib, &file_type);                          // a native-defined type
}
```

### The C interfaces

Registration (declared in `object.h`):

| Interface | Purpose |
|-----------|---------|
| `kl_reg_func(lib, name, fn)` | Register a top-level function |
| `kl_reg_meth(lib, cls, meth, fn)` | Register a method on class `cls` |
| `kl_reg_type(lib, tp)` | Register a native-defined type |

Value construction and extraction:

| Interface | Purpose |
|-----------|---------|
| `int64_value(v)`, `bool_value(v)`, `obj_value(o)`, `nil_value` | Build a `TValue` |
| `to_int64(v)`, `to_obj(v)` | Extract an int64 / object from a `TValue` |
| `STR_BUF(o)` | Get the C string buffer of a str object |
| `kl_new_str(s)`, `kl_new_fmt_str(fmt, ...)` | Create str objects |
| `kl_typeof(v)` | Runtime type of a value |

Calling back into Koala (for example, invoking a trait method on a passed object):

```c
Object *fn = kl_get_intf_func(args, 0);                  // fetch a method slot
TValue _args[] = { args[0], obj_value(kl_new_str("Eagle")), int64_value(3) };
return kl_object_call(fn, _args, 3);                     // call it
```

### Building the library

Compile the C file as a shared library and link against the Koala runtime:

```bash
gcc -fPIC -shared pkg1_native_impl.c -o libpkg1_native.so \
    -Iinclude/runtime -Iinclude/common \
    -Lbuild/DebugTest/lib -lkoala
```

### Binding rules

- `@native` with a matching C implementation binds at module load; a missing implementation fills
  a placeholder and prints a warning — calling it panics with "user must implement it".
- A plain Koala function may be *overridden* by a same-name C implementation — the hot-path entry
  for optimization.
- There is no `unsafe`: the type system trusts the declared Koala signature, and objects allocated
  on the C side are registered as GC roots through the shadow stack, so they live and die exactly
  like objects allocated in `.kl` code.
