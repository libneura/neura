<!-- Generated from docs/lang/Modules.md by scripts/generate-wiki.py. Edit that file, not this one. -->
# Modules

[Wiki home](https://github.com/libneura/neura/wiki) · [Language overview](https://github.com/libneura/neura/wiki/Overview) · [Feature status and open decisions](https://github.com/libneura/neura/wiki/Status)

A module groups related values, functions, and types under a name. Members marked `export` form its public interface; other members are internal to the module. Access an exported member with `Module.member`.

<!-- example: check -->
```neura
let Logger = module (
    export let default_level: string = "INFO";
    export let log = func(message: string) -> void;
);
```

A module can also export types and functions with implementations. A function signature without a body, such as `log` above, expresses an interface requirement. A module inheriting that interface supplies the implementation.

## Imports

An import is a statement, written at the top of a file or directly in a module body. `import Std.Io.Console;` binds the last segment of the path, `Console`; `as` binds another name, normally a short local alias:

<!-- example: check -->
```neura
import Std.Io.Console as console;
console.print_line("Hello");
```

An import alias shares the file's scope with the members the file declares, so choose an alias that no member of the file uses.

`import * from Module;` makes an imported module's exports available by
their unqualified names in the file or module that holds it. It binds no
name of its own: to keep a name for the module as well, write a second
statement that imports it.

<!-- example: check -->
```neura
import Std.Time.Clock as clock;
import * from Std.Time.Clock;
import * from Std.Time.Duration;

let zero: Duration = Zero;
let current_clock: Clock? = nil;
```

`import * from Std.Time.*;` promotes exports from the immediate
modules in the `Std.Time` directory. Wildcard imports do not recurse into
subdirectories, and cannot import internal standard library modules from
project source. Declarations and local bindings take precedence over
promoted names. Referring to a name provided by multiple promoted modules in
the same scope is an error. A promoted export remains qualified in its
defining module and is not automatically re-exported.

`import { A, B as C } from Module;` promotes only the names it lists, the
second under the name `C`. A listed name that the module does not export is
`E0711`.

<!-- example: check -->
```neura
import { Duration, of_seconds as seconds } from Std.Time.Duration;

let timeout: Duration = seconds(30);
```

`import ModuleName as _;` records the initialization dependency without
bringing any names into scope. For an ordinary value, `let _ = expression;`
evaluates the expression once and discards the result. This works for local,
file, and module bindings. Each occurrence has no name to read or redeclare.

An import statement anywhere else, such as in a class body or a function body, is `E0704`, and so is `import` written as a value, as in `let console = import Std.Io.Console;`. The forms are:

| Statement | Binds |
| --- | --- |
| `import Std.Io.Console;` | `Console` |
| `import Std.Io.Console as console;` | `console` (`as _` binds nothing) |
| `import "lib/stats.nir" as stats;` | `stats`; an artifact without a selector needs `as` (`E0712`) |
| `import "lib/stats.nir".Helpers;` | `Helpers`, the selected module's name |
| `import c("mathops.h", "libmathops.a") as mathops;` | `mathops`; a C header needs `as` (`E0712`) |
| `import * from Std.Time.Duration;` | every export of the module, or with `.*` of the modules under a prefix |
| `import { Duration, Zero as Nothing } from Std.Time.Duration;` | the listed exports |
| `import extensions from App.Words;` | nothing; it enables the module's [extension functions](#extension-sets) |

`import` and `as` are keywords. `c`, `from` and `extensions` are words only in these places: `c` directly after `import` and before `(`, `extensions` directly after `import` and before `from`, and `from` after the `*`, the `}` or `extensions` of an import. A module path segment that is a reserved word, a listed name imported bare that is one, and an alias that is one are `E0284`. `_` is an alias only after a module, an artifact or a C header: in a list it would bind nothing, and is `E0202`. The retired expression form `import:Path` is `E0275`, whose fix writes these statements.

For project-local modules, the qualified-name and file layout convention is described in [Project structure](ProjectStructure). The [multi-file example](https://github.com/libneura/neura/blob/main/examples/modules/multi-file/main.nra) shows a project module importing another project module.

### C headers

`import c("header.h", "library.a", ...) as name;` imports a C header and links any static libraries or object files named after it. The compiler generates the module from the header's declarations; [Foreign interop](ForeignInterop#c-imports) defines the mapping and the native library the image carries.

<!-- example: fragment: imports mathops.h and libmathops.a, which the page does not provide -->
```neura
import c("mathops.h", "libmathops.a") as mathops;
import c("stdlib.h") as clib;
```

### Prebuilt NeuraIR modules

Use a quoted path to import a module from a prebuilt `.nir` artifact. Select a top-level project module after the closing quote when the artifact bundles several.

<!-- example: fragment: imports lib/stats.nir, a prebuilt module the page does not provide -->
```neura
import "lib/stats.nir" as stats;
import "lib/stats.nir".Helpers as helpers;
```

Without a selector, the compiler chooses the module whose source filename convention matches the artifact's filename. If none matches, it uses the sole top-level project module when there is exactly one. Relative paths are searched beside the importing file and in its `-I` roots. More than one candidate is an error. For a named project import such as `import Stats;`, the compiler looks for `stats.nra` first and falls back to `stats.nir` if there is no source candidate. Wildcard imports enumerate source modules.

To package a library, write it as an ordinary module and run `neura emit-ir stats.nra -o lib/stats.nir`. The artifact includes its dependencies, compiled code, types, and initializers. It exposes the module's exported members with the same access rules as a source import. During compilation, compatible copies of a shared dependency join into one definition with one type identity and one initialization. Project dependencies share identity when the recorded source paths match. Incompatible copies or a project source included directly and through an artifact produce an error.

The compiler checks bundled standard library definitions against the installed library. Import `Std.*` by its usual source name. Build an importable library without a program entry implementation when the consuming application defines its own entry.

The executable and any newly emitted `.nir` contain the linked program. They can be built or run later without reopening the imported artifacts. [NeuraIR format](NirFormat)

### Standard library imports

The compiler reserves the `Std` namespace. Installed tools resolve `Std.*` below their installation's `share/neura/stdlib` directory. A checkout build can also resolve them from the checkout's `stdlib` directory. Project files and `-I` roots cannot supply replacements for these imports. Imports with an `Internal` component are accessible only from standard library files. The same limits hold for code that does not come from source: a body outside the standard library's files, in a `.nir` file built directly or imported as an artifact, may not name a standard library declaration that source could not name (one of a module with an `Internal` component, one that is not exported, or one tagged `.Internal` or inside a tagged declaration, unless an exported library alias names it), and may reach a member through a value only when the member is exported and not tagged `.Internal`; the compiler refuses such a file with `E0899` ([NeuraIR](Project#neurair-and-optimization)).

The [`.Internal` tag](Tags#internal) gives a single declaration the same limit. An internal declaration of the standard library is usable only inside the standard library; an internal declaration of a project is usable only from files in its file's directory and the directories below it, which are its own module, its sibling modules, and their children ([Project structure](ProjectStructure)). With `export`, an internal member is visible to the other modules of its library and hidden from the programs that import the library. A use from outside is error `E0911`. The rule also applies to a module imported from a prebuilt `.nir` artifact, which records its tags.

A module in that source tree may bind a bodyless, non-generic function to a versioned host service.

<!-- example: fragment: a host binding, which the compiler accepts only inside a module of the trusted standard library -->
```neura
let Console = module (
    const WriteResult = enum (Ok, Error(uint32));
    let write_line = func(message: string) -> WriteResult host("neura.console.write_line", 1);
);
```

The result enum has exactly two variants. `Ok` represents success without a value and `Ok(T)` represents success with one value. `Error(uint32)` carries the host error code. Supported host data include Boolean and numeric values, strings, arrays, lists, and tuples made of supported types. The runner must register the named service with the matching version and signature. The compiler emits imports only for bindings reached by the built program. [NVM](NVM#host-calls-and-standard-output) defines value transfer and continuation behavior.

A bodyless function in that tree may instead end in `kernel("neura.area.name", version)`, which binds it to a built-in C [kernel](Kernels): a deterministic, pure function that the runtime calls in place of Neura code, with no capability and no host request. The compiler checks the signature against its kernel table (`E0780` to `E0783`), and [Stdlib, P2a](Stdlib-Design#p2a-kernel-bindings-in-source) lists the modules that use kernels.

A module in that tree may also mark a function with a block body as a host callback, which a host service may call while it serves a request:

<!-- example: fragment: a host callback with an ellipsis for its body, accepted only inside a module of the trusted standard library -->
```neura
let Upcalls = module (
    let dispatch = func(stub: int64, arguments: List<uint8>) -> List<uint8> {
        ...
    } callback("neura.ffi.upcall", 1);
);
```

A callback is a non-generic module function whose parameters are host data and whose result is host data or void. The image includes a callback when the built program reaches a member of the module that declares it, and records it in the `CALB` table ([NVR](NVR#imports-and-optional-source-maps)). `Std.DynamicForeign` uses one for [upcalls](ForeignInterop#upcalls).

### Extension sets

`extension const name = func(receiver: T, ...) ...;` declares an extension function in a file or a module. It is written `const` wherever it stands, also in a `let` module, because it is called by its receiver's type and never overridden; `extension let` is [E0582](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0582.md). It is an ordinary function, callable as one, that may also be called as a member of its first parameter's type. `import extensions from Module;` enables the extension functions the module exports, in the file or module that contains the statement. It binds no name; an ordinary import names the module for qualified calls.

<!-- example: fragment: two files; the second imports the first as App.Words -->
```neura
// In app/words.nra:
let Words = module (
    export extension const shout = func(text: string, marks: int = 1) -> string {
        return text + "!";
    };
);

// In a file that uses it:
import App.Words as words;
import extensions from App.Words;

let loud = "ready".shout();
let same = words.shout("ready", marks: 2);
```

| Rule | Detail |
| --- | --- |
| A file or module enables its own extension functions and those of the modules it names in `import extensions from`. | A plain `import` enables nothing. Enabling is not inherited by importers, not exported, and not available in a function body. A module without extension functions is still imported. |
| `value.name(arguments)` looks for an extension function last. | On the static type of `value`: an accessible member of the type or its bases and an intrinsic member, then a function of the [primitive companion](Types#primitive-companions), then the enabled extension functions named `name` whose first parameter accepts the receiver: an equal type, a base class or interface of it, the referent of a `&T`, or a type that [inference](Polymorphism#type-argument-inference) solves. The first step that finds something wins, so a member of the same name hides an extension function, and a private member, which is not accessible outside its class, does not. |
| Two enabled extension functions that accept the receiver are `E0315`. | Whatever the order of the imports and however the receiver types relate. The qualified call `alias.name(value, ...)` is the way out, through the alias of an import of the set's module; a set enabled without such an import needs one written beside it. The alternatives of one `or func` group are one function, chosen by the overload rules. Without a set that enables it, the member is unknown (`E0305`), with a help naming the set when an imported module exports one. |
| The call is the ordinary call `name(value, arguments)`. | The receiver is evaluated first and once, and is the first argument; named arguments and defaults apply to the others. A `C?` receiver is passed as it is, absent or not, to a first parameter of type `C?`, and nothing traps. A receiver is not lifted: a `C` receiver does not reach a first parameter `C?` ([E0305](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0305.md)), and a `C?` receiver does not reach a first parameter `C` ([E0592](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0592.md)). To change a primitive receiver, the first parameter is `&T`, and the receiver obeys the borrow rules of a `&T` argument. |
| An extension function has the access of any function of its module. | It reaches no private member of the receiver's class, adds no storage, overrides nothing, and satisfies no interface requirement. `value.name` without a call is `E0316`: an extension function is not a bound method. |
| The forms are checked as they are written. | `extension` on something that is not a function, without a parameter, in a class or a block, or with `static`, are `E0228`. A first parameter that is variadic, a bare type parameter without a bound, `void`, or a function type is `E0488`. |

`extension` is a [modifier](CoreLanguage#modifiers) and a [reserved word](CoreLanguage#reserved-words), so a call such as `path.extension()` keeps its meaning; `extensions` is a word only between `import` and `from`. A prebuilt `.nir` module marks each extension function with the `function.extension` attribute ([NeuraIR format](NirFormat#revision-110-symbol-attributes-and-deferred-initialization)), so an importer enables its set as it enables a source module's: `import "texts.nir" as texts;` then `import extensions from Texts;`, which names the module the artifact holds.

## Interfaces and inheritance

A module can inherit another module with `module:Base`. Its interface includes the inherited exports as well as its own. The derived module can implement inherited function signatures and use inherited implementations.

<!-- example: check -->
```neura
let Logger = module (
    export let default_level: string = "INFO";
    export let log = func(message: string) -> void;
);

let ConsoleLogger = module:Logger (
    export let log = func(message: string) -> void {
        // Write the message to the console.
    };
);
```

A plain declaration fulfils a bodyless signature. Use `override let` or `override const` to replace an inherited implementation. An open module can leave requirements for a provider. A `const` module must be complete at its declaration. See [Module interfaces](Module-Interfaces) for sealed modules, associated types, values, laws, module parameters and handles.

An application supplies the body of `main` in a module derived from `program.Entry`.

<!-- example: check -->
```neura
import Std.Program as program;

let App = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        return program.ExitCode.Ok;
    };
);
```

Use `override const` when the replacement binding should remain constant. For example, an implementation can fix an inherited configuration value so it cannot be reassigned accidentally:

<!-- example: check -->
```neura
let Defaults = module (
    export let timeout_ms: int32 = 1000;
);

let FixedDefaults = module:Defaults (
    export override const timeout_ms: int32 = 5000;
);
```

The constant applies to the binding; it does not by itself establish deep immutability or prohibit further inheritance. A module declared with `const`, as described below, cannot itself be inherited from.

See `examples/modules/module-interface.nra` for an interface with exported data, a class, a required function, and an inherited implementation.

A module that implements `main` can leave work to the modules that inherit it, as a library's application module does: its `main` calls a requirement, and the program's own module implements it. The image runs `main` for the one module of that line that no other module inherits, so the call reaches that module's implementation. Two modules that both inherit such a `main` are two entry points (`E0804`), and a requirement that the entry module leaves without a body cannot be called (`E0434`).

<!-- example: run -->
```neura
import Std.Io.Console as console;
import Std.Program as program;

let Server = module:program.Entry (
    export let serve = func(path: string) -> string;

    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line(serve("/"));
        return program.ExitCode.Ok;
    };
);

let Site = module:Server (
    export let serve = func(path: string) -> string => "served " + path;
);
```

```text
served /
```

See `examples/modules/inherited-entry.nra`.

### Program entry

A program implements the standard library requirement `Std.Program.Entry.main(string[]) -> ExitCode`. The compiler maps the library's `ExitCode.Ok` to process status 0, `ExitCode.Failure` to 1, and `ExitCode.Status(int)` to the supplied status. An explicit status outside 0 through 255 traps with `invalid argument: exit status`. The other variants name conventional statuses; most follow the shell convention of 128 plus the Linux number of the signal that would end a native process:

| Variant | Status | Meaning |
| --- | --- | --- |
| `SeriousFailure` | 2 | A serious failure, such as misuse of the program |
| `CommandNotFound` | 127 | A requested command was not found |
| `IllegalInstruction` | 132 | SIGILL: an illegal instruction or damaged program |
| `Breakpoint` | 133 | SIGTRAP: a breakpoint or trace trap |
| `Abort` | 134 | SIGABRT: a failed assertion or forced abort |
| `ArithmeticError` | 136 | SIGFPE: an arithmetic error, including integer division by zero and overflow |
| `OutOfMemory` | 137 | SIGKILL, as sent by an out-of-memory killer |
| `BusError` | 138 | SIGBUS: a misaligned or invalid memory access |
| `SegmentationFault` | 139 | SIGSEGV: an access to memory the program does not own |
| `CpuTimeExceeded` | 152 | SIGXCPU: the CPU time limit was exceeded |
| `FileSizeExceeded` | 153 | SIGXFSZ: the file size limit was exceeded |

SIGXCPU and SIGXFSZ are signals 24 and 25 on Linux for x86, Arm, and RISC-V, and 30 and 31 on MIPS, where a shell reports 158 and 159; Neura always uses 152 and 153. Integer division by zero raises SIGFPE (136), not SIGTRAP (133). `Std.Program.status_of(code)` returns the status a variant stands for, and `Std.Program.Process.exit` accepts either a status or an `ExitCode`. A runtime trap ends the run with the status of the variant that names its class ([Errors](Errors)). A program with more than one entry implementation is rejected, as is one where two modules inherit the module that implements `main` and no other module inherits either ([Interfaces and inheritance](#interfaces-and-inheritance)).

The former built-in `SysIo` and `Test` modules are retired. Importing either is an error that names the replacement: `Std.Io.Console` and `Std.Program` for `SysIo`, and `Std.Test` for `Test`. Images built while they existed keep running under `neura run` as long as they import only `neura.console.write_line`; images that called the retired assertion services `neura.test.assert` or `neura.test.assert_equal_int32` no longer bind, because the runner no longer provides those services.

## Constant modules

A module declared with `const` cannot be inherited from:

<!-- example: check -->
```neura
const Xyz = module (
    export let value: int32 = 1;
);

// Invalid: Xyz is a const module.
// let Derived = module:Xyz ();
```

A `let` module can be used as a base; a `const` module closes that inheritance point. This rule concerns inheritance and does not by itself specify the mutability of every member.

## Initialization

A program's files, modules, and top-level statements initialize before the entry function runs, in this order:

1. Every module or file global whose initializer is written as a literal (a number, a string, `true`, `false`, `nil`, or a fieldless enum variant) holds its value when the image loads. A number may have a leading `-`.
2. Each file runs after every file it imports. Files that do not depend on each other run in the order the compiler received them. Files that import each other, directly or through other files, form a cycle: the cycle starts once every file it imports from outside the cycle has run, and its files then run in the order the compiler received them.
3. Within a file, top-level statements, the remaining initializers of file
   globals and module members, and construction of singleton instances run
   in source order. This includes singletons declared inside classes. An
   active use during startup can also initialize a class before `main`.

Then `main` runs. The same initialization runs before each test under `neura test`.
Ordinary static field initializers follow [the declaring type's initialization
rules](Types#static-initialization).

<!-- example: fragment: imports Settings, which needs a second source file, settings.nra, that the page describes in prose -->
```neura
import Std.Io.Console as console;
import Settings as settings;   // settings.nra initializes first

console.print_line("starting");               // runs second
let banner: string = "[" + settings.label + "]";  // runs third
let Counter = class ( export let value: int32 = 0; );
let shared = new Counter();                   // runs fourth
```

Whether an initializer is a literal is decided by how it is written, not by its value: `let size: int32 = 2 * 3;` is computed at program start in source order, while `let size: int32 = 6;` is set when the image loads. Reading a global before its initializer has run, for example from a file-level statement that precedes the declaration of a module whose member it reads, is a fault that ends the run with status 139 (`SegmentationFault`, [Errors](Errors)). Within one module or file, a global cannot be read before its declaration; the frontend rejects that.

A startup trap ends the run before `main`. If a static initializer traps
during an active use, execution ends before that use completes. Cyclic imports
between files can run in the order above when every read finds an initialized
global.

### Startup blocks

`static scope { ... }` is a startup block: work that runs once per execution, before `main`, with bindings of its own. It is written among the top-level statements of a file or among the members of a module, takes no `export` and no tags, and has no `;` after its `}`. `scope` after `static` is read by context, so `static let scope = 1;`, a local named `scope`, and the `scope { }` statement of a function keep their meaning.

<!-- example: run -->
```neura
import Std.Io.Console as console;
import Std.Program as program;

let names: string[] = ["ada", "grace"];

static scope {
    let count = names.length;
    console.print_line("loaded " + count.to_string() + " names");
}

let Registry = module (
    export let size: int32 = 2;

    static scope {
        console.print_line("registry ready");
    }
);

let App = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line("main");
        return program.ExitCode.Ok;
    };
);
```

```text
loaded 2 names
registry ready
main
```

The block is an ordinary block. It runs at its place in source order among its file's initializers and top-level statements, in the order of the list above; a module's block runs where the module is written, and a file may have several. It runs whether or not anything in its file or module is used. A file or prebuilt module that several files import runs its blocks once, and a module that inherits another does not run the base's blocks again. A class whose statics are first used in a block initializes there.

The block is not inside a function. `return` in it is `E0470`, and `scope { }`, `spawn` and `select` written in it are rejected as they are at file level (`E0607`, `E0603`, `E0606`); a function that uses them may still be called from the block. A block in a function, a class, an interface, an enum or a nested block is `E0218`, and a malformed block is `E0217`. A trap in a block ends the run before `main`, and each test under `neura test` runs every block again in its fresh execution. `neura check`, `neura emit-ir`, the language server and test discovery run none. A library with startup blocks and no entry point is checked but is not runnable.
