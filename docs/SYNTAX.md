# opossum — Language Syntax Specification (v0.4 draft)

A systems language for building an operating system **and** the apps that run on it.
Forked from Zig (we reuse its backend, codegen, and `comptime` engine), but with a
clean, familiar surface inspired by **JavaScript, Go, and Swift**.

> Status: v0.4 design draft, much of it implemented. The bootstrap compiler in `compiler/`
> (C11) lowers this surface through two backends, C via clang and its own aarch64 code
> generator, and a self-hosted compiler written in opossum covers a smaller subset. What works
> in which backend is tracked in [`ROADMAP.md`](ROADMAP.md). This document stays the source of
> truth for what the language *should* do; where the compiler disagrees, the compiler is wrong.
> Target: **ARM (aarch64)** only, for now.

---

## 0. Design goals

1. **Easy to pick up.** If you know JavaScript, Go, or Swift, you can read opossum on day one.
2. **Simple and clear over clever.** Not a maximally expressive language — one obvious way to
   do each thing, friendly and readable. We favor clarity even when it costs a little brevity.
3. **No hidden costs in the kernel.** The lowest layer is as predictable as C/Zig.
4. **Pleasant for apps.** App code feels like Swift/JS — you rarely manage memory by hand.
5. **One language, two profiles.** The kernel and the apps share syntax; a profile switch
   decides how much the compiler does for you (see §4).
6. **Locality of reasoning.** A function is understandable from its signature + body alone —
   no inheritance chains, no ambient state, no spooky action at a distance.
7. **Costs and effects are visible in the signature.** Allocation, fallibility (`throws`),
   and authority (capabilities) all show up where you call a function, never hidden.
8. **Strictness is a safety net.** Strong types, contracts, and no implicit coercion catch
   mistakes — human or AI — at compile time instead of at 3am in production.
9. **Built for tooling and agents.** A fast, deterministic, machine-readable toolchain
   (canonical formatter, structured diagnostics, built-in test/fuzz, query API) so the
   write → compile → fix loop is tight for humans and AI alike.
10. **Resilient by architecture.** Bugs and environmental failures travel on separate
    channels (`assert`/contracts vs. `throws`), validation lives at the boundary, and faults
    are isolated — so a bug crashes at most one component, never the OS (see §18).

---

## 1. Design principles (why the syntax is shaped this way)

opossum is judged on four axes — **speed, design clarity, agentic-coding ergonomics, and
scalability in large codebases**. The insight behind the language is that the *same handful of
principles* improve all four at once. The "easy to learn, strict, no-magic" language we want
is *also* the best language for AI to write — those goals are the same, not in tension.

| Principle | Speed | Clarity | AI/agents | Scale |
|---|:--:|:--:|:--:|:--:|
| **Locality of reasoning** — no inheritance / ambient state / magic | | ✓ | ✓✓ | ✓✓ |
| **Costs & effects in the signature** — allocator, `throws`, capabilities | ✓ | ✓ | ✓✓ | ✓✓ |
| **Strictness as a safety net** — strong types, contracts, no coercion | | ✓ | ✓✓ | ✓ |
| **Small surface, one way** | | ✓✓ | ✓ | ✓ |
| **Fast, deterministic, machine-readable toolchain** | ✓ | | ✓✓ | ✓✓ |
| **Layout control / no hidden allocation** — value types, explicit heap | ✓✓ | | | |
| **Determinism over runtime magic** — ARC not GC, visible control flow | ✓✓ | ✓ | | |

What most languages get wrong, and our answer:

- **Hidden costs** (autoboxing, allocating iterators, GC pauses) → costs are visible; value
  types by default (§5/§11); ARC not GC; explicit allocators in `core`.
- **Pointer-chasing layouts** (arrays of heap objects) → value types are stored inline, so
  `[]Point` is a flat, cache-friendly array (§5).
- **Magic & implicit behavior** (implicit coercion, exceptions as hidden control flow,
  monkeypatching) → strict `bool`, no implicit numeric coercion (§6), `throws`/`try` visible
  at the call site, no monkeypatching, no ambient authority (§12).
- **Non-local reasoning** (deep inheritance, DI containers, globals) → composition only,
  explicit imports, explicit capabilities. A snippet means what it says.
- **Human-only tooling** (wall-of-text errors, no canonical style, slow/flaky tests) →
  structured diagnostics + fix-its, one canonical formatter, fast built-in test/fuzz,
  deterministic builds, a compiler query API (§19).
- **Doesn't scale** (recompile-the-world includes, fragile base classes, invisible change
  impact) → real modules + incremental compile, `pub` boundaries, composition, effects in
  signatures so a change's blast radius is legible.

---

## 2. Lexical structure

### Comments
```opossum
// line comment
/* block comment */
/// doc comment (attaches to the next declaration)
```

### Identifiers
`[A-Za-z_][A-Za-z0-9_]*`. Case-sensitive. Convention: `camelCase` for values/functions,
`PascalCase` for types, `SCREAMING_CASE` for compile-time constants.

### Statements & semicolons
A newline ends a statement. `;` is **optional** and only needed to place two statements
on one line. Trailing commas are allowed in argument lists, struct/enum bodies, and arrays.

```opossum
let a = 1
let b = 2
let c = 3; let d = 4   // two statements, one line
```

### Reserved keywords
```
let var const func return
if else switch case for in while loop break continue
struct enum union protocol extend type
import from pub
try catch throw throws defer errdefer
comp asm volatile weak
go
requires ensures assert
test fuzz
true false null self
```
We keep **one spelling per construct** — no `and`/`or`/`not` word-aliases. (Errors use the
`throws`/`throw`/`try`/`catch` family, which read as one coherent system.)

---

## 3. Bindings & variables

| Keyword | Meaning | Mutable? | Evaluated |
|---|---|---|---|
| `let`   | immutable binding | no  | runtime |
| `var`   | mutable binding   | yes | runtime |
| `const` | compile-time constant | no | compile time (shorthand for `comp let`) |

```opossum
let name = "opossum"      // immutable, type inferred as string
var count = 0             // mutable
count += 1

const MAX_CPUS = 8        // known at compile time

let x: i32 = 42           // explicit type annotation: name: Type
var buf: [256]byte        // declared, zero-initialized
```

A `let` or `var` whose initializer is an untyped constant (a literal, or arithmetic on literals
and `const`s) takes the default type: `i64` for an integer, `f64` for a float. A `const` stays
an untyped constant, and must fit the type it meets wherever it is used:
```opossum
let n = 5_000_000_000     // i64
var ratio = 0.5           // f64
const LIMIT = 300         // untyped
let a: u16 = LIMIT        // ✅ 300 fits u16
let b: u8 = LIMIT         // ❌ compile error: 300 does not fit u8
```

Type inference is **local**: it works inside a function body, but function signatures and
public declarations always state their types. You never have to run the compiler in your head
to know a parameter's or return's type — which is what keeps code readable at scale and for AI.

There is **no `null`/`undefined`**. Absence is modeled with optionals (§10).

---

## 4. Profiles (the tiered memory model)

Every module is compiled under one of two profiles. It is set per-build-target or with a
file header pragma:

```opossum
profile core   // kernel, drivers, boot, interrupt handlers
profile app    // userspace applications
```

| | `core` profile | `app` profile |
|---|---|---|
| ARC (automatic ref-counting) | **off** | **on by default** |
| Heap | explicit allocators you pass around | OS-provided, implicit |
| Frees | `defer` / arenas (you decide) | automatic |
| Hidden allocations | none | allowed (convenience) |
| Use it for | the OS itself | apps on the OS |

The **syntax is identical** in both. The difference is what the compiler inserts for you.
See §11 for the full memory section.

---

## 5. Primitive & value types

```
Integers:  i8 i16 i32 i64 i128  u8 u16 u32 u64 u128  usize isize
Floats:    f16 f32 f64
Other:     bool  byte (= u8)  char (Unicode scalar, u32)  void  never
String:    string   // UTF-8; a view []const byte in core, an ARC string in app
Type:      type     // the type of types (used in comp/generics)
```

These names belong to the built-in types: no function, type, alias or top-level binding may
be declared with one (`func byte(b: i64)` is a compile error). `byte` and `u8` are one type.
Indexing a `string` gives one of its bytes, so `s[i]` is a `u8`.

**Value types by default.** `struct`s, `enum`s, arrays, and primitives are *value types*: they
are stored **inline** and copied by value. There is no hidden boxing and no per-object heap
allocation. So `[]Point` is a flat, contiguous array of points — cache-friendly — not an array
of pointers to heap objects. You opt **into** the heap explicitly with a pointer (`*T`) or by
putting data in a growable collection/string (which allocates; ARC manages that allocation in
`app`, you manage it in `core`). Copies of large values are explicit; pass `&value` to avoid one.
A fixed array's length is part of its type, `[N]T`, so `N` is a compile-time constant (§11d).

Literals:
```opossum
42            // int, type inferred
0xFF  0o755  0b1010
1_000_000     // underscores allowed
3.14  6.02e23
true  false
'a'  '\n'  '\u{1F600}'
"hello"       // string
"""
multi-line
string
"""
```

There is **no string interpolation**. Build strings with the `format(...)` builtin:
`format("hi {}, you are {}", name, age)`.

---

## 6. Operators & conversions

```
Arithmetic:   +  -  *  /  %        (wrapping variants: +%  -%  *%)
Comparison:   ==  !=  <  <=  >  >=
Logical:      &&  ||  !
Bitwise:      &  |  ^  ~  <<  >>
Assign:       =  +=  -=  *=  /=  %=  &=  |=  ^=  <<=  >>=
Range:        a..<b   (half-open: a inclusive, b exclusive)
              a..=b   (closed: both inclusive)
Optional:     T?  (type)   orelse (default)   ?. (optional chain)
Address/deref: &x  (address-of)   *p  (dereference)
Member:       a.b      (auto-derefs through pointers, Go-style)
```

The `?` in a type is a **postfix** suffix and binds to the whole preceding type: `*Node?`
means "optional pointer" `(*Node)?`. For "pointer to optional," write `*(Node?)`.

Integer overflow **traps** in debug, wraps only with the explicit `+%`/`-%`/`*%` operators.

**Constants are exact.** A numeric literal, a `const` bound to one, and any arithmetic,
bitwise or shift expression built only from them is an *untyped constant*. The compiler
evaluates it exactly, with no width: an integer to at least 512 bits, a float as an exact
fraction. A constant expression that needs more than that, divides by zero, or shifts by a
negative count is a compile error. Integer `/` truncates toward zero and `%` takes the sign
of the dividend; `>>` of a negative constant rounds down, and `&` `|` `^` `~` act on the
two's complement. The value a `comp { … }` block returns (§13) is an untyped constant too.

A constant takes a type only where it is used: a typed binding, field, argument or
element, a `return`, a conversion `T(c)`, or an operand of a typed value. It must fit that
type — an integer exactly, a float once rounded to it — or it is a compile error. Where
nothing gives it a type (a `let`/`var` without one, a value printed or formatted), it takes
the default type: `i64` for an integer, `f64` for a float (§3). Two constants compare
exactly. So a float constant that meets an `f32` — in a comparison, an arithmetic operation,
a compound assignment, a switch pattern, an argument or a `return` — is an `f32`, rounded to
nearest, as in Go: with `let g: f32 = 0.1`, `g == 0.1` is `true`, `g > 0.1` is `false`, and
`g * 0.1` is an `f32` product, not an `f64` one.
```opossum
const BIG = 1 << 100            // ✅ an untyped constant may be any size…
let a: u8 = BIG >> 95           // ✅ …until it gets a type: 32
let b = u64(1 << 63)            // ✅ 9223372036854775808
let c: u64 = 4611686018427387904 * 2   // ✅ exact, then checked against u64
let d = 18446744073709551615    // ❌ does not fit i64, the default — `let d: u64 = …`
let e = 10 / 0                  // ❌ division by zero in a constant
let f: f32 = 1e39               // ❌ past the largest f32
let g: f32 = 0.1
let h = g == 0.1                // ✅ true: the 0.1 is `f32(0.1)`, like `g`
```

**Shifts.** `a << n` and `a >> n` have the type of `a`; the count `n` may have any integer
type, signed or unsigned. A count that is negative, or at least the width of that type,
traps; a constant count must be 0 or more. `>>` is arithmetic for a signed type and logical
for an unsigned one. When `a` is an untyped constant and `n` is not, `a` takes the type the
shift is used as, or `i64`: `let m: u8 = 1 << n` shifts a `u8`. `<<` does not trap when it
shifts set bits out of the type: they are dropped and the low bits kept, so with
`let x: u8 = 200`, `x << 1` is `144`, as in Go and Rust. A shift is a bit operation, not
arithmetic; to have overflow caught, multiply (`x * 2` traps).

**No implicit numeric coercion.** Mixing types is always an explicit conversion — there is no
silent widening, narrowing, or signedness change (the classic source of subtle bugs).
```opossum
let a: i32 = 5
let b: i64 = 10
let c = a + b          // ❌ compile error: i32 + i64
let c = i64(a) + b     // ✅ explicit widening (lossless)

let n: i64 = 5_000_000_000
let m = i32(n)         // narrowing — checked: traps in debug if out of range
let m = wrapTruncate(i32, n)   // opt into silent truncation explicitly
```
The rule holds wherever a value meets a declared type, not only in arithmetic: a typed
`let`/`var`, an assignment, a call argument, a `return` value, a struct field, and the type a
generic call settles on for `T` (`max(a, b)` with `a: i64` and `b: i32` is an error, not a
widening).
```opossum
func half(x: i32) -> i32 { return x / 2 }
half(b)                // ❌ compile error: b is i64, the parameter is i32
half(i32(b))           // ✅ checked narrowing
```
A compound assignment `t op= v` is `t = t op v`, so `t` and `v` have one type, a constant
adapts to `t`, and `op=` has `op`'s rules: `s += "b"` on a string is an error because
`s + "b"` is, and so is `b |= false` on a bool. The count of `<<=` and `>>=` is a shift count,
which may have any integer type (above). A conversion `T(x)` and unary `-` take a number, and
an index takes an integer (§11d): a bool, a string, an optional, a struct or an enum value
there is a compile error, apart from §9's one enum conversion. `%`, the bitwise `&` `|` `^`
`~`, the shifts and the wrapping `+%` `-%` `*%` work on an integer's bits or width, so they
take integers only: on a float they are a compile error too.
```opossum
var t: i32 = 0
t += b                 // ❌ compile error: i32 += i64
t += i32(b)            // ✅
let one = i64(true)    // ❌ compile error: T(x) converts a number
let r = 2.5 % 2.0      // ❌ compile error: `%` takes integers
```
There is **no operator overloading** for user types in v1 (it's a common source of magic). We
may add a narrow, well-defined form later for numeric/vector/matrix types the graphics stack
will want.

---

## 7. Functions

```opossum
func add(a: i32, b: i32) -> i32 {
  return a + b
}

func greet(name: string) {        // no `-> T` means returns void
  print(format("hi {}", name))    // no string interpolation — use the format() builtin
}
```

- The keyword is `func` (Swift-style).
- Return type comes after the params as `-> Type`. Omit it for `void`.
- **A function body always uses explicit `return`.** There is no implicit "last expression
  is the return value" — one less rule to remember, and every function reads uniformly.
- **Every path of a function with a result type ends in `return` or `throw`.** Reaching the
  end of its body is a compile error. A function declared `-> never` never returns: it has no
  `return`, and the end of its body must be unreachable (for example, a `loop` with no `break`
  or a call to another `-> never` function).
- Every function has a body, except an `@extern` one, which names a symbol defined outside
  the program (§15).
- Parameters are **always immutable**. There are no `var` parameters. To mutate the
  caller's data, take a pointer (`*T`); the caller passes `&x`, so mutation is always
  visible at the call site.
- **A signature tells you everything a function can do.** If it can fail it says `throws`; if
  it allocates it takes an `Allocator`; if it touches the outside world it takes a capability
  (§12). A function with none of these is *pure* — and you can see that at a glance.
- **Named & default arguments:**
  ```opossum
  func open(fs: FileSystem, path: string, write: bool = false) throws -> File { ... }
  open(fs, "a.txt", write: true)
  ```
  Positional arguments come first, in order; named ones follow, in any order, and each
  parameter gets at most one value. A default is a constant expression of the parameter's
  type (a literal, an enum case, a top-level `const`, a struct literal of those), copied into
  every call that leaves the parameter out — so it means the same thing at every call site.
  A parameter typed by a type variable (`x: T`) cannot have a default.

### Lambdas (anonymous functions)
A lambda is written with `=>`. The arrow form returns a single expression; for multiple
statements, use a brace body with an explicit `return`.
```opossum
let double = (x: i32) => x * 2          // expression body: result IS the expression
let g: func(i32) -> i32 = double        // function-typed binding

items.map((x) => x + 1)                 // inline, concise

nums.filter((n) => {                    // brace body: statements + explicit return
  let keep = n > 0 && n < 100
  return keep
})
```
(The same `=>` reads as "produces" in both lambdas and `switch` arms.)

---

## 8. Control flow

```opossum
// if / else  — condition needs no parens; braces required
if x > 0 {
  ...
} else if x == 0 {
  ...
} else {
  ...
}

// if as an expression
let sign = if x >= 0 { 1 } else { -1 }

// conditions MUST be bool — no "truthiness" (Go-style strictness)
//   if count { ... }      ❌ error: expected bool, got i32
//   if count != 0 { ... } ✅
//   if maybe { ... }      ❌ it's T? — use `if let x = maybe { ... }`

// while
while count < 10 {
  count += 1
}

// loop (infinite) + break with value
let result = loop {
  if done() { break value }
}

// for ... in  — ranges, slices, arrays
for i in 0..<10 { print(i) }         // 0 through 9
for item in list { use(item) }
for (i, item) in list.enumerate() { ... }

break    // exits nearest loop
continue // next iteration
// labeled: break :outer / continue :outer  (label declared as `outer: for ...`)
```
A range's two bounds have one type, and its loop variable has that type: over `lo..<hi` with
`lo, hi: u8`, `i` is a `u8`. With constant bounds alone it is an `i64`, as `let i = 0` is
(§3).

### switch (pattern matching)
`switch` is an expression. Arms use `=>`. Exhaustive for enums; `else` catches the rest.
```opossum
let label = switch code {
  200 => "ok"
  404, 500 => "error"          // multiple values
  300..<400 => "redirect"      // ranges
  else => "unknown"
}
```
The subject is evaluated once, whatever the number of arms. A string pattern matches by
contents, as `==` compares strings.

With tagged unions, arms **bind** the payload (§9):
```opossum
switch shape {
  circle(r)   => pi * r * r
  rect(w, h)  => w * h
}
```

---

## 9. Types: struct, enum, union, protocol

opossum uses **composition, not inheritance.** There is no implementation inheritance and no
base classes (the classic "fragile base class" that makes large codebases ripple
unpredictably). You reuse behavior by *embedding* values and share interfaces with `protocol`.

### struct
Methods live in the body. The receiver is an explicit `self` parameter (Swift-readable,
Zig-honest). `pub` marks members exported from the module.
```opossum
pub struct Rect {
  width:  f32
  height: f32 = 0          // field default

  // method (read-only receiver)
  pub func area(self) -> f32 {
    return self.width * self.height
  }

  // mutating method takes a pointer receiver
  pub func scale(self: *Rect, k: f32) {
    self.width  *= k
    self.height *= k
  }

  // "static" / associated function (no self) — acts like a constructor
  pub func square(side: f32) -> Rect {
    return Rect{ width: side, height: side }
  }
}

var r = Rect{ width: 3, height: 4 }   // struct literal (var, so it can be mutated)
r.scale(2)                            // mutating method: OK because r is `var` → r is now 6×8
let s = Rect.square(5)
let a = r.area()

// A mutating method (receiver `self: *T`) can only be called on a `var` binding;
// calling it on a `let` is a compile error. No explicit `&` needed for the receiver.
```
Two values of the same struct compare with `==` and `!=`, field by field, when every field can
be compared: numbers, bools, strings, plain enums, structs that can be compared themselves, and
an optional or a fixed array `[N]T` of any of those. Two optionals are equal when both are
`null` or both hold equal values; two arrays when their elements are equal in order. A struct
with a slice, pointer, collection or function field has no `==`, and comparing one is a
compile error. Structs are not ordered: `<` on them is a compile error.
**Bootstrap status:** optional and fixed-array fields are still refused with E0014 (ROADMAP F9).

### enum (plain)
```opossum
enum Color { red, green, blue }

// explicit backing integer + values (great for hardware registers)
enum Reg: u32 {
  ctrl   = 0x00
  status = 0x04
  data   = 0x08
}
let c = Color.red
```
An enum value is its enum's type, not a number: no arithmetic, no comparing with numbers, and
it cannot be handed where a number is declared. Values of one enum compare with each other,
and `format("{}", c)` prints the backing integer. The one conversion: an enum declared with an
integer type converts to that type, and only that type, with `T(x)`, so `Reg`'s values can be
used as register offsets. A plain enum has no conversion.
```opossum
c == Color.blue        // ✅
Color.red < c          // ✅
c == 0                 // ❌ compile error: an enum value is not a number
c + 1                  // ❌ compile error
i64(c)                 // ❌ compile error: `Color` has no integer type
u32(Reg.status)        // ✅ 0x04: `Reg` is declared `: u32`
i64(Reg.status)        // ❌ compile error: `Reg`'s type is u32 — write i64(u32(Reg.status))
```
**Bootstrap status:** the conversion is not implemented yet; `u32(Reg.status)` is still E0012
(ROADMAP).

### enum with payloads (tagged union — Swift-style associated values)
```opossum
enum Shape {
  circle(f32)
  rect(w: f32, h: f32)     // payloads may be labelled
  point
}
let s = Shape.rect(3, 4)
let t = Shape.rect(h: 4, w: 3)   // same value: w = 3, h = 4
// destructure with switch (see §8)
```
Payload labels bind like named arguments (§7): positional payloads first, then labelled ones
in any order, each payload exactly once.

### union (untagged, bare-metal interop only)
```opossum
union Word {
  u: u32
  bytes: [4]byte
}
```

### protocol (interfaces — Swift protocols)
```opossum
protocol Drawable {
  func draw(self, screen: *Screen)
  func bounds(self) -> Rect
}

// a struct declares conformance with `: Protocol`
struct Sprite: Drawable {
  pos: Point
  func draw(self, screen: *Screen) { ... }
  func bounds(self) -> Rect { ... }
}

// or add conformance to an existing type later
extend Rect: Drawable {
  func draw(self, screen: *Screen) { ... }
  func bounds(self) -> Rect { return self }
}
```
A protocol can be used **two ways, and the syntax shows which cost you pay**:
```opossum
func render<T: Drawable>(items: []T, screen: *Screen) { ... }  // static: monomorphized, fast
func render(items: []Drawable, screen: *Screen) { ... }        // dynamic: boxed, flexible
```

---

## 10. Optionals & error handling

### Optionals — `T?`
The optional marker is a **postfix `?`** on the type (Swift-style): `i32?`, `Config?`, `*Node?`.
```opossum
var maybe: i32? = null
maybe = 7

// unwrap with a default
let n = maybe orelse 0

// unwrap by binding (if-let)
if let value = maybe {
  use(value)        // value: i32 here
}

// optional chaining
let len = user?.profile?.name?.length    // i32?

// compare with a value: the payload is compared
if maybe == 7 { ... }   // true only when maybe holds 7
if maybe != 7 { ... }   // true when maybe is null or holds something else
```
The value compared with an optional has the payload's type.

### Errors — `throws` (Swift-style surface; errors are values under the hood)
A function that can fail is marked `throws`. Use `throw` to raise, `try` to propagate,
`catch` to handle.
```opossum
// declare an error set
error FileError { NotFound, PermissionDenied, IsDirectory }

// `throws` before `-> T`; `throws` alone means "can fail, returns void"
func readAll(fs: FileSystem, path: string) throws -> string {
  let f = try fs.open(path)     // `try` propagates the error upward
  defer f.close()
  return f.readToEnd()
}

// raise an error with `throw`
func mustPositive(n: i32) throws -> i32 {
  if n < 0 { throw error.Negative }
  return n
}

// handle with `catch (e)`
let text = readAll(fs, "a.txt") catch (e) {
  log(format("failed: {}", e))
  return
}

// catch with a default value
let text = readAll(fs, "a.txt") catch "default contents"

// errdefer: cleanup that runs only on the error path
func build(alloc: Allocator) throws -> Thing {
  let t = try alloc.create(Thing)
  errdefer alloc.destroy(t)     // runs only if a later `try`/`throw` fails
  try t.init()
  return t
}
```
An error value is always written `error.Name`, in a `throw` and in a comparison alike. The
set's name is a type, not a prefix for its values: `throw FileError.NotFound` is a compile
error; write `throw error.NotFound`.

`defer`s run last-registered first. A `return` computes its value before they run, so
`defer { x = 5 }` does not change what `return x` returns. An error that leaves through `try`
or `throw` runs the `defer`s and `errdefer`s alike.

A `defer` or `errdefer` inside a loop, at any depth of the loop's body, belongs to the turn of
the loop that reaches it, as in Zig: it runs when that turn ends, whether the body finishes or
a `continue`, `break`, `return` or error leaves it, last-registered first with the turn's other
`defer`s and before the function's own. A `defer` the turn did not reach does not run. An
`errdefer` in a loop runs only when an error leaves the function during that turn. A lambda
written in the loop has a body of its own.
```opossum
for i in 0..<3 {
  defer { println(format("end of turn {}", i)) }
  println(format("turn {}", i))
}
// turn 0, end of turn 0, turn 1, end of turn 1, turn 2, end of turn 2
```
**Bootstrap status:** not implemented yet; a `defer` or `errdefer` inside a loop is still a
compile error (E0074) in every backend (ROADMAP).

---

## 11. Memory

Recall (§5) that most data is **value types** stored inline and needing no management. This
section is about the data you *do* put on the heap.

### 11a. `app` profile — ARC, automatic
Heap allocations (explicit boxes, growable collections, strings) are reference-counted: the
compiler frees them when the last reference goes away. No `free`, no GC pauses.
```opossum
profile app

func loadConfig(fs: FileSystem, path: string) throws -> Config {
  let text = try fs.readAll(path)   // heap string: released automatically when unused
  return parse(text)
}
```
A string literal is not on the heap and is never freed. `arcLive()` is the number of heap
boxes alive and `strLive()` the number of heap strings alive, so a test can show that nothing
leaked:
```opossum
func greet(n: i64) { println(format("hi {}", n)) }

let before = strLive()
greet(1)
assert(strLive() == before)   // the format() result was freed when greet returned
```
Break reference **cycles** with `weak` (the one rule to learn):
```opossum
struct Node {
  value: i32
  next: *Node?          // strong
  weak parent: *Node?   // weak — does not keep parent alive, prevents cycles
}
```

### 11b. `core` profile — explicit, predictable
No ARC. You pass an `Allocator` and free with `defer`. Zero hidden cost — safe inside
interrupt handlers.
```opossum
profile core

func handleRequest(alloc: Allocator) throws {
  let buf = try alloc.alloc(byte, 4096)
  defer alloc.free(buf)
  // ... no hidden allocations anywhere in here ...
}
```

### 11c. Arenas — available in **both** profiles
Allocate fast into a pool, free the whole pool at once. Great for per-request / per-frame work.
```opossum
var arena = Arena.init(parentAlloc)
defer arena.deinit()              // frees everything at once
let a = arena.alloc(...)
let b = arena.alloc(...)          // no individual frees needed
```

### 11d. Pointers, slices, arrays
```opossum
let p:  *i32          // single-item pointer
let q:  *i32?         // optional (nullable) pointer  =  (*i32)?
let cp: *const i32    // pointer to immutable
let v:  *volatile u32 // volatile pointer (MMIO — never optimized away)
let m:  [*]u8         // many-item pointer (C interop / raw memory)

let addr = &x         // address-of
let val  = *p         // dereference
p.field               // auto-derefs (Go-style)

let arr: [4]i32 = [1, 2, 3, 4]   // fixed array, length in the type (value type, inline)
let sl:  []i32 = arr[1..<3]      // slice = ptr + len  → [2, 3]
sl.len                            // length: an i64
sl[0]                             // indexing (bounds-checked in debug)
```
A length is an `i64`, as Go's `len` is an `int`: `.len` of a string, an array, a slice, a
`List`, a `Map` or a `Channel`. So is a position the language hands back: the index `i` of
`for (i, v) in xs.enumerate()`, and what `s.indexOf(…)` and `s.lastIndexOf(…)` return (an
`i64?`). A constant adapts to a length; any other integer type needs a conversion,
`i32(sl.len)`. An index may be any integer type; a float, a bool or an enum value is a compile
error.

An array literal with no declared type has its elements' type. Constants alone make it an
array of `i64`, or of `f64` if one of them is a float (§6's defaults); otherwise the first
element with a type of its own decides, and every other element must have that type, a
constant fitting it. With a declared type, every element must have the element type. The
length in `[N]T` is a compile-time constant, a literal or a `const`. As with any `let`, an
element of a `let` array cannot be assigned.
```opossum
let xs = [200, 300]      // [2]i64
let ys = [1, 2.5]        // [2]f64
let zs = [n, 20, 30]     // with n: i8, a [3]i8; 20 and 30 must fit an i8
var w = 3
var a: [w]i64            // ❌ compile error: an array's length is a constant
```

---

## 12. Capabilities & effects (no ambient authority)

Most languages give every function *ambient authority*: any code can open a file, hit the
network, read the clock, or touch a global. That's a security hole (you can't tell what an app
can reach), a testing headache (I/O is everywhere), and a reasoning headache (hidden effects).

opossum has **no ambient authority.** Authority to touch the outside world is a *capability* —
an ordinary value you must receive before you can use it. The standard library exposes I/O only
as **methods on capability objects**; there are no global I/O functions to call. So a function's
power is fully described by its parameters:

```opossum
// PURE: no capabilities, no throws → provably cannot do I/O or fail. Trivial to test & reason about.
func sum(xs: []i32) -> i32 { ... }

// EFFECTFUL: everything it can do is right there in the signature.
func saveReport(fs: FileSystem, clock: Clock, data: Report) throws {
  let name = format("report-{}.txt", clock.now())
  let f = try fs.create(name)
  defer f.close()
  try f.writeAll(data.render())
}
```

Common capabilities: `Allocator`, `FileSystem`, `Net`, `Clock`, `Random`, `Console`. To cut
verbosity, bundle the ones a program uses into a `Context` you thread through:
```opossum
struct Context {
  alloc: Allocator
  fs:    FileSystem
  net:   Net
  clock: Clock
  rand:  Random
  io:    Console
}

func main(ctx: Context) throws {
  try saveReport(ctx.fs, ctx.clock, buildReport())
}
```
`ctx.x` names one of the `Context`'s members; any other name is a compile error. **Bootstrap
status:** the compiler's `Context` has two more, `args`, the program's arguments
(`ctx.args.get(i)` is a `string?`), and `cancel`, a channel that says the program was
cancelled; `clock`, `rand` and `alloc` are refused as not supported yet.

This single rule pays off four ways:
- **Security (OS-critical):** a sandboxed app is simply not handed a `Net`, so it *provably
  cannot* reach the network — enforced by construction, not by a policy file. The kernel grants
  each process exactly the capabilities it should have.
- **Testability:** pass a `FakeFileSystem`, an in-memory store, a fixed `Clock`, a seeded
  `Random` → tests are deterministic, fast, and need no real I/O.
- **Locality / AI:** an agent (or human) can see a function's entire effect surface from its
  signature, and can edit it safely without spelunking the codebase.
- **Scale:** the dependency graph is explicit — you can see what a change touches.

(In `core`, hardware access at the very bottom is still raw MMIO via volatile pointers (§14);
capabilities are the discipline for everything built on top of that.)

---

## 13. Generics & compile-time (`comp`)

### Surface generics — `<T>` (Swift/Go feel)
```opossum
struct List<T> {
  items: []T
  len:   usize
  pub func push(self: *List<T>, alloc: Allocator, value: T) throws { ... }
}

func max<T>(a: T, b: T) -> T {
  return if a > b { a } else { b }
}

let xs: List<i32> = List<i32>{}
let m = max(3, 9)        // T inferred
```

### Compile-time code — `comp`
`<T>` is sugar; underneath, types are ordinary **values** you can compute at compile time.
Power users get the full Zig `comptime` engine:
```opossum
// the desugaring: List<T> is really a function from a type to a type
func List(comp T: type) -> type {
  return struct {
    items: []T
    len:   usize
  }
}

// compile-time constants & branching
const PAGE_SIZE = 4096
comp if target.arch == .aarch64 {
  const CACHE_LINE = 64
}

// reflection over a type at compile time
func fieldNames(comp T: type) -> [][]const byte {
  comp {
    var names: [][]const byte = []
    for f in typeInfo(T).fields { names.append(f.name) }
    return names
  }
}
```

**Bootstrap status.** The bootstrap compiler implements `comp` as an integer/bool
constant-folder that runs a small AST interpreter at compile time:
```opossum
const KB    = comp 1 << 10        // literal + arithmetic folding
const MB    = comp KB * 1024      // references to other consts
const FACT5 = comp fact(5)        // calls to pure int functions (recursion)
const G     = comp gcd(48, 36)    // ...including if / while / let / assign
comp if target.arch == .aarch64 { const CACHE_LINE = 64 }   // conditional compilation

const SUMSQ = comp {              // comp {} execution block → folds to its return
  var t = 0  var i = 1
  while i <= 5 { t = t + i*i  i = i + 1 }
  return t
}
const N = comp fieldCount(Vec3)  // reflection intrinsics: fieldCount / sizeOf / alignOf / typeName
```
A shared step budget bounds evaluation, so a runaway `comp` computation fails the fold
(degrading to a normal runtime call) rather than hanging the compiler.

**Types-as-values** work at the definitional level — a function computes and returns a type:
```opossum
func Pair(comp T: type) -> type { return struct { first: T  second: T } }
let p = Pair(i32){ first: 3, second: 4 }   // call-style instantiation
let q = Pair<i32>{ first: 3, second: 4 }   // …or the familiar <>-style
```
These lower to generic structs, so existing monomorphization instantiates them. NOT yet done: type
*computation* (conditionals over types, calling one type-function from another, `typeInfo` reflection
over field lists) and compile-time floats/strings/aggregates.

---

## 14. Modules, imports, visibility

```opossum
// import a whole module
import std.collections
let list = std.collections.List<i32>{}

// selective import (JS-style)
import { List, Map } from std.collections

// aliased
import std.collections as col

// re-export
pub import { Allocator } from std.mem
```
- One file = one module. A folder with a JSON manifest at its root, in the style of npm's
  `package.json`, is a package (decided 2026-11-17; the file's name and fields are settled with
  the package manager).
- `pub` makes a declaration visible outside its module; default is module-private. This is the
  API boundary the rest of the codebase (and the security model) depends on.
- **Bootstrap status:** all four forms above work in both bootstrap backends (`opo run` and
  `opo native`/`obj`/`elf`). `a.b` resolves to `a/b.opo`, searched upward from the importing
  file's directory, so `std` is only found from inside the repo; transitive imports are
  followed and deduped. A module with no matching `.opo` names a builtin the runtime provides
  (`std.collections`, `std.io`, …). The shipped stdlib lives in `<repo>/std/` (only
  `std/math.opo` so far). `pub` is enforced: importing a private declaration is E0046, and a
  struct literal or private-field access from another module is E0047. The self-hosted
  compiler resolves only selective `{ … }` imports, and enforces `pub` the same way. Packages
  are not implemented.
- Modules expose **pure code and types**; doing I/O still requires a capability (§12), so a
  plain `import` can never grant ambient authority.
- Entry point: `func main(ctx: Context) throws` (app), or an `@export`-ed symbol (kernel, §15).

---

## 15. Bare-metal / OS features (the `core` toolbox)

These are why opossum can write a kernel. Attributes use `@name` (Swift-style).

```opossum
// packed struct — exact bit layout, for registers & protocols
packed struct PageEntry {
  present:  bool      // 1 bit
  writable: bool      // 1 bit
  _unused:  u10
  addr:     u52
}

// memory-mapped I/O via volatile pointers
const UART0: *volatile u32 = ptrFromInt(0x0900_0000)
func putc(c: byte) {
  *UART0 = c          // volatile store — never elided/reordered
}

// inline assembly (ARM aarch64)
func currentEL() -> u64 {
  return asm volatile (
    "mrs {out}, CurrentEL",
    out: u64,
  )
}

// no-prologue function (boot, context switch)
@naked
func _start() {
  asm volatile ("ldr x0, =__stack_top; mov sp, x0; bl kmain")
}

// interrupt handler — correct entry/exit sequence emitted by the compiler
@interrupt
func irqHandler(frame: *TrapFrame) { ... }

// export a symbol for the linker (kernel entry, syscalls)
@export("kmain")
func kmain() -> never { ... }

// other attributes
@align(4096) var page_table: [512]PageEntry
@inline func fast() { ... }
@noreturn func panic(msg: string) -> never { ... }
@extern func memcpy(dst: *byte, src: *const byte, n: usize) -> *byte
@section(".boot") func early() { ... }
```

Useful builtins (lowercase, no `@`, to keep it clean):
```
sizeOf(T)  alignOf(T)  typeInfo(T)  ptrFromInt(n)  intFromPtr(p)
bitCast(value, T)  volatileLoad(p)  volatileStore(p, v)  fence()
```
The attributes are the eight above: `@naked`, `@interrupt`, `@export`, `@align`, `@inline`,
`@noreturn`, `@extern` and `@section`. Any other is a compile error. An attribute comes before
what it marks: a top-level item, a method, a field or a member binding
(`struct Frame { @align(16) regs: [31]u64 }`).

**Bootstrap status:** an attribute is never ignored. The C backend lowers `@extern` on a
function declared without a body and `@export("symbol")` on a function other than `main`;
the native backend lowers `@extern`. `@inline` on a function or a method is accepted as a
hint, and `@noreturn` on one whose result is `never`. Every other use of an attribute, any
attribute on a field or a member binding, and `packed struct` are refused at compile time
(E9001) until they are implemented.

---

## 16. Concurrency (`app` profile) — goroutines & channels

Apps get Go-style lightweight concurrency: `go` spawns a task, channels carry values between
tasks. The `app` runtime multiplexes tasks onto kernel threads. There is **no function
coloring** — any function can be spawned with `go`, unlike `async`/`await`. (The `core`
kernel does **not** get `go`/channels; it uses raw threads and the primitives it exports.)

```opossum
// a channel typed by what it carries; optional buffer size
let jobs    = Channel<Job>(buffer: 100)
let results = Channel<Result>()           // unbuffered (rendezvous)

// `go` spawns a concurrent task — any func, no special signature needed
go worker(jobs, results)

// send and receive with <-      (send: ch <- v   receive: v = <- ch)
jobs <- Job{ id: 1 }
let r = <- results

// receiving in a for-loop drains the channel until it is closed
for r in results { handle(r) }

// select waits on whichever channel is ready first
select {
  job = <- jobs => process(job)
  <- quit       => return
  else          => idle()        // optional: runs if nothing is ready right now
}
```

Discipline (Go's rule): *share memory by communicating.* Prefer passing ownership through a
channel over sharing a `var` behind a lock. When you must share, guard it — `std.sync`
provides `Mutex`, `Atomic<T>`, and friends.

---

## 17. Reliability & correctness model

opossum separates two kinds of "something went wrong" and never mixes them:

| | **Bug** (your code is wrong) | **Environmental failure** (the world) |
|---|---|---|
| e.g. | broken invariant, index out of bounds, divide-by-zero from a logic error | file renamed, not found, corrupt data, disk full, bad packet |
| channel | `assert` / contracts → **trap** (contained) | `throws` + `try`/`catch` (recover) |
| stance | **offense**: assume invariants hold, fail fast to catch the bug in dev | **defense**: trust nothing, handle every case |

**The rule:** validate at the **boundary**, then carry the proof in the **type** so the
interior never has to re-check. Defense lives at the edges; offense lives in the core.

### Refinement types — validate once, prove forever
```opossum
struct NonZero {
  value: i32
  pub func from(v: i32) -> NonZero? {       // the ONLY way to construct one
    if v == 0 { return null }
    return NonZero{ value: v }
  }
}

// cannot be called with zero — enforced by the compiler, zero runtime cost in the core
func divide(a: i32, b: NonZero) -> i32 { return a / b.value }
```
`from` is the only way because `value` is not `pub` (§14): outside its module, a struct
literal, a read or write of `value`, and a zero-filled `NonZero` (`var z: NonZero`, an array
of them, a struct holding one) are compile errors. A private field with a default may be left
out, and the module itself may zero-fill its own struct.

### Contracts — `requires` / `ensures` (proof when possible, trap otherwise)
```opossum
func divide(a: i32, b: i32) -> i32
  requires b != 0            // proven at compile time when the compiler can;
  ensures  result * b == a   // otherwise a contained runtime trap. Doubles as spec + test.
{
  return a / b
}
```
A clause is a `bool`. `requires` is checked on entry. `ensures` is checked on every normal
return, after the return value is computed and after the function's `defer`s have run, so it
sees what the caller will; there `result` is the returned value, of the declared result type.
A `throws` function's clauses are checked only when it returns: a thrown error is not a result.
`result` cannot appear in a `requires`, or in the `ensures` of a function that returns nothing.
A clause is checked in its function's body, so one on a function without a body (`@extern`, a
protocol requirement) is a compile error. A failed clause traps, naming it:
`opossum: requires failed at f.opo:3:3`. `comp` folds a call only when its clauses hold.

### `assert` — interior invariants
```opossum
assert(self.head < self.cap)   // false ⇒ a bug ⇒ traps (contained); never silently continues
```

### Fault isolation — why the OS never crashes
Even a perfect language leaves a residue (hardware faults, the halting problem). So the
*architecture* contains them:
- Every app runs in its own hardware-protected address space — a bug in one app cannot
  touch another's memory or the kernel.
- A panic kills **one process/component**, not the system.
- Drivers run as isolated components (microkernel-leaning), so a buggy driver can't take
  the OS down with it.

Worked examples:
- **Rename a file while editing it** → *not a bug.* The editor holds an inode/capability
  handle (not a path), and file ops `throws`; a stale handle yields `error.Stale`, handled
  gracefully. No crash.
- **Another program corrupts your open image** → memory protection makes cross-process writes
  impossible. Corrupt *data on disk* is caught by the decoder, which treats all input as
  untrusted and `throws error.CorruptData`; the viewer shows an error instead of crashing.
  **Parsers/decoders are pure defense — fuzz them (§19).**

### Bug classes eliminated by construction
No null derefs (optionals) · no buffer overflows (bounds-checked slices) · no use-after-free
(ARC at edges, explicit lifetimes in core) · no data races (ownership + channels) · no silent
integer overflow (trapping) · no silent numeric coercion (§6) · no uninitialized reads
(zero-init) · no invalid states (sum types + refinement types) · no ambient authority (§12).

---

## 18. Toolchain & AI-ergonomics

The toolchain is part of the language design, not an afterthought — it's what makes the
write → compile → fix loop fast for both humans and agents. All of it ships in one binary, `opo`.

### Canonical formatter — `opo fmt`
One built-in, **non-configurable** style (like `gofmt`). No style debates, no per-project
config, and every diff is minimal — which keeps reviews clean and keeps AI-generated code
consistent with everything around it.

### Structured diagnostics + fix-its
Every error has a stable code, a precise source span, and (where possible) a suggested fix.
Human-readable by default, machine-readable on demand (`opo build --diagnostics=json`) so an
agent can parse and act on errors directly:
```
error[E0142]: cannot mix i32 and i64 in `+`
  --> net/server.opo:42:18
   |
42 |   send(socket, length)
   |                ^^^^^^ this is i64, but `send` expects i32
   = fix: wrap with an explicit conversion → `i32(length)`
```

### Compiler-as-library / query API
The compiler is usable as a library (`libopossum`) and answers semantic queries an editor or
agent can ask instead of guessing — `opo query type-at FILE:LINE:COL`, `opo query callers SYM`,
`opo query defs SYM`. Because the language has locality + strict types, these answers are exact,
and automated renames/refactors are **safe** across a large codebase.

### Built-in test runner — `opo test`
Tests live next to the code. The runner is fast, parallel, and deterministic (no hidden global
state — capabilities are injected, §12).
```opossum
test "sum adds positives" {
  assert(sum([1, 2, 3]) == 6)
}

// property-based: the runner generates inputs and shrinks failures
test "reverse is its own inverse" forall (xs: []i32) {
  assert(reverse(reverse(xs)) == xs)
}
```

### Built-in fuzzer — `opo fuzz`
First-class fuzzing, aimed especially at parsers/decoders and any code that eats untrusted
input (the defensive boundary of §17). A fuzz target must never trap/crash — only return or
`throw`.
```opossum
fuzz "png decoder survives any input" (input: []byte) {
  _ = decodePng(input) catch {}   // malformed input must error, never crash
}
```
A fuzz target takes one `[]byte`. `opo test` runs each target too, as `go test` runs a seed
corpus: on a fixed set of 16 inputs, the same every run (edge cases such as empty input, a NUL,
`0xff` and truncated UTF-8, then pseudo-random bytes). Each test and each input runs in a
process of its own, so a trap fails that test, by name, and the rest still run.

**Bootstrap status:** `forall` property tests are refused (E9001), since nothing generates
their inputs yet, and there is no `opo fuzz`, which would search for new inputs, either.

### Contracts as machine-checkable spec
`requires`/`ensures` (§17) double as a specification an agent can write code *toward* and the
compiler/test-runner can verify — a built-in correctness oracle, not just documentation.

### Deterministic, hermetic builds
Dependencies are content-pinned (inherited from Zig's package hashing) and builds are
reproducible: the same inputs always produce the same binary. No "works on my machine."

---

## 19. Two complete examples

### A tiny kernel hello (core profile)
```opossum
profile core
import std.arch.aarch64 as cpu

const UART0: *volatile u32 = ptrFromInt(0x0900_0000)

func puts(s: string) {
  for c in s { *UART0 = c }
}

@export("kmain")
func kmain() -> never {
  puts("opossum kernel up\n")
  loop { cpu.wfi() }     // wait-for-interrupt
}
```

### A small app (app profile)
```opossum
profile app

// every effect this program has is visible: it reads files and prints. That's all.
func main(ctx: Context) throws {
  let lines = try ctx.fs.readAll("notes.txt")   // ARC: freed automatically
  var count = 0
  for line in lines.split("\n") {
    if line.startsWith("TODO") { count += 1 }
  }
  ctx.io.println(format("open todos: {}", count))
}

test "counts TODO lines" {
  var fs = FakeFileSystem{}
  fs.put("notes.txt", "TODO a\nx\nTODO b\n")
  let ctx = Context.forTest(fs)     // deterministic: fake fs, no real I/O
  try main(ctx)
  // assert on fake io output ...
}
```

---

## 20. Decisions locked & remaining questions

**Locked so far:**
- Simple/clear over expressive; mirrors JS, Go, Swift.
- Function keyword → **`func`**; body always uses explicit **`return`**.
- Compile-time constant keyword → **`const`** (shorthand for `comp let`).
- Anonymous functions → **lambdas**, `(x) => expr` or `(x) => { ...; return v }`.
- Optionals → **postfix `T?`**. Ranges → **`a..<b`** / **`a..=b`**.
- Errors → **`throws` / `throw` / `try` / `catch (e)`** (values underneath).
- String formatting → **`format(...)`** builtin. Pattern matching → **`switch`**.
- Concurrency → **Go-style `go` + channels**. Parameters → **immutable, no `var`**.
- Conditions → **strict `bool`**, no truthiness.
- **Value types by default**; heap is opt-in.
- **No implicit numeric coercion**; explicit `T(x)` conversions; no operator overloading (v1).
- **Untyped constants** are exact and take a type only where used, `i64`/`f64` by default;
  a shift count may have any integer type (§6, as in Go).
- **Composition only** — no implementation inheritance; protocols for polymorphism, with
  static (`<T: P>`) vs dynamic (`[]P`) dispatch made explicit.
- **Capabilities, not ambient authority** — I/O requires a passed capability; `Context` bundle.
- **Toolchain is first-class:** canonical `opo fmt`, structured diagnostics + fix-its,
  compiler query API, built-in `opo test` (+ property tests) and `opo fuzz`, deterministic builds.
- Reliability → refinement types + `requires`/`ensures` + `assert`; defense at the boundary,
  offense in the interior; fault isolation at the OS level.
- File/package extension → **`.opo`**.
- A float constant that meets an `f32` → **is an `f32`**, rounded to nearest, so
  `f == 0.1` holds for `let f: f32 = 0.1` (§6, as in Go; decided 2026-11-01).
- A `defer` or `errdefer` inside a loop → **runs at the end of each turn of the loop**, as in
  Zig (§10; decided 2026-11-17, replacing 2026-11-01's "a compile error, for now", which the
  compiler still enforces until it is implemented).
- `<<` that shifts set bits out of the type → **drops them, no trap**, as in Go and Rust (§6;
  decided 2026-11-17).
- An enum declared with an integer type → **converts to that type**, `u32(Reg.status)`; a
  plain enum still has no conversion (§9; decided 2026-11-17).
- Structs with optional or fixed-array fields → **get structural `==`** (§9; decided
  2026-11-17).
- Packages → **a folder with a JSON manifest**, in the style of npm's `package.json`, not a
  `mod.opo` (§14; decided 2026-11-17).

**Still open:**
- Channel direction types (`<-chan` / `chan<-`?) and full `select` semantics.
- Grapheme-cluster handling lives in `std.unicode` — confirm the API shape later.
- How far to push compile-time contract *proving* (full SPARK/Dafny-style vs. best-effort).
- The `format` mini-language (`{}` positional, named args, width/precision specifiers).
- Capability granularity & the exact `Context`/`std` API surface.
- The package manifest's file name and fields (§14).
- Whether/how to allow narrow operator overloading for numeric/vector/matrix types.

---

*Implementation status and the remaining work, in dependency order, are in
[`ROADMAP.md`](ROADMAP.md).*
