# Possum

**Build anything on ARM/AArch64, from operating systems to apps.**

Possum is a programming language for the whole machine. The code that talks to the hardware and the app a person opens
are written in the same language, with the same syntax. It reads like Swift, Go and JavaScript, and compiles to native
ARM64 code.

The docs use its full name, opossum. The command is `opo`, and files end in `.opo`.

## Talk to the hardware

This program has no operating system under it. It writes each letter to the serial port's address, and it boots by
itself.

```swift
// uart.opo
profile core

const UART: usize = 0x0900_0000   // the serial port on QEMU's virt board

func putc(c: u8) {
  let data: *volatile u32 = ptrFromInt(UART)
  *data = u32(c)
}

func main() {
  for c in "hello from bare metal\n" {
    putc(c)
  }
}
```

```sh
opo elf uart.opo -o uart.elf
qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic -kernel uart.elf   # Ctrl-A, then X, to quit
```

`opo elf` writes the bootable file itself. It doesn't use an outside assembler, a linker or the C library.

## Write an app

Same language, one line different at the top. Memory is now managed for you.

```swift
// lines.opo
profile app

func countLines(fs: FileSystem, path: string) throws -> i64 {
  let text = try fs.readAll(path)
  var n = 0
  for c in text {
    if c == '\n' { n += 1 }
  }
  return n
}

func main(ctx: Context) {
  let path = ctx.args.get(1) orelse "notes.txt"
  let n = countLines(ctx.fs, path) catch (e) {
    ctx.io.println(format("could not read {}: {}", path, e))
    return
  }
  ctx.io.println(format("{} has {} lines", path, n))
}
```

`countLines` can read files because it was handed `fs`. A function that isn't given the file system or the network
can't reach them, so you can tell what a function touches by reading its first line.

## Do many things at once

Put `go` in front of any function to run it alongside the rest, and pass values between them over channels.

```swift
// squares.opo
profile app

func square(jobs: Channel<i64>, results: Channel<i64>) {
  for n in jobs {
    results <- n * n
  }
}

func main(ctx: Context) {
  let jobs = Channel<i64>(buffer: 10)
  let results = Channel<i64>(buffer: 10)

  for _ in 0..<4 {
    go square(jobs, results)
  }
  for n in 1..=10 {
    jobs <- n
  }
  jobs.close()

  var total = 0
  for _ in 0..<10 {
    total += <-results
  }
  ctx.io.println(format("total: {}", total))   // total: 385
}
```

## Model your data

Enums can carry values, `switch` takes them apart, generics work without type annotations at the call, and a value that
might be missing says so in its type.

```swift
// shapes.opo
profile app

enum Shape {
  circle(radius: f64)
  rect(width: f64, height: f64)
}

func area(s: Shape) -> f64 {
  return switch s {
    circle(r)  => 3.14159 * r * r
    rect(w, h) => w * h
  }
}

func largest<T>(a: T, b: T) -> T {
  if a > b { return a }
  return b
}

func half(n: i32) -> i32? {
  if n % 2 == 0 { return n / 2 }
  return null
}

func main(ctx: Context) {
  let a = area(Shape.circle(radius: 2.0))
  let b = area(Shape.rect(width: 3.0, height: 5.0))
  ctx.io.println(format("largest area: {}", largest(a, b)))   // largest area: 15
  ctx.io.println(format("half of 7: {}", half(7) orelse 0))   // half of 7: 0
}
```

## Catch mistakes early

A function can state what it needs, and tests sit next to the code they check.

```swift
// average.opo
profile app

func average(total: i64, count: i64) -> i64
  requires count > 0
{
  return total / count
}

test "average rounds down" {
  assert(average(10, 4) == 2)
}
```

Call `average(10, 0)` and the program stops at the `requires` line and tells you where it is. Numbers of different
types never mix by accident either:

```
err.opo:6:33: error[E0011]: mixing `i32` and `i64` needs an explicit conversion (e.g. `i64(x)`)
```

Array indexes are checked, integer overflow is caught, and there are no null pointers to trip over in app code.

## One language, two profiles

The first line of a file picks how much the compiler does for you. The syntax stays the same.

| | `profile core` | `profile app` |
|---|---|---|
| **For** | kernels, drivers, boot code | apps and tools |
| **Memory** | you decide: allocators, arenas, `defer` | freed for you by reference counting |
| **Hidden allocations** | none | allowed, for convenience |
| **Hardware** | direct, through volatile pointers | through what `main` is handed |

## Try it

You need a Mac with Apple silicon and Xcode's command line tools. Booting without an operating system also needs QEMU
(`brew install qemu`).

```sh
git clone https://github.com/harrisjib216/possum
cd possum
sh compiler/build.sh
alias opo="$PWD/compiler/build/opo"

opo run examples/hello.opo
```

| Command | What it does |
|---|---|
| `opo run file.opo` | Compile and run |
| `opo build file.opo -o app` | Make a native binary |
| `opo elf file.opo -o app.elf` | Make a file that boots without an operating system |
| `opo test file.opo` | Run the tests in a file |
| `opo check file.opo` | Report problems without running |
| `opo fmt file.opo -w` | Format it |

## How it's built

The compiler is written in C, with no dependencies. There are two ways through it: one turns Possum into C and hands it
to clang, and the other generates ARM64 instructions directly.

There's also a compiler [written in Possum](compiler/selfhost). It covers a smaller part of the language, which is
enough to compile itself: the copy it builds of itself produces exactly the same code it does.

## Where it stands

Possum is young and changing.

- **Working:** everything on this page, plus structs and methods, lambdas, protocols, modules, arenas and code that
  runs at compile time.
- **Next, for operating systems:** interrupt handlers, inline assembly and packed structs. The
  [kernel boot code and serial driver](examples/kernel) in the examples show how they'll look, but don't compile yet.
- **Next, for apps:** a bigger standard library. Apps are command-line programs today; graphics come later.
- **Uneven:** `opo run` supports the most. `opo elf` supports less, and says so with an error when it reaches something
  it can't do.

[The examples](examples) list what each compiler supports. [The language spec](docs/SYNTAX.md) covers the full design,
and [the roadmap](docs/ROADMAP.md) tracks what's left.

## License

[MIT](LICENSE)
