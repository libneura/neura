<!-- Generated from docs/lang/ForeignInterop.md by scripts/generate-wiki.py. Edit that file, not this one. -->
# Foreign interop

[Wiki home](https://github.com/libneura/neura/wiki) · [Language overview](https://github.com/libneura/neura/wiki/Overview) · [Feature status and open decisions](https://github.com/libneura/neura/wiki/Status)

Neura programs can call native C code in two ways. `Std.DynamicForeign`, a standard library modeled on Java's Foreign Function and Memory API, loads shared libraries at run time. A [C import](#c-imports) reads a C header at compile time and links static libraries into the image. Native code runs in the [Neura Virtual Machine](NVM)'s process as a host service. It never becomes part of the circuit. Every native operation crosses the runtime boundary as a host request. The native group is granted by default, like every other host service, and `--deny-native` (or `--deny-all`) turns it off.

[`examples/foreign/native.nra`](https://github.com/libneura/neura/blob/main/examples/foreign/native.nra) uses both.

## Safety and determinism

Native code is outside Neura's guarantees. A native function can read or write any memory in the runner's process, crash the process, or behave differently from run to run. Because the native group is granted by default, any program you run with `neura run` or `neura test`, and any executable built with `neura build --native` without `--deny-native`, can reach native code with no option at all. Run an image you do not trust with `--deny-native` or `--deny-all`. `--deny-native` is the counterpart of Java's restriction on `--enable-native-access`; allow native access only to programs whose native libraries you trust.

Within those limits, the library checks what it can before native code runs:

- **Memory access.** Every read and write through a `MemorySegment` checks that its arena is still open and that the bytes lie inside the segment. A violation traps with `invalid state: arena closed` or `invalid argument: out of bounds`, before any native memory is touched.
- **Calls.** A call converts each argument to the layout its `FunctionDescriptor` gives it. An argument that does not fit, a wrong argument count, or a variadic argument that C's default argument promotions would widen traps with `invalid argument: ...`.
- **Denied capability.** With `--deny-native` (or `--deny-all`), the first native operation traps with `invalid state: native access denied: the native capability is not granted` (status 134, `ExitCode.Abort`). The message is the library's fixed text. Creating an arena or a layout needs no capability.
- **Native failures.** A crash inside native code ends the process with the signal's status, such as 139 for a segmentation fault. The NVM cannot report a source location for it.

Native results enter through the host boundary like file contents or clock readings. `neura run --record` stores every native request and its result, and `--replay` reproduces the run without the capability or the library. Addresses, and anything a program derives from them, can differ between runs. A program whose output depends only on the values native functions return is deterministic under replay.

## Std.DynamicForeign

| Module | Java counterpart | Contents |
| --- | --- | --- |
| `Arena` | `Arena` | `of_confined()`, `of_shared()`, and `global()`; `allocate(size, alignment)`, `allocate(layout)`, `allocate_array`, `allocate_utf8`, `allocate_bytes`, and `close()` |
| `MemorySegment` | `MemorySegment` | `address()`, `byte_size()`, `reinterpret(size)`, `as_slice`, typed `get_*` and `set_*` for each scalar, `get_utf8` and `set_utf8`, `to_bytes`, `copy_from`, `fill`; `of_address(address)`, absent for address 0 |
| `MemoryLayout` | `MemoryLayout` | `value(carrier)`, `struct_layout`, `union_layout`, `sequence_layout`, `padding_layout`; `byte_size`, `byte_alignment`, `with_name`, `byte_offset(path...)`, `element_offset` |
| `ValueLayout` | `ValueLayout` | `Bool`, `Int8` through `UInt64`, `Float32`, `Float64`, and `Address` |
| `FunctionDescriptor` | `FunctionDescriptor` | `of(result, arguments...)` and `of_void(arguments...)` |
| `SymbolLookup` | `SymbolLookup` | `library_lookup(path, arena) → Result<SymbolLookup>`, `find(name) → Optional<MemorySegment>`, `find_or_trap`, `or_else`, `default_lookup()`, `embedded()` |
| `Linker` | `Linker` | `native_linker()`, `downcall_handle(symbol, descriptor)` and its variadic overload, `upcall_stub(target, descriptor, arena)`, `default_lookup()`, `canonical_layout(name)` |
| `MethodHandle` | `MethodHandle` | `invoke(args...)`, `invoke_with(arena, args...)`, `invoke_values(values)` |
| `ForeignValue` | | The tagged argument and result enum, and `as_int32`, `as_int64`, `as_float64`, `as_segment`, `describe` |

The Java example that loads `libmathops.so`, finds `add`, and calls it reads:

<!-- example: fragment: loads libmathops.so, a native library the page does not provide, and omits the Std.DynamicForeign imports -->
```neura
let arena = arenas.of_confined();
let lib = result.expect<lookups.SymbolLookup>(lookups.library_lookup("./libmathops.so", arena), "load");
let function = optional.expect<segments.MemorySegment>(lib.find("add"), "find add");
let add = linkers.native_linker().downcall_handle(
    function, descriptors.of(layouts.Int32, layouts.Int32, layouts.Int32));
console.print_line(values.as_int32(add.invoke(5, 3)).to_string());  // 8
arena.close();
```

### Library names

`library_lookup(path, arena)` hands `path` to the platform's dynamic loader (`dlopen`), so the platform's rules for names and search paths apply and the same name does not work everywhere. Linux names the C and math libraries `libc.so.6` and `libm.so.6`. macOS has one system library for both, `/usr/lib/libSystem.B.dylib`, which the loader resolves from the dyld shared cache although no file of that name exists on disk. A loader that cannot open the name reports `NotFound: cannot load native library`. The loader ignores a file's suffix, so a library built for a test may keep the name `libmathops.so` on macOS.

### Arenas and segments

An arena owns native memory. Allocation returns zeroed memory aligned as requested, up to 4,096 bytes. Closing a confined arena frees its memory and unloads the libraries loaded through it. The global arena is never closed; its memory and libraries are released when the run ends. Neura has one thread, so `of_shared()` is the same as `of_confined()`. There is no automatic arena: explicit closing follows the [resource rules](Stdlib-Design#55-resources) of the standard library.

A segment made from a raw address, such as a symbol, a pointer that native code returned, or `of_address`, has size 0. The null pointer is never a segment: `of_address(0)`, `get_address` of a null field and a null `Address` result are the absent `MemorySegment?`, and a slice or segment that would start at address 0 traps with `invalid argument: null segment`. As in Java, `reinterpret(size)` gives it an extent that native code defines. The library cannot check that extent. Values use the runner's native byte order, and `get_utf8` reads up to a NUL byte that must lie inside the segment.

### Layouts

A value layout has a carrier: the Neura type that holds the value. `ValueLayout` provides the fixed-width layouts. `Linker.canonical_layout` gives the platform's C types, `bool`, `char`, `short`, `int`, `long`, `long long`, `float`, `double`, `void*`, `size_t`, and `wchar_t`, with the sizes the runner reports. A plain `char` is signed or unsigned as the platform defines.

`struct_layout` places each member at the next offset aligned for it and pads the size to the largest alignment, as C does. Explicit `padding_layout` members add space; a struct passed by value must still have C's natural layout, because the platform ABI decides how its members travel. Unions and arrays cannot be passed by value; pass their address. Member names select offsets with `byte_offset("origin", "y")`.

### Calls

`invoke` takes untyped arguments (`...`) and converts each one to its layout:

| Layout | Accepted argument |
| --- | --- |
| Integer carriers | Any integer whose value fits |
| `Float32`, `Float64` | A `float32` or `float64`; a `float64` is rounded to `float32` |
| `Bool` | A `bool` |
| `Address` | A `MemorySegment`, an absent `MemorySegment?` or `nil` for the null pointer, or a `string`, passed as a NUL-terminated copy that lives for the call |
| A struct | A `MemorySegment` holding exactly the struct's bytes |

Passing an argument whose static type is `any` to `invoke` or `invoke_with` is E0493. If a generic wrapper forwards an argument through a type parameter instantiated as `any`, the call traps before native entry. Passing a managed `Pointer`, `ConstPointer`, or `ListPointer` as a native argument is E0403 when the type is known, and an invalid-argument trap when erased to `class`.

The result is a `ForeignValue`. A pointer result is an `Address` segment of size 0. A struct result is copied into the global arena, or into the arena given to `invoke_with`. For a variadic C function such as `printf`, `downcall_handle(symbol, descriptor, first_variadic)` names the first variadic argument. The descriptor lists the layouts of the call's actual arguments, and those from `first_variadic` on must already be promoted: `int` or a wider integer, `double`, or an address.

## C imports

`import c("header.h", "library.a", ...) as name;` imports the declarations of a C header as a module and binds it to `name`. Any further strings name static libraries (`.a`, `.lib`) or object files (`.o`, `.obj`) to link into the image. A header-only import such as `import c("stdlib.h")` calls functions that the C library already provides.

<!-- example: fragment: imports mathops.h and libmathops.a, which the page does not provide -->
```neura
import c("mathops.h", "libmathops.a") as mathops;
import c("stdlib.h") as clib;

let sum = mathops.add(5, 3);                        // int add(int, int)
let point = mathops.make_point(3, 4);               // a struct returned by value
console.print_line(point.x.to_string());
console.print_line(mathops.MATHOPS_NAME);           // #define MATHOPS_NAME "mathops"
console.print_line(clib.abs(-9).to_string());
```

The module is named after the header in PascalCase, so `math-ops.h` becomes `MathOps`. The compiler finds the header beside the importing file, in its `-I` roots, in `--c-include` directories, and in the system include directories. On Linux those are `/usr/local/include` and `/usr/include`. On macOS they are `/usr/local/include` and `usr/include` in the SDK, which is the one `SDKROOT` names, else the SDK of `DEVELOPER_DIR`, of the Command Line Tools, or of `/Applications/Xcode.app`, else the one `xcrun --sdk macosx --show-sdk-path` prints; the header is parsed with that SDK as `-isysroot`. Libraries are found beside the importing file. Shared libraries are rejected: load them with `SymbolLookup.library_lookup`.

### How it works

The compiler reads the header with libclang, which it loads at run time through the `third_party/neura-libclang` submodule. It generates the source of an ordinary Neura module whose functions call the header's functions through `Std.DynamicForeign`. That source then goes through the parser, lowering, optimization, and conversion like any other module. `neura c-bindings header.h` prints it.

At build time, the tool links the libraries and objects named by the C imports, along with wrappers for the headers' `static inline` functions, into one native library. It selects the C compiler from `--cc`, then `CC`, then the platform default.

- On Linux and macOS the default is `cc`. Linux links archives with `--whole-archive`. macOS uses `-force_load` for each archive and a fixed install name for the resulting Mach-O library. Build the libraries with `-fPIC`. A link failure reports the linker's message and the `-fPIC` hint.
- On Windows x86-64 use a developer environment with the Windows SDK and static CRT libraries. The default compiler is `cl.exe` when available, then `clang-cl.exe`. Inputs must be static x86-64 COFF archives or objects. Both `.lib` and `.a` can name an archive, and `.obj` and `.o` can name an object. C imports reject DLL import libraries and objects. Load an existing DLL with `SymbolLookup.library_lookup`. The linked result is a PE DLL with explicit exports for the C symbols the image uses, including the generated inline wrappers. Build the supplied C objects and libraries with the static CRT (`/MT`), which the compiler also uses for the shim. Header-only imports of external symbols use the existing native-library lookup. A `static inline` declaration requires linking its wrapper.

The library goes into the image's [`NATV` section](NVR#imports-and-optional-source-maps) with the target it was linked for and the symbols the image uses. `neura run` loads it on the first call when the target matches and native code is allowed. Use `--deny-native` or `--deny-all` to deny native code. A `.nir` file carries the linked object, so building from it needs neither the libraries nor a C compiler. Building twice with the same inputs and toolchain reproduces the image.

Only declarations written in the imported header itself are imported, not those of the headers it includes. Each one maps to Neura as follows:

| C | Neura |
| --- | --- |
| `_Bool`, `char`, `short`, `int`, `long`, `long long` and their unsigned forms, `float`, `double` | `bool` and the integer and float types of the same size; a plain `char` follows the platform's signedness |
| Any pointer, including function pointers | `MemorySegment?` of size 0, absent for the null pointer; a parameter or result declared `_Nonnull` is a `MemorySegment`, and a null result there, or an argument there whose address is 0, traps with `nil class reference` at the call; the generated module tests the argument itself, before C can read through it. A `const char*` parameter also gets an overload that takes a `string`, or a `string?` passed as the null pointer when absent if it is declared `_Nullable` |
| A struct | A class with one field per member, `layout()`, `of(...)`, and `read(segment)` as static functions, and `write_to(segment)`; passed and returned by value, and never absent. A pointer member is a `MemorySegment?` written as 0 when absent, and a struct member starts as a new value of its class |
| An array member of a struct | A list field of its length |
| An enumerator | An `export const` of the enum's integer type with the C value |
| An object-like macro that is an integer, floating, or string constant | An `export const` |
| A global variable | `name_segment()`, `get_name()`, and `set_name(value)` unless it is `const` |
| A variadic function | A function whose further arguments are untyped: an integer passes as an `int` when it fits and a `long long` otherwise, a float as a `double`, a bool as an `int`, and a string or segment as an address |
| A function declared without a prototype (`int f();`) | A function of no parameters, as C23 reads the declaration. It is not variadic. |
| A `static inline` function | A call to an exported wrapper compiled into the image's native library |

C names are kept, spelled as in C, except those [Names](#names) renames. A declaration with no mapping is left out of the module, and using it is a compile error that names the reason. This covers function-like macros, bit-fields, unions passed by value, `long double`, `_Complex`, 128-bit integers, packed or explicitly aligned structs, flexible array members, and block pointers (a block is not a code address, so an upcall stub cannot stand in for one). A declaration is imported when it is in the imported header itself, or in a header that the imported header includes, directly or through other such headers, whose file name begins with an underscore. C libraries use such files to hold the declarations of a public header: Apple's `stdlib.h` consists of `_stdlib.h` and similar files. A function declared in any other included header is not part of the import; using it names the file that declares it. The compiler follows the `#include` directives that libclang reports, so a name with a directory part, such as `bits/types/__FILE.h` in glibc's `stdio.h`, counts when its file name begins with an underscore. The nullability qualifier `_Nonnull` makes a pointer parameter or result never absent, and `_Nullable` on a `const char*` parameter makes its `string` overload take `string?`; a pointer member of a struct or a pointer global is always `MemorySegment?`. The generated module lists every such declaration in a comment at its top.

#### What is not imported

A use of a declaration the import leaves out is a compile error that names it and gives the reason; the module lists most of them in `// Not imported:` comments, and names typedefs, enumeration tags, structs without a definition and macros with no value only at the use. A union is not imported, and neither is anything that holds one by value.

| Declaration | Reason given at its use |
| --- | --- |
| A union (tag or typedef) | a union, which is not imported |
| A function with a union parameter or result | `parameter p is a union`, `its result is a union` |
| A struct with a union field | a struct whose field `f` is a union |
| A struct with an anonymous union or struct member | a struct with an anonymous union member (or struct member) |
| A global whose type is a union, an array, or another type with no mapping | `get_x` and `set_x`: a global whose type is that type, and only `x_segment` is imported |
| A thread-local global, or a `static` global | the same reason for `x_segment`, `get_x` and `set_x`: it has no symbol to bind to |
| A `static` function that is not `inline` | a static function, which has no symbol outside its header |
| A function-like or variadic macro, a macro that is not a constant | a function-like macro, a macro that is not an integer, floating, or string constant |
| A macro with no value (an include guard) | a macro with no value |
| `long double`, `_Complex`, a 128-bit integer, a block pointer, a vector type | `its result is` or `parameter p is` the type |
| A bit-field, a flexible array member, a packed or aligned struct, an anonymous struct | the reason names the member: `bit-field x`, `flexible array member x`, `a packed or explicitly aligned layout`, `an anonymous struct` |
| A typedef that does not name a struct | a typedef of the type it names, which is written as that type (`size_t` is `uint64`) |
| A second typedef name of a struct, or a struct that has no definition | another name of the struct, a struct whose definition is not visible |
| The tag of an enumeration | an enumeration, whose enumerators are imported as constants of its integer type |

The wrapper of a `static inline` function is a C function of the image's native library, called `neura_inline_` and the function's name; when the header or a header it includes declares that name, the wrapper takes underscores until its name is free.

#### Names

A C name keeps its spelling unless it collides, in the scope where the generated module declares it, with a Neura keyword, reserved word or [built-in type name](Types#built-in-type-names) (`List` and `byte` included), or with a name the generated module uses itself. A colliding name gets a trailing underscore, and one more for each further name in that scope that it would then be spelled like, whether the other is a C name or a name the module uses. So the name is the same for the same header, and a name that does not collide is never changed. The generated module lists each rename in a `// Renamed:` comment at its top, which `neura c-bindings` prints, and a renamed declaration still binds to its C symbol, offset, or parameter position.

- **A struct's fields** collide with the members the class defines, `layout`, `of`, `read` and `write_to`, which are the interface above and keep their names; with `segment`, the parameter of `read` and `write_to`, and `neura_index`; with the import aliases of the module (`c_arena`, `c_descriptor`, `c_float32`, `c_float64`, `c_layout`, `c_linker`, `c_lookup`, `c_method`, `c_segment`, `c_value`, `c_value_layout`, `c_variadic`); and with the name of the class itself and of the class of each struct-typed field. A field `read` is therefore `read_`, and is `read__` beside a C field `read_`.
- **A function's parameters** collide with the import aliases and the module's helpers (below), with the classes of the structs in its signature, and with any name that begins with `neura_`, which the generated body uses for its arena, result and copies of struct arguments. A parameter without a name is `arg` and its position, and takes underscores beside a parameter of that name.
- **The names of the module** (functions, globals, enumerators, constants of macros, classes) collide with the import aliases, with `neura_lookup`, `neura_library`, `neura_pointer` and `neura_present`, and with names that begin with `neura_handle_` or `neura_call_`, which the module defines for each function. The names the module derives from a global `x`, `x_segment`, `get_x` and `set_x`, take underscores when a C name has that spelling.
- **A struct tag and an ordinary name.** C keeps the tag of `struct stat` apart from the function `stat`; Neura has one scope, so the tag yields: the class is `stat_` when the header also declares a function, global, enumerator, macro or typedef name of another struct that has the name `stat`, whatever order they are declared in. A struct that has a typedef is named by the typedef, which is an ordinary name and keeps its spelling. A class named like a local of the generated code (`segment`, `value`, `neura_index` or a local of a body) takes the underscore too.

The `read` field of glibc's `struct _IO_cookie_io_functions_t` is why `import c("stdio.h")` once failed: the class defines its own `read`. Here the struct is `stat_` and its field `read` is `read_`:

```c
struct stat { int size; int read; };
int stat(const char *path, struct stat *out);
```

<!-- example: fragment: imports stat.h, which the page does not provide -->
```neura
import Std.DynamicForeign.MemorySegment as memory;
import c("stat.h") as c;

const reads = func(entry: c.stat_) -> int32 => entry.read_;
const load = func(segment: memory.MemorySegment) -> c.stat_ => c.stat_.read(segment);
const lookup = func(path: string, out: memory.MemorySegment) -> int32 => c.stat(path, out);
```

## Upcalls

`Linker.upcall_stub(target, descriptor, arena)` returns a native function pointer that calls a Neura function, the counterpart of Java's `upcallStub`. Native code such as `qsort` can call it with a comparator:

<!-- example: fragment: continues the previous examples: linker, qsort, numbers, arena, values, and layouts are not defined here -->
```neura
let compare = func(arguments: List<values.ForeignValue>) -> values.ForeignValue {
    let left = values.as_segment(arguments[0]).reinterpret(4).get_int32(0);
    let right = values.as_segment(arguments[1]).reinterpret(4).get_int32(0);
    return values.ForeignValue.Int32(if (left < right) -1 else if (left > right) 1 else 0);
};
let stub = linker.upcall_stub(compare, descriptors.of(layouts.Int32, layouts.Address, layouts.Address), arena);
qsort.invoke(numbers, 5, 4, stub);
```

The target is a function value of type `func(List<ForeignValue>) -> ForeignValue`. It receives the arguments tagged by their layouts and returns `ForeignValue.Void` for a void descriptor. A struct argument is a copy that lives until the target returns. A result that does not match the descriptor's result layout traps.

Native code may call a stub only while a downcall from the same program is in progress and while the stub's arena is open. A call at any other time, such as from another thread or after the arena closes, ends the process with status 134. A trap in the target ends the run: native code receives zeros from that call and from every later call, and when the downcall returns the run reports the trap. Native frames are not unwound, as in Java. A variadic descriptor cannot be an upcall. The runner implements stubs with libffi closures and the image's `neura.ffi.upcall` callback ([NVM](NVM#callbacks)), so record and replay cover upcalls: a replay calls the target again with the recorded arguments.

## Runtime services and tooling

C imports need libclang 14 or newer and its builtin headers at compile time. Debian and Ubuntu provide them in `libclang1-19` and `libclang-common-19-dev`. The Xcode Command Line Tools also provide the SDK with the C headers. Windows can use the libclang DLL from an LLVM or Visual Studio installation. Linking requires the platform C toolchain, and running the resulting image needs neither that toolchain nor libclang. [Tooling](Tooling#c-imports)


The library binds the `neura.ffi.*` host services ([NVM](NVM#host-services)). Arguments and results travel as packed bytes in native byte order, described by a signature that names each C type. The runner calls native functions through libffi and loads libraries with the platform's loader.
