# `Std.Fs.Path`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Fs.Path`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/fs/path.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Fs.Path`](#exported-declarations)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Path** · [`export const Path = class implements Comparable<Path>`](https://github.com/libneura/neura/blob/main/stdlib/std/fs/path.nra#L21)
  An immutable normalized path with lexical operations independent of the filesystem. Tagged `.Immutable`, `.ThreadSafe`.
- **Path.Path** · [`export last is_absolute: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/fs/path.nra#L28)
  Whether the path starts at a root: its text starts with `/` or with a drive root such as `C:/`. Read-only. Since 0.2.0.
- **Path.Path** · [`export const init = func(raw: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/fs/path.nra#L31)
  Normalizes `raw`; Path.of is the usual spelling.
- **Path.Path** · [`export const join = func(other: string) -> Path`](https://github.com/libneura/neura/blob/main/stdlib/std/fs/path.nra#L39)
  This path followed by the components of `other`; an absolute `other` (starting with `/` or a drive root) replaces it. Tagged `.Pure`.
- **Path.Path** · [`export const parent = func -> Path`](https://github.com/libneura/neura/blob/main/stdlib/std/fs/path.nra#L52)
  The path without its last component, or nil for a root, `.`, and a single relative component. Tagged `.Pure`.
- **Path.Path** · [`export const file_name = func -> optional.Optional<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/fs/path.nra#L66)
  The last component; None for a root, `.`, and a path ending in `..`. Tagged `.Pure`.
- **Path.Path** · [`export const stem = func -> optional.Optional<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/fs/path.nra#L76)
  The file name without its extension. Tagged `.Pure`.
- **Path.Path** · [`export const extension = func -> optional.Optional<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/fs/path.nra#L86)
  The text after the last `.` of the file name, when that dot is not the name's first character. Tagged `.Pure`.
- **Path.Path** · [`export const components = func -> string[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/fs/path.nra#L104)
  The components in order, starting with the root ("/", or a drive root such as "C:/") for an absolute path. The path `.` has none. Tagged `.Pure`.
- **Path.Path** · [`export const resolve_lexically = func -> Path`](https://github.com/libneura/neura/blob/main/stdlib/std/fs/path.nra#L117)
  Removes each `..` together with the component before it, without consulting the file system. `..` directly below a root is removed; leading `..` of a relative path are kept. Tagged `.Pure`.
- **Path.Path** · [`export const starts_with = func(other: Path) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/fs/path.nra#L136)
  True when both paths have the same root, or both are relative, and every component of `other` begins this path. Tagged `.Pure`.
- **Path.Path** · [`export const relative_to = func(base: Path) -> Path`](https://github.com/libneura/neura/blob/main/stdlib/std/fs/path.nra#L160)
  A relative path that joined to `base` names this path, or nil when the two do not have the same root (one is absolute and the other relative, or their roots differ, as `C:/` and `D:/` or `/` do) or when `base` has a `..` component after the common part. Tagged `.Pure`.
- **Path.Path** · [`export const compare_to = func(other: Path) -> Ordering`](https://github.com/libneura/neura/blob/main/stdlib/std/fs/path.nra#L190)
  Orders paths lexicographically by their normalized UTF-8 bytes. Tagged `.Pure`.
- **Path.Path** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/fs/path.nra#L194)
  Tests equality of the normalized path text. Reading the argument can run its class hook.
- **Path.Path** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/fs/path.nra#L203)
  Hashes the normalized path text. Tagged `.Pure`.
- **Path.Path** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/fs/path.nra#L207)
  Returns the normalized path text. Tagged `.Pure`.
- **Path** · [`export let of = func(text: string) -> Path`](https://github.com/libneura/neura/blob/main/stdlib/std/fs/path.nra#L212)
  Constructs a path and normalizes its separators and dot components. Tagged `.Pure`, `.ThreadSafe`.
<!-- END SOURCE API -->

## Detailed contracts

The following sections are taken from the [standard library specification](Stdlib-Design) and the module's source comments. The source and the [language status](Status) identify shipped behavior.

### 5.7 Conformance summary

These are the intended source-module contracts. Compiler support for the operations does not imply that a collection module or adapter is already packaged.

| Type | Equality and hash | Natural order | Iterable | Interfaces (G4) |
| --- | --- | --- | --- | --- |
| Integers, floats, `bool`, fieldless enums, `string`, tuples | Built in (G3a) | Companion `compare` functions | No (`Strings.scalars` gives a list) | |
| Array, list | Built in, structural (G3a) | No | Built-in for-each | |
| `Optional<T>`, `Result<T>`, `Error`, `JsonValue` | Built in when each payload supports value members | No | No | |
| `ArrayList`, `LinkedList` | As lists | No | Yes | `MutableList`; `LinkedList` also `Deque` |
| `ArrayDeque`, `PriorityQueue` | Identity | No | Yes | `Deque` or `Queue` |
| `HashSet`, `TreeSet`, `BitSet` | As sets | No | Yes | `MutableSet`; `TreeSet` also `SortedSet` |
| `HashMap`, `TreeMap`, `OrdinalMap` | As maps | No | Yes, of `(K, V)` | `MutableMap`; `TreeMap` also `SortedMap` |
| `BigInteger`, `BigDecimal`, `Duration`, `Instant`, the calendar types, `Path`, `Uuid` | Yes, by value | `compare_to` member | No | `Comparable` |
| `RegexFlags`, `RegexMatch`, `Regex` | By value | No | No | |
| `StringBuilder`, `ByteBuffer` | Current byte sequence | No | No | |
| `Sequence`, `Random`, `Logger`, stream adapters, files, sockets | Identity | No | `Sequence` once | Streams: [section 11.1](Stdlib-Design#111-stdio) |

### 11.2 `Std.Fs`

Needs P2 for every host operation and T1 for `Path`.

**`Path`** is an `#Immutable` class holding normalized text.

- The separator is `/` on every host. `\` is an ordinary character in `Path`. The Windows file-system host also accepts `\` as a separator.
- **Normalization at construction.** Repeated separators collapse, `.` components are removed, and a trailing separator is removed except for a root. An empty result is `.`. `..` components are kept because removing them can change where a path with links leads. A relative path starting with a drive designator followed by more components keeps a leading `./`, as in `./C:/x`. For example, `Path.of("C:").join("x")` remains relative.
- The read-only field `is_absolute` is true for paths rooted at `/` or at an ASCII letter followed by `:/`, such as `C:/`, on every host. Roots compare by their UTF-8 bytes, so `C:/`, `c:/`, `D:/` and `/` are distinct. A leading `//` collapses like other repeated separators. `Path` has no UNC root representation.
- Module function `of(text)`. Members include `join(other: string) → Path`, `parent() → Path`, `file_name()`, `stem()`, `extension()`, `components()`, `resolve_lexically() → Path`, `starts_with(other: Path) → bool`, and `relative_to(base: Path) → Path`. An absolute argument to `join` replaces the path. `parent` returns `nil` when the path has no parent. `relative_to` returns `nil` when it cannot express the path relative to the base. `file_name`, `stem`, and `extension` return `Optional<string>`. The extension is the text after the last `.` of the file name when that dot is not the first character. `components` returns a built-in list of strings. Equality, hash, ordering, and text use the normalized path.

**`File`** is a class wrapping a host file ID. The module functions `open(path, mode: OpenMode) → Result<File>` and `with_open<T>(path, mode, body)`, the scoped helper of [section 5.5](Stdlib-Design#55-resources). `OpenMode` is a fieldless enum: `Read` (must exist), `Write` (create or truncate), `Append`, `ReadWrite` (must exist), `CreateNew` (fails with `AlreadyExists`). Members: `read` (a `ByteSource` when bound), `write` (a `ByteSink` when bound), `seek(offset: int64, origin: SeekOrigin) → Result<int64>` (`SeekOrigin`: `Start`, `Current`, `End`), `size() → Result<int64>`, and `close() → Result<Unit>` ([section 5.5](Stdlib-Design#55-resources)). A `File` is unbuffered.

**`Fs`** module:

| Member | Behavior |
| --- | --- |
| `read_bytes(path) → Result<uint8[list]>`, `read_text(path) → Result<string>` | `read_text` fails with `InvalidData` for invalid UTF-8. Both close the file on every path, including a failed read. |
| `write_bytes(path, bytes)`, `write_text(path, text)`, `append_text(path, text)` `→ Result<Unit>` | Create the file if needed; the `write_` forms truncate. A failed write is reported after the file is closed. |
| `exists(path) → Result<bool>` | `Ok(false)` for `NotFound`; other failures are errors. |
| `metadata(path) → Result<FileMetadata>` | `FileMetadata` is a class with the read-only fields `kind` (`FileKind`: `File`, `Directory`, `Other`), `size: int64`, and `modified: Instant`. |
| `list(path)` | A `Result` of a built-in list of `Path`: the directory's entries joined to `path`, sorted by name bytes. |
| `create_directory(path)`, `create_directories(path)` | The second creates missing parents and succeeds when the directory exists. |
| `remove_file(path)`, `remove_directory(path)` | `remove_directory` requires an empty directory. |
| `remove_tree(path)` | Removes depth first, in sorted order, without descending into a link or an entry of kind `Other`. Stops at the first error, reported as `remove tree failed` with the path given. On Linux, macOS and other POSIX systems the host removes the tree in one service through directory descriptors, so a directory replaced by a link while it runs is removed as a link and not followed ([NVM](NVM), `neura.fs.remove_tree`); on Windows the library removes it entry by entry through paths, which can follow a directory replaced by a link between its steps. |
| `rename(from, to)`, `copy_file(from, to)` | `copy_file` streams through a 65,536-byte buffer, replaces an existing target, and closes both files on every path. |

"On every path" is written out in each function as explicit `match` arms that close before returning the error. There is nothing to defer to.

### 18.6 Host services, files, and networking

- **Signatures.** `neura.fs.stat` takes a follow-links flag so that `remove_tree` never descends through a symbolic link, `neura.fs.remove` takes a directory flag so that `remove_file` and `remove_directory` need no separate stat, and `neura.net.local_port` reads a listener's port. `File.size` is three seeks.
- **Errors.** Other failures use code 100. `EADDRINUSE` is `AlreadyExists`; `EAGAIN` and `ETIMEDOUT` are `TimedOut`; `EPIPE`, `ECONNABORTED`, and `ENOTCONN` are `ConnectionReset`; a name that does not resolve is `NotFound`. A read or entropy request is at most 1 MiB. Network errors carry `host:port` in the error's path.
- **Path.** `components` starts with the root (`/` or `X:/`) for an absolute path. `.` has no components. `file_name` is `None` for a root, `.`, and a path ending in `..`. `starts_with` and `relative_to` require the same root for absolute paths, or two relative paths. Different roots give `false` and `nil`, respectively.
- **Buffers.** `BufferedReader` passes a large read straight through when its buffer is empty; `BufferedWriter` drops its buffer when the sink fails. `Utf8Reader.read_scalar` leaves the byte that broke a sequence unread.
- **Trap details.** `maximum count below 1`, `capacity below 16`, `negative count`, `port`, and `negative timeout` after `invalid argument: `.
- **Lifetime.** File and socket IDs count from 1 in each run; the runner closes what a run left open when it ends, and after each test.
