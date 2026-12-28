<!-- Generated from docs/lang/Concurrency.md by scripts/generate-wiki.py. Edit that file, not this one. -->
# Concurrency

[Wiki home](https://github.com/libneura/neura/wiki) · [Language overview](https://github.com/libneura/neura/wiki/Overview) · [Feature status and open decisions](https://github.com/libneura/neura/wiki/Status)

This page specifies the concurrency language and runtime and provides `scope`, `spawn`, and `select`, with the scope-bound, transferable, and task-safe checks, the task operations of NeuraIR 1.9, polls, typed scheduler exits, NVR 1.5, the reference scheduler in NVM, cancellation and deadlines, channels, timers, overlapping and cancellable host I/O, concurrent record and replay, the scoped resource helpers, virtual time, schedule exploration with saved schedules, guards, monitors (classes whose `synchronized` methods tasks share), the isolated parallel map, and task settings recorded in native executables. `Std.Concurrent` has eleven modules: `Task`, `Scope`, `Channel`, `Cancellation`, `Timer`, `Tasks`, `WorkerGroup`, `Parallel`, `AtomicInt64`, `Semaphore`, and `Guarded`. Section 16 lists the limits. Concurrent collections and tasks in programs using native bindings are unavailable. Ordinary tasks on several cores are experimental. Tasks are tested on Linux; Windows is unverified. Section 13 gives each compiler stage's part. [Concurrency example](https://github.com/libneura/neura/blob/main/examples/concurrency/service.nra) is a complete program that uses tasks, a cancellable operation, and shared state.

## 1. How to read this page

- "Must" states a requirement on the implementation. Section 3 lists the rules in brief, and section 16 lists the limits of this release.
- Names of options, modules, and members are fixed here. The NVR operation codes and the exit encoding are final and defined in [NVR](NVR#scheduler-operations-15); the `.nir` revision is defined in [NeuraIR format](NirFormat#revision-19-tasks); the trace file of a run with tasks and the services that overlap are defined in [NVM](NVM#traces-of-images-with-tasks).
- Code blocks marked `neura` compile. A fragment uses names that the program around it declares, such as `fetch_user` or `Job`; the fragments of sections 4 to 8 and 12 are compiled and run with stand-in declarations for those names. [Concurrency example](https://github.com/libneura/neura/blob/main/examples/concurrency/service.nra) is complete.

| Term | Meaning |
| --- | --- |
| Task | One independently suspendable call: its own frames, wait state, and continuation. Tasks are cheap; a service can hold many thousands. |
| Root task | The task that runs program initialization and `main`. |
| Scope | A `scope` block. It owns the tasks spawned lexically inside it and waits for them on every exit. |
| Park | Suspend a task until another task, a timer, or a host completion makes it runnable. |
| Scheduling point | A place where the scheduler may switch tasks (section 10.2). There are no others. |
| Tick | The count of scheduling decisions made so far in a run. Ticks, not wall time, order events. |
| Transferable | A type whose values can be given to another task (section 5.1). |
| Task-safe | A call whose transitive effects are allowed off the root task (section 5.2). |
| Context | The cancellation signal and earliest deadline a task inherited (section 7). |

**Stages affected.** All of them except the lexer and the C import stage. Section 13 gives each stage's part and the invariant it hands to the next.

## 2. Summary

Neura gets **lightweight, scoped tasks**. `spawn fetch_user(id)` starts an ordinary function call as a task, as directly as Go's [`go fetchUser(id)`](https://go.dev/ref/spec#Go_statements), and a task is as cheap to hold as a [Java virtual thread](https://docs.oracle.com/en/java/javase/25/core/virtual-threads.html). A `scope` gives tasks a lifetime: no task outlives the block that started it. `Std.Concurrent` provides channels, cancellation, deadlines, timers, bounded worker groups, and shared-state handles. The reference NVM runs every task on one deterministic scheduler, so a run is reproducible, and two tools make that useful in production: a task dump that says what is stuck, and a replay that reproduces it.

Concurrency and parallelism are separate here. Tasks make it cheap to have many operations *in flight*, most of them waiting on I/O or on each other. Ordinary tasks can run simultaneously on parallel workers. The separate `Parallel.map` contract preserves input order over isolated work (section 12). Both use the same ordinary function style.

For readers who know another language's vocabulary:

| Familiar | In Neura |
| --- | --- |
| Thread, goroutine, virtual thread | A task, started with `spawn` |
| `async` function, `await` | Not needed. Any function may suspend; `task.join()` waits for a result |
| Future, promise | `Task<T>` |
| Structured task scope, nursery | `scope { ... }` |
| Channel, blocking queue | `Std.Concurrent.Channel` |
| `select`, `epoll` loop | `select { ... }` |
| Cancellation token, context, deadline | The scope's signal, inherited by its tasks |
| Thread pool, executor | `Std.Concurrent.WorkerGroup` |
| Mutex-protected object, `synchronized` method | A monitor: a class whose methods are `synchronized` (section 8.1); `Std.Concurrent.Guarded<T>`; or a task that owns the object |
| Thread dump | Task dump |

## 3. Rules in brief

The rules the rest of the page specifies, in one place. [Design notes](https://github.com/libneura/neura/blob/main/docs/design/Concurrency.md) record why each was chosen. The [multicore scheduler design](https://github.com/libneura/neura/blob/main/docs/design/NVMMulticoreScheduler.md) describes the performance targets and planned service support.

- Tasks, with one function style. There are no `async` functions and no `await`. A function called from a task may suspend at a channel, a join, or host I/O without any marking in its signature.
- Concurrency is structured. Every `spawn` is lexically inside a `scope` of the same function body, and every exit from that scope waits for its tasks and their descendants. There are no detached tasks.
- `scope`, `spawn`, and `select` are contextual. The lexer keeps producing identifier tokens; the parser recognizes the forms by position (section 4.4). Programs that use these words as names keep their meaning.
- `spawn` evaluates its callee and arguments in the parent, in the ordinary order, and returns `Std.Concurrent.Task<T>`.
- `Task<T>` and `Scope` values are scope-bound: they cannot leave the scope that created them (section 4.3).
- Tasks are isolated. Spawn arguments and channel messages must be transferable, and a spawned call must be task-safe. The objects tasks may share are the `Std.Concurrent` handles, instances of `.Immutable` classes, monitors, whose `synchronized` methods exclude one another (section 8.1), and the boxes that hold a recursive enum's payloads, which never change after the value is built. The compiler checks both over the whole linked program: the scope-bound rules during lowering, and transferability and task safety on the specialized program, so a generic function is checked at each specialization (section 5).
- A join transfers the finished child's result to the joiner whatever its type. Join results are not restricted to transferable types; section 5.3 gives the reason.
- The error model does not change. Expected failures are returned values that `join` hands to the caller. A trap in any task ends the run. Nothing unwinds.
- Cancellation is cooperative and inherited through scopes. It wakes parked operations with a typed result. It never interrupts a running task, and `join` is never cancelled.
- Channels are typed and bounded, with separate send, receive, and close capabilities. There is no unbounded channel.
- The reference executor is one deterministic scheduler inside the NVM with FIFO queues. A program may rely on the memory model of section 5.4 and the channel rules of section 6. It must not rely on FIFO order, which exists to make runs reproducible.
- The reference quantum counts compiler-inserted polls on calls and loop back edges. The experimental parallel quantum counts blocks.
- Scheduler state is NVM state reached through explicit exits, like the heap. Graph profile 1 does not change. An image that uses tasks declares a new NVR minor version and is rejected by earlier runtimes.
- Host I/O may overlap only where the provider declares it. Completions are delivered at scheduling points and recorded by tick, so a replay delivers them at the same points (sections 10.4 and 11).
- The first concurrent image profile excludes native bindings and callbacks: a program cannot use both a scheduler operation (a scope, a spawn, a channel, a timer, a guard, a select, or a parallel map) and `Std.DynamicForeign` or `import c(...)`. The compiler rejects the combination, at the first `spawn` when the program has one and otherwise at its first scheduler operation, and the NVR loader rejects any image that has scheduler exits or polls together with `CALB`, `NATV`, or a `neura.ffi.*` import.
- First-use static initialization stays on the root task. A spawned call that could run a static initializer is not task-safe (section 5.2).
- The parallel scheduler can distribute spawned calls among workers. `Parallel.map` distributes isolated computations. Its meaning is the sequential map; more workers may change only wall time.
- A deadlock ends the run with a diagnostic, a task dump, and status 134 (`Abort`).

## 4. Scoped tasks

### 4.1 `scope`, `spawn`, and `join`

<!-- example: fragment: calls fetch_user, fetch_orders, and build_response and returns a Page, none of which the page defines, and omits the result import -->
```neura
const load_page = func(user_id: int64) -> result.Result<Page> {
    scope {
        let user_task = spawn fetch_user(user_id);
        let orders_task = spawn fetch_orders(user_id);

        let user = user_task.join();
        let orders = orders_task.join();

        return build_response(user, orders);
    }
};
```

**`scope { ... }`** is a statement. Its block is an ordinary block: it has its own bindings, and `return`, `break`, and `continue` act on the enclosing function or loop as they would in any block. What it adds is an exit rule:

- Every ordinary exit, by falling off the end, `return`, `break`, or `continue`, waits until every task spawned in the scope, and every descendant of those tasks, has finished.
- A `return` evaluates its expression first, then waits, then returns the value.
- Waiting is not cancellation. A scope that should stop its tasks early cancels them (section 7) and then exits; the exit still waits for them to finish.
- Scopes nest. A task belongs to the nearest enclosing scope of its `spawn`.

`scope (name) { ... }` also binds the scope's `Std.Concurrent.Scope` handle to a constant `name` visible in the block. The handle cancels the scope's tasks and sets their deadline. The form is allowed in a function with type parameters; each specialization has its own scope identity.

A `scope` is allowed only inside a function body: a function, a method, or a lambda. In a top-level statement or in an initializer it is an error at the `scope` word, "a scope block is only allowed inside a function body", because globals are still being initialized there (section 18). A trap inside a scope does not wait for its tasks: it ends the run (section 4.2).

**`spawn call`** is an expression. Its operand is a call that begins with a name: `fetch_user(id)`, `client.fetch(id)`, `Jobs.twice(21)`, or `handler(request)` for a function value. A lambda is bound to a name first. The call must be a call of a function, a method, or a function value: `spawn Shape.Circle(2)`, which constructs an enum variant, is an error. The `spawn` must be lexically inside a `scope` of the same function body, so a `spawn` in a lambda written inside the scope does not qualify.

1. The parent evaluates the callee expression, including a method's receiver, and then the arguments from left to right, exactly as for the call itself ([Core language](CoreLanguage#functions-and-control-flow)). Overload resolution, casts, and variadic packing happen here.
2. The runtime creates a task for the call, appends it to the runnable queue, and returns a `Task<T>` to the parent, where `T` is the call's result type. A `void` call gives `Task<Unit>`, with `Unit` from `Std.Core` and the single value `Unit.Value`. The task starts from the values of step 1: lowering turns the callee, the receiver, and the arguments into the captures of a function value that takes no arguments and makes the call, and the task runs that value.
3. The parent continues. `spawn` is not a scheduling point; the child first runs when the parent next reaches one.

A `spawn` used as a statement, as in `spawn say("child");`, produces no handle. Nothing can join that task, so the runtime releases its record when it finishes instead of keeping its result until the scope closes. The scope still waits for it.

**`task.join()`** waits until the task has finished and returns its result. Joining again returns the same value. Only the task that executes the scope can join the scope's tasks, because the handle cannot be given to anyone else; the runtime also checks it, and a task identity that is not a live child of the running task is an invalid task operation ([NVR](NVR#scheduler-operations-15)). `Task<T>` also has `is_finished()`, which never waits. A scope may exit without joining a task; its result is then discarded.

Because scopes are lexical, **no task outlives `main`**: when `main` returns, every scope it entered has already waited for its tasks. A background worker that should run for the life of a service is spawned in a scope near the top of `main`, where shutdown can cancel it and wait for it.

### 4.2 Errors and traps

Nothing in [Errors](Errors) changes.

- A task's function returns its failures as values. If `fetch_user` returns `Result<User>`, then `user_task.join()` is that `Result<User>`, and the caller reads it with `match`.
- A trap in any task ends the run at once, with that trap's status. No other task runs afterwards, no cleanup runs, and completed external effects stay visible. The diagnostic names the task, its spawn site, and the spawn chain up to the root task, as in `(task 2 spawned at f.nra:10:21 by task 1 spawned at f.nra:18:24 by task 0)`.
- `Std.Program.Process.exit` from any task ends the run with its status, abandoning every task.

Policies that combine results are named helpers in `Std.Concurrent.Tasks`, not language rules. Each takes a list of calls, where a call is a function value of no arguments, and each opens its own scope, so it has cancelled *and drained* every call it started before it returns.

| Helper | Result |
| --- | --- |
| `all<T>(calls: List<(func() -> T)>) -> List<T>` | Runs every call as a task and returns their results in the order of the calls. It waits for all of them and cancels nothing. |
| `all_ok<T>(calls: List<(func() -> Result<T>)>) -> Result<List<T>>` | If every call returns `Ok`, the values in the order of the calls. Otherwise the first `Err` in the order the calls completed, after cancelling the calls still running and waiting for every one of them. |
| `first_ok<T>(calls: List<(func() -> Result<T>)>) -> Result<T>` | The first `Ok` in the order the calls completed, after cancelling the calls still running and waiting for every one of them. If every call fails, the `Err` of the call that completed last. |

<!-- example: fragment: calls fetch_price, which the page does not define, and omits the result and tasks imports -->
```neura
const quote = func -> result.Result<List<int>> {
    let calls: List<(func() -> result.Result<int>)> = new([
        func -> result.Result<int> => fetch_price("tea"),
        func -> result.Result<int> => fetch_price("cake")
    ]);
    return tasks.all_ok<int>(calls);
};
```

- The helpers take and return lists, not arrays. The language cannot build an array whose length is known only at run time, and a function with type parameters cannot be overloaded for arrays as well. A list literal in `new(...)` writes the calls where the parameter's type is expected, and a loop builds them for a width known only at run time.
- A call must be task-safe and its captures transferable, as for any spawn (section 5). A violation is reported at the program's call of the helper (section 5.2).
- A cancelled call learns of it through `Cancellation.requested()` or through a parked operation that returns `Cancelled` (section 7). A call that never asks runs to its end, and the helper waits for it.
- With no calls, `all` returns an empty list, `all_ok` returns `Ok` of an empty list, and `first_ok` returns an `Err` whose code is `tasks.empty`.
- If the task that called `all_ok` or `first_ok` is cancelled while the helper waits, the helper cancels its calls the same way and waits for them. `all_ok` then returns an `Err` whose code is `tasks.cancelled`. `first_ok` returns the `Err` of the last call that had failed, or an `Err` with the code `tasks.cancelled` when none had.

### 4.3 Scope-bound values

A `Task<T>` or `Scope` must not be reachable after its scope exits. The rule is by type: a type is scope-bound if it is `Task<T>`, `Scope`, or an array, list, or tuple with a scope-bound element. A scope-bound value may be:

- held in a local binding declared inside the scope, including a local list, for a fan-out of unknown width;
- passed as an argument to a call, which returns before the scope can exit.

It may not be returned from a function, stored in a field, global, or enum payload, captured by a lambda, passed to `spawn`, sent on a channel, used as a type argument, or assigned to a binding declared outside the scope.

The implementation makes these rules precise:

- A scope-bound type is `Task<T>`, `Scope`, or an array, list, or tuple with a scope-bound element. It may not be a type argument, so `Optional<Task<int>>`, a channel of tasks, and `Cell<Task<int>>` are errors. It may not be a field or global type, an enum payload type, or the result type of a spawned call (a task cannot return a handle).
- A scope-bound value may be stored only in a local declared inside the innermost enclosing scope: an assignment to that local or to an element of it, or an `append` to a list held in it. A parameter is not such a local, so a function that receives a list of tasks cannot append to it, and a nested scope cannot store into a local of an outer scope.
- A scope-bound value may be an argument of an ordinary call, and a parameter may have a scope-bound type.
- The task and scope handles `Task<T>` and `Scope` are recognized by the trusted library file that declares them (`std/concurrent/task.nra` and `std/concurrent/scope.nra`).

Each error is reported at the escaping expression, in the form `a value of type Task<int32> cannot leave its scope: it cannot be returned from a function`. The reasons are "it cannot be returned from a function", "it cannot be stored in a field or global", "it cannot be an enum payload", "it cannot be a type argument", "a lambda cannot capture it", "it cannot be passed to spawn", "a task cannot return it", and "it can be stored only in a local declared inside that scope".

### 4.4 Grammar and rejected programs

The parser recognizes the contextual words only in these positions:

| Form | Recognized when | Why existing code is unaffected |
| --- | --- | --- |
| `scope {` | `scope` begins a statement and the next token is `{` | A bare name followed by `{` is not a statement in the grammar. Enum constructors with named payloads are always qualified (`Tree.Branch { ... }`). |
| `scope (name) {` | `scope` begins a statement followed by `(`, one identifier, `)`, and `{` | A call statement `scope(name);` is followed by `;`, never `{`. A call of `scope` with no argument or with several, followed by `{`, is not a statement either, and is reported as the rejection below. |
| `spawn name...` | `spawn` begins an expression and the next token is an identifier | Two adjacent identifiers are not an expression in the grammar. `spawn(x)` remains a call of a function named `spawn`; so does `spawn (f)(x)`, unless no function named `spawn` is in scope, in which case lowering reports the rejection below. |
| `select {` | `select` begins a statement and the next token is `{` | As for `scope {`. |

The three words are [reserved words](CoreLanguage#reserved-words): in every other position they name only a member, so a field or a module member `select` keeps its meaning and `let scope = 3;` is [E0284](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0284.md). After `spawn` the parser reads one postfix expression and requires it to be a call: `spawn work;` is rejected with "spawn requires a call, such as 'spawn work(item)'". A `select` arm separator is a comma, and a trailing comma is allowed.

Representative rejections. Each is reported at the named span with both the rule and the offending type or effect. The checks do not depend on the command: `check` and `build` report the same diagnostic.

| Program | Diagnostic at |
| --- | --- |
| `spawn work(x)` outside any `scope` of the same function body, or inside a lambda nested in the scope | The `spawn` expression |
| `spawn update_cache(cache)` where `cache` is a `Map` | The argument `cache`: its type is not transferable (section 5.1) |
| `spawn audit(entry)` where `audit` writes a module global through two calls | The `spawn` expression, with the call chain to the write (section 5.2) |
| A `select` with only a `_` arm, or with two `_` arms | The `select` (it needs at least one arm that waits), or the second `_` arm (a select has at most one) |
| `return user_task;` or `tasks_field = user_task;` | The escaping expression (section 4.3) |
| `spawn (pick())(x)` | The `(`: a spawn operand begins with a name; bind the callee to a name first |
| `scope { ... }` in a top-level statement or an initializer | The `scope` word: a scope block is only allowed inside a function body |
| `scope (a, b) { ... }` or `scope () { ... }` | The `(`: `a scope statement names one scope or none: scope (name) { } or scope { }` |
| A program that spawns a task and imports `Std.DynamicForeign` or has a C import | The first `spawn` expression: `a program that spawns a task cannot use Std.DynamicForeign or import c(...): tasks and native calls cannot share an image yet` |
| A program without a `spawn` that opens a scope or a channel, or uses another scheduler operation, and imports `Std.DynamicForeign` or has a C import | The first such operation, or the program's own call that reaches it when it is inside the library: `a program that uses a scope, a channel, or another scheduler operation cannot use Std.DynamicForeign or import c(...): tasks and native calls cannot share an image yet` |

## 5. Isolation between tasks

A task's mutable state is its own. Objects, arrays, and lists that a task creates stay with it; another task can affect them only by sending it a message. This holds on one scheduler and stays true when section 12 adds cores.

### 5.1 Transferable types

A value given to another task through a spawn (the callee value, a receiver, and each argument) or a channel must have a transferable type:

| Transferable | Not transferable |
| --- | --- |
| `bool`, integers, floats, fieldless enums | Class instances, except the `Std.Concurrent` handles, `.Immutable` classes, and monitors; this includes library collections |
| `string`, and immutable bytes where a library exposes them | Arrays and lists, whose elements can be assigned, so a variadic call whose arguments are packed into an array cannot be spawned |
| A tuple whose elements are transferable | Primitive references (`&int`) |
| A record whose components are transferable ([Types](Types#records)) | A record with a component that is not transferable, which the diagnostic labels |
| A payload enum all of whose variants carry transferable payloads | `MemorySegment`, arenas, and every other native handle |
| A function value, when every closure of its type that the program creates has transferable captures | A function value for which some closure of its type captures an object, array, or list |
| The handles of `Std.Concurrent`: channel endpoints, `Timer`, `AtomicInt64`, `Semaphore`, `Guarded<T>`, and the other classes declared in `std/concurrent/` other than `Task`, `Scope`, and those marked `.NotThreadSafe` (`Pending<T>`). Tasks share a handle by reference, so it is not a parallel item (section 12) | `Task<T>` and `Scope` (scope-bound, section 4.3) |
| An instance of an `.Immutable` class whose fields are transferable ([Types](Types#immutable-classes)) | An instance of a class marked `.NotThreadSafe`, or of a class that extends one, which includes `Std.Concurrent.Pending<T>` (section 6) |
| An instance of a monitor (section 8.1) | The views of `Std.Core.Pointer`: `Pointer<T>`, `ConstPointer<T>`, and `ListPointer<T>`, which are `.NotThreadSafe` ([Pointer contract](https://github.com/libneura/neura/blob/main/docs/lang/Neura0.3.1.md#type-erasure-and-native-code)) |
| The shareable pointers of `Std.Core.Pointer`: `SharedPointer<T>`, `WeakPointer<T>`, and `SoftPointer<T>` when `T` is deeply immutable and transferable, `AtomicPointer<T>`, and `LockedPointer<T>` | `UniquePointer<T>`, and `SharedPointer<T>`, `WeakPointer<T>`, or `SoftPointer<T>` over any other `T` |

The QUIC handle classes of `Std.Net` are host resource handles, whose transfer rules section 8.3 gives. The check is recursive and on static types, and it runs on the specialized program: a generic function is checked at each specialization, and a type that reaches itself is transferable when its other parts are. A named function has no captures, and a closure is transferable when its captures are. The rule for a function value is the union rule of section 5.2 applied to values. Copying a closure does not copy what it captured: a closure that captures an object aliases that object ([Core language](CoreLanguage#function-values-and-closures)), which is why such a closure is not transferable.

A class instance is transferable only if its class is a `Std.Concurrent` handle whose fields are transferable, an `.Immutable` class whose fields are transferable and whose subclasses are too, a monitor (section 8.1), or a shareable pointer of `Std.Core.Pointer` (table above), and neither the class nor a base is marked `.NotThreadSafe`. A task may still allocate and use an instance of a `.NotThreadSafe` class of its own; the class cannot be `.Immutable`, `.ThreadSafe`, or a monitor ([Tags](Tags#threadsafe-and-notthreadsafe)). Transferring such an instance shares it: the task receives a reference to the same object, which is safe because nothing in it changes or because its methods exclude one another. The arguments and the result of a parallel map item are copied into another heap instead (section 12), so an `.Immutable` instance may be one, and a monitor, which is shared through scheduler state, may not. When the class of a rejected value has `synchronized` methods, the diagnostic labels the member that keeps it from being a monitor, as in `'Counter' is not shareable: method 'peek' is exported and not synchronized`. The checks apply at a spawn to the callee value, the receiver, and each argument, each reported at the expression it came from: `a value of type Map<string, string> is not transferable, so it cannot be given to a spawned task`. The same check applies to a channel's element type, to a value sent on a channel or in a `select` send arm, and to the arguments and result of a parallel map item.

A payload enum that holds itself, directly or through tuples and other enums, is transferable when its other payloads are, as any type that reaches itself is. Its boxed payloads ([Types](Types#recursive-enums)) go with it: a spawn, a join or a channel shares the boxes, and a parallel item copies them into the worker's heap and back. The `TRNS` table marks a box's layout when its payload type is transferable, so the runtime check walks into boxes as into any object.

`Std.Core.Error` is not transferable as declared, because its `Custom` variant holds an `ErrorDetail` object ([Stdlib](Stdlib-Design#63-error)). A `Result<T>` therefore crosses a join (section 5.3) but not a channel or a spawn. `Error` has a transferable flattening. `Std.Core.Error.PortableError` mirrors `Error` with one change: its `Custom` variant holds the detail's code and message texts in place of the object. `to_portable(e)` converts an error before it is sent and `from_portable(p)` converts it back after it is received:

<!-- example: check -->
```neura
import Std.Core.Error as error;
import Std.Concurrent.Channel as channels;

const report = func(failure: error.Error, failures: channels.Sender<error.PortableError>) {
    failures.send(error.to_portable(failure));
};
```

A `Custom` error comes back holding a `SimpleDetail` with the same code and message, so `message(from_portable(to_portable(e)))` equals `message(e)`; any other member of a subclass of `ErrorDetail` is lost. Every other variant is copied as it is.

### 5.2 Task-safe calls

A value check alone is not enough: a function can reach shared mutable state without being handed it. A spawned call must be task-safe, meaning that neither it nor anything it can call, transitively:

- reads or writes a module, file, or static binding that is reassignable or whose type is not transferable. Reading a `const` global of transferable type is allowed;
- makes an active use that could run a [static initializer](Types#static-initialization). A class with no static fields that need run-time initialization, and whose bases and interfaces have none, is safe to construct. The guard function that first-use initialization calls records that it started in a reassignable binding of the class's static scope, so a spawned call that reaches a guard is rejected through the first rule, with the binding `$static_started`;
- issues a `neura.ffi.*` request (section 16).

The compiler computes one effect summary per function over the whole linked program, including [prebuilt NeuraIR modules](Modules#prebuilt-neurair-modules), and checks it at each `spawn`. The summary of a function is its own direct reasons together with those of everything it can call: the callee of a call, every implementation a virtual call can run (every override, and every implementation of an interface method, which needs no `override`), the `equals`, `hash_code`, and `to_string` that equality, hashing, and text of a value run on the objects in it, and every constructor, field initializer, and destructor an allocation or `destroy` can run. For a virtual call or a call through a function value, the summary is the union over every implementation and over every function value of that type the program can create. A function or method marked `.NotThreadSafe` is a reason of its own ([Tags](Tags#threadsafe-and-notthreadsafe)); the task that runs `main` is not checked. A function value can be created only where code that can run allocates it: the program's own functions, initializers, and whatever those reach. A closure in a library function that nothing reaches is not counted. That is still conservative: a call rejected for an implementation it never reaches is fixed by narrowing the type or passing the needed value explicitly. The diagnostic names the function that breaks the rule and what it does, and labels the call chain from the `spawn` to the offending operation: each call on the way, and the operation itself. This is the one-line form that `--error-format=short` prints ([Tooling](Tooling#diagnostics)), then the default form:

```text
f.nra:11:13: error[E0601]: the spawned call is not task-safe: it reaches 'bump', which uses the reassignable binding 'counter'
```

```text
error[E0601]: the spawned call is not task-safe: it reaches 'bump', which uses the reassignable binding 'counter'
  --> f.nra:11:13
   |
 5 | const bump = func { counter = counter + 1; };
   |                     ------- uses the reassignable binding 'counter' here
 6 | const audit = func(entry: int) { bump(); };
   |                                  ------ calls 'bump'
...
11 |             spawn audit(3);
   |             ^^^^^^^^^^^^^^ this call must be task-safe
   |                   -------- calls 'audit'
   |
   = note: `neura check --task-safety` reports for every function whether it is task-safe, and why not

For more information about this error, try `neura explain E0601`.
```

This is the diagnostic for a program that declares `let counter: int = 0;`, `const bump = func { counter = counter + 1; };`, and `const audit = func(entry: int) { bump(); };` and spawns `audit(3)` in its `main`.

When the rule is one that a library operation enforces, for example a transferable type that a library function requires, the diagnostic is reported at the program's own call and not inside the library. The same holds for a `spawn` that a library helper makes, such as the workers of `WorkerGroup.with_workers` or the calls of `Tasks.all`: the check is reported at the program's call into the library, and a label marks the place where the library starts the task. A function value that is not transferable has a label at the capture that makes it so; when that capture is itself a function value, its own capture is labelled too, so a closure that a library wraps is traced to the program's capture. These are the messages for a `with_workers` whose `work` function writes the module binding `total`, and for one whose `work` is a lambda that captures an object of class `Box`:

```text
shop.nra:9:9: error[E0601]: the spawned call is not task-safe: it reaches 'add', which uses the reassignable binding 'total'
boxed.nra:13:9: error[E0602]: a value of type func(int32) -> void is not transferable, so it cannot be given to a spawned task
```

`neura check --task-safety` prints the summary of every function of the linked program: whether it is task-safe, the reason when it is not, and whether it could also be the worker of a parallel map (section 12). It never rejects a program for what it reports.

The root task is not restricted. It may use mutable globals as in a program without tasks, because no other task can reach them. A spawned call can read a `const` global whose type is transferable, and can print to the console: `Console.print_line` is task-safe, while reading standard input (`Console.read_line`, and the byte source that `Console.input()` returns) is not, because the console keeps its read-ahead buffer in a reassignable binding that belongs to the root task.

Each `Std` module's page must state whether its functions are task-safe; the `--task-safety` report is the list the compiler uses. [Standard library](StandardLibrary#task-safety) has the statement for each area, and the wiki page of each `Std.Concurrent` module, and of each module with an exception, has its own. The library was audited against this rule in two steps.

- **The pinned set.** The `concurrency-frontend` test runs the report over a program that links what a service usually needs: `Console`, `Map`, `ArrayList`, `TreeMap`, `Float64`, `Duration`, `SystemClock`, `Instant`, `Logger`, `TcpStream`, `TcpListener`, `Strings`, `Regex`, `Random`, and `Json` with its big numbers. It requires that the only functions listed as not task-safe are the console's input functions: `Console.read_line` and the two private functions behind `Console.input()`, `read_input` and `discard_pending`. A library function that joins the list fails the test. Two earlier sources of shared state are gone from this set: a collection's `to_string` keeps its self-containment flag in the instance ([Stdlib](Stdlib-Design#52-equality-hashing-and-text)), and float parsing and the `BigInteger` and `BigDecimal` methods read no module state.
- **The whole library.** The same report over every module except `Std.DynamicForeign` adds only the readers that the union rule makes unsafe; no test pins it. `Hex.decode` and the four `Base64` decoders, which kept a lookup table in a reassignable module binding, left the list when they moved to kernels, as did `Crc32` and `Sha256`; `tests/concurrency/parallel/map.nra` calls both digests from parallel items and a task. The union rule works as follows: `Console.input()` returns a function value of the byte-source type whose body reads the root task's read-ahead buffer. In a program that calls `Console.input()`, the read functions of `BufferedReader` and `Utf8Reader`, which call a byte source, are therefore not task-safe whatever source they were given; in a program that never calls it they are, and `concurrency-frontend` pins both.

A constant that is an object of a class that is not `.Immutable` is module state that a spawned task may not read. `BigInteger.Zero`, `One`, and `Ten` are such constants; a task builds the value with the module's factory function, such as `of_int64`. The time value classes are `.Immutable`, so a task may read `Duration.Zero`, `Instant.Epoch`, `LocalTime.Midnight`, and `ZoneOffset.Utc`.

### 5.3 Results cross a join by transfer

When a task finishes, nothing else can reach what it built: it received only transferable values, it could not touch mutable globals, the scopes it opened have waited for its own children, and its frames are gone. Its result is therefore the only reference to that part of the heap, and handing it to the joiner shares nothing. So `join()` returns any `T`, including a list the child built or a `Result<T>` whose error holds a custom detail object. The handle cannot leave the scope's task, so a second `join()` gives the same reference to the same task, which is ordinary aliasing inside one task.

Join results are not restricted to transferable types: a restriction would make the example of section 4.1 fail to compile whenever `fetch_user` returns `Result<User>`, and no task could return a collection. `Parallel.map` results stay restricted to transferable types (section 12), because its workers may not share a heap.

### 5.4 Memory model

These are the ordering guarantees a program may rely on. An effect A is *visible to* B when:

- A is the evaluation of a spawn's callee and arguments, and B is anything the child does;
- A is anything a task does before it finishes, and B follows a `join` of that task;
- A precedes a send, and B follows the receive that obtains that message;
- A precedes `close`, and B follows an operation that reports `Closed`;
- A precedes a cancellation request, and B follows an observation of that request;
- A and B are operations on one `AtomicInt64`, which are totally ordered, each seeing the latest earlier store;
- A and B are operations on the owner and soft claims of one `SharedPointer` target (`clone`, `release`, `close`, `upgrade` and `is_alive` on its `WeakPointer`s, and `fetch`, `is_available` and `clear` on its `SoftPointer`s), which are totally ordered, each seeing the latest earlier one;
- A and B are operations on one `AtomicPointer`, which are totally ordered, each seeing the latest earlier one;
- A is inside one operation of a `LockedPointer` and B is inside a later one on the same LockedPointer;
- A is inside one `Guarded<T>.with` call and B is inside a later one on the same guard;
- A is inside one call of a synchronized method on an instance, and B is inside a later call of a synchronized method on the same instance (section 8.1).

Isolation means there is nothing else to order: two tasks have no other common state. An `.Immutable` instance that two tasks share never changes after its constructor returns, and the constructor ran before the spawn or send that shared it. The same holds for the boxes of a recursive enum's payloads: the compiler writes a box only while it builds the value, before any spawn or send can share it, and never again. A read-only view of storage that can still change would be common state, so a `ConstPointer` stays in its task even when its value type is immutable. A host resource, such as a QUIC connection, is not shared program state: what a task does with one is an external effect that the scheduler orders like any other request (section 8.3). The reference scheduler's FIFO order is deterministic but is not part of this model (section 3).

## 6. Channels and `select`

**Channels are the default way to share work.**

<!-- example: fragment: one statement that opens a channel of Job values; Job and the channels import are not defined here -->
```neura
import Std.Concurrent.Channel as channels;

let (jobs, next_job, jobs_closer) = channels.open<Job>(64);
```

`open<T>(capacity)` returns a `Sender<T>`, a `Receiver<T>`, and a `Closer<T>`. `T` must be transferable; the compiler rejects an element type that is not (`Result<int>`, for example, because `Std.Core.Error` is not transferable; section 5.1 gives the transferable form of an error). A coordinator keeps the closer and hands out the endpoints, so a worker that only receives cannot send or close. `open` is the only way to make an end or the `State` identity the three share: their constructors take a seal internal to the channel module, so a program cannot wrap a channel again as an end of another element type, and a value received always has the type the channel was opened with. All three are transferable handles. A channel is charged to the heap budget when it is opened (section 10.3).

| Rule | Behavior |
| --- | --- |
| Capacity 0 | A rendezvous: `send` parks until a receiver takes the value. |
| Capacity above 0 | A FIFO buffer of that many values. `send` parks while it is full, which is how a slow consumer slows its producers. A negative capacity traps with `invalid argument: capacity`. |
| Order | Values are received in the order their sends committed. Parked senders and parked receivers are each served first come, first served. |
| `close()` | Idempotent. Afterwards a send reports `Closed`. Values already buffered are still received, in order; receivers see `Closed` only once the buffer is empty. Senders parked at the close wake with `Closed`, and their values are not delivered. |
| Lifetime | A channel is an ordinary collected heap object. Nothing closes it automatically. |

Operations report typed outcomes. Closure and cancellation are expected events, not errors:

| Operation | Result |
| --- | --- |
| `sender.send(value)` | `SendOutcome`: `Sent`, `Closed`, or `Cancelled` |
| `receiver.receive()` | `Received<T>`: `Value(T)`, `Closed`, or `Cancelled` |
| `sender.try_send(value)` | `TrySendOutcome`: `Sent`, `Full`, or `Closed`; never parks |
| `receiver.try_receive()` | `TryReceived<T>`: `Value(T)`, `Empty`, or `Closed`; never parks |

A `send` or `receive` that can complete does so even when the task's context is cancelled; cancellation is reported only by an operation that would otherwise park.

<!-- example: fragment: a worker function that uses Job, Outcome, handle, and the channels import, none of which the page defines -->
```neura
const worker = func(next_job: channels.Receiver<Job>, results: channels.Sender<Outcome>) {
    loop {
        match (next_job.receive()) {
            channels.Received.Value(job) => {
                results.send(handle(job));
            },
            _ => {
                return;  // Closed or Cancelled: stop taking work.
            },
        }
    }
};
```

**`select`** waits on several operations and performs exactly one.

<!-- example: fragment: a select statement, allowed only inside a function body; inbox, outbox, reply, slow, handle, note_sent, and logger are not defined -->
```neura
select {
    let message = inbox.receive() => {
        handle(message);
    },
    let outcome = outbox.send(reply) => {
        note_sent(outcome);
    },
    slow.join() => {
        logger.warn("backend answered late");
    },
    _ => {
        // Nothing was ready. Without this arm, select parks.
    },
}
```

- An arm is `[let name =] operation => { block }` (`const` instead of `let` makes the binding constant), or `_ => { block }`, the default arm, which may appear once and anywhere among the arms. The operation is a call of `send` (with one argument), `receive`, `join`, or `wait` (with none), without type arguments, on an object whose class provides `select_handle()` and a `<member>_selected(code)` function: `Sender`, `Receiver`, `Task`, `Timer`, and `Pending` do. A `wait` arm is a wait of a `Std.Concurrent.Timer` or of a `Std.Concurrent.Pending`, by the receiver's class: a wait arm on any other class is `E0606`, "a wait arm waits on a Std.Concurrent.Timer or a Std.Concurrent.Pending", whatever its `select_handle()` gives. The NeuraIR verifier holds the same rule for lowered NeuraIR, so a `.nir` file cannot place a timer or request arm on another handle. The binding receives what `<member>_selected` returns for the committed outcome, which is what the member would have returned on its own; the name `_` discards it, and an operation with no result cannot be bound. A send arm resolves `send` like any other call; no earlier plain `send` on that channel is needed. A select needs at least one arm that waits. It is allowed in any function body and does not need an enclosing `scope`.
- Receivers and arguments of every arm are evaluated once, in source order, before anything is attempted. The value of an unselected `send` is evaluated and then dropped.
- Exactly one operation commits, and only its block runs. No other arm has any effect.
- **Rotating preference.** Each task counts the selects it has committed, whichever arm committed, the default arm included. A select with `n` listed arms starts its scan at arm `count mod n` and proceeds cyclically in source order; the first ready arm commits. Selection is thus reproducible, and an arm that is always ready cannot starve the others. A send arm is ready when the send would complete, and committing it performs the send.
- If no arm is ready, the `_` arm runs when present. Otherwise the task parks on every arm, and the first operation another task or the runtime completes for it is the one that commits. The select is then a scheduling point.
- Taking `_` arms the select's timer arms, as parking on them would, once per timer: each one's deadline is outstanding from then on (section 10.2), so a later scheduling point reads the clock and the arm becomes ready in a select that keeps taking `_`. A loop that never parks reaches such a point only at a poll that ends its turn; a program that uses a select or a timer has polls even when it never spawns (section 10.2), so the arm fires there too. An armed timer also keeps a run that would otherwise be deadlocked waiting until its deadline passes (section 10.5). Opening a timer arms nothing. A deadline armed by taking `_` also ends when the task that armed it finishes, unless another task waits on the timer; a task that later waits on it arms it again. An armed timer stays reachable through the scheduler's deadlines until it fires or that release, even when the program has dropped it, so collection never removes a deadline and cannot change the schedule, and its cells (the timer's 8 and its object's) count against `--max-heap-cells` until then: a loop that arms and drops timers with long deadlines reaches the heap limit at the same step in every tier.
- The order of preference is: a ready arm, then the `_` arm, then cancellation. A select whose task is cancelled while parked, or that finds its context already cancelled with nothing ready and no `_` arm, commits `Cancelled` on an arm that is not a `join` arm (a channel or timer arm), chosen by the same rotation. A `join` arm is never cancelled (C9): a select that has only `join` arms keeps waiting.
- The result of the scheduler operation is one value: the committed arm's index in the low half and its outcome in the high half. The default arm's index is the number of listed arms. Lowering turns it into a dispatch over the arms ([NVR](NVR#scheduler-operations-15)).

### 6.1 Waiting for a host request in a `select`

A host operation that would park its task can instead be **started**. It then runs while the task goes on, and its result is collected later:

<!-- example: fragment: a select over a started sleep and a channel; inbox and handle are not defined -->
```neura
import Std.Concurrent.Pending as pending;
import Std.Time.Duration as durations;

last sleeping = pending.start_sleep(durations.of_millis(100));
select {
    let finished = sleeping.wait() => {
        handle(finished);
    },
    let message = inbox.receive() => {
        sleeping.abandon();
    },
}
```

A starting operation returns a `Std.Concurrent.Pending<T>` at once, where `T` is what the blocking operation returns. Only the library makes a `Pending`: its constructor and `Pending.of` are `.Internal`, so a program that names either is `E0911`, and they take a seal from an internal module that no program can import, as the QUIC handles' constructors do (section 8.3); reflection keeps only its name (`ReflectPolicy.Strip`), so a program cannot build one around a handle it chose. In this release `Pending.start_sleep(span)` starts the sleep of `SystemClock.sleep(span)`, and `Std.Net.Quic.QuicPending` starts the waiting QUIC operations: `start_read(stream, maximum)`, `start_write(stream, data)`, `start_accept_stream(connection)` and `start_accept(endpoint)`, each also with a timeout; `Std.Net.TcpPending` starts `TcpStream` reads and writes and `TcpListener` accepts. Each starting operation lives in a module of its own, not on the class or module of its blocking form, because a program that links a scheduler operation is a task image (section 10.2): importing `SystemClock` or `QuicStream` alone keeps a program's image as it was.

- **`wait()`** parks until the request has completed, then returns its result. A later `wait()` returns the same result again: the `Pending` keeps it. `wait()` itself is not cancellable, like `join`. Cancelling the task cancels the request instead (section 7), so the wait still ends.
- **`cancel()`** asks the host to cancel a request that has not completed, and returns at once. A later `wait()` returns either the completion, if the operation finished first, or the operation's `Cancelled` error. It does nothing after completion.
- **`abandon()`**, and **`close()`** for `using`, give a request up that has no kept result: it is cancelled when its service can be, and its answer is dropped when it arrives. Until that answer is delivered, at a later scheduling point, the request keeps its slot under `--max-pending-requests` (section 10.3), so a loop that abandons and starts again without reaching a scheduling point can hit the limit, earlier at a larger quantum; `cancel()` then `wait()` frees it at once. A later `wait()` fails with `invalid state: the started request was abandoned` (status 134). They do nothing once a result is kept.
- **In a `select`**, `let r = p.wait() => { ... }` is an arm. It is ready once the request has completed; completions are delivered at scheduling points, in request order (section 10.4). An arm that loses keeps its request: the completion stays for a later `select` or `wait()`, so no data is lost. A `Pending` whose result is kept, or that was abandoned, is always ready.
- **Cancellation of a parked select.** A request arm, like a `join` arm, is never committed with `Cancelled`. When the task is cancelled, its started requests are cancelled; the select then commits `Cancelled` on a channel or timer arm, by rotation, if it has one, and otherwise waits for the request's answer, which arrives promptly for a cancelled request.
- **Dropping a `Pending`.** A started request is ended by `wait`, a select arm, `cancel` then `wait`, or `abandon`. Dropping its `Pending` without one of them leaves the request pending until the task ends, holding its `--max-pending-requests` slot and, for a stream operation, its direction: a QUIC read on that stream then fails with `quic.busy`, a TCP read is given the data the dropped read takes first, and a TCP write or `shutdown_write` of that stream fails at once, as each does until the stream's started write has been waited for. An abandoned started write ends the stream's writing side instead: its later writes are refused with a message that names the abandon, and `shutdown_write` works ([Stdlib 11.4](Stdlib-Design#114-stdnet)). There are no finalizers: collection never ends a request.
- **One task.** A `Pending` belongs to the task that started the request. It is `.NotThreadSafe`, so passing it to `spawn`, sending it, or making it a parallel item is `E0602` (section 5.1). Three paths that the language allows for any `.NotThreadSafe` instance still reach another task: a task's result (section 5.3), the state of a `Guarded<T>` built by `create` (section 8), and the target of a `Std.Core.Pointer.locked` pointer, which a `Guarded` holds. The runtime checks those: a request used by another task than the one that started it traps with `invalid task operation: a started host request belongs to the task that started it`, and one whose starting task has finished, which released it, with `invalid task operation: not a started host request`, both status 132.

## 7. Cancellation, deadlines, and resources

**Cancellation is cooperative and scoped.**

<!-- example: fragment: a scope statement without its function; request, call_backend, query, and durations are not defined -->
```neura
scope (request) {
    let _ = request.cancel_after(durations.of_seconds(2));
    let reply_task = spawn call_backend(query);
    return reply_task.join();  // Ok, or the backend's own Cancelled error.
}
```

- Every scope has a signal. `Scope.cancel()` requests cancellation of the scope's tasks and all their descendants. It is idempotent and cannot be undone.
- A child's context is its scope's signal joined with everything that scope's own task inherited. Cancelling an outer scope therefore cancels every task below it. A scope's deadline is the earlier of its own and its parent's; a nested scope cannot extend one.
- `cancel_after(duration)` and `cancel_at(instant)` set a deadline on the run's monotonic clock; a later call replaces the scope's own deadline. Both read the clock and return `Result<Unit>`, which is `.NoDiscard`: a statement that drops it warns, so a program that ignores a failure says so with `let _ = ...;`. The clock is granted by default; under `--deny-clock` they return the clock's `Err` (`CapabilityDenied`) and set nothing. Virtual time (section 14.4) changes what the clock reads, not who may read it, so the same holds there. `Scope.deadline()` returns the monotonic reading at which the scope's tasks are cancelled, as an `Optional<Duration>`: the earlier of the scope's own deadline and the one it inherited, or `None`.
- A request wakes every parked channel operation, every parked timer wait, and every parked cancellable host request (section 10.4) of the affected tasks. The channel operation returns `Cancelled`, and so does a timer wait. The host operation returns an `Io` error of kind `Cancelled` (`IoErrorKind.Cancelled`), unless it had already finished.
- A running task is never interrupted. A CPU loop asks: `Std.Concurrent.Cancellation.requested()` returns whether the current task's context is cancelled, and `remaining()` returns the time to its deadline, if it has one, negative once it has passed. The root task's context is never cancelled, and cancelling a scope does not cancel the task that runs the scope, only the tasks spawned below it.
- A deadline passes when the driver next reads the clock at or after its time. It reads the clock at every scheduling point while a timer or a deadline is armed: when the running task parks, finishes, or ends its turn, and when every task is parked and the scheduler waits for the clock. A task that never parks still ends its turn: when its quantum is spent and a deadline, a timer, or a host request is outstanding, the turn ends even if no other task can run, so a deadline stops a task that is the only runnable task and only computes (section 10.2). That task sees the request the next time it asks `Cancellation.requested()`. A request made with `cancel()` by a task that is running takes effect at once.
- A task whose cancellation was requested before it first runs still starts, and sees the request on entry.
- A request also cancels the affected tasks' started host requests (section 6.1) that are pending and cancellable, in the order they were started, whatever each task is doing. `Pending.wait()` is not cancellable, like `join()`: it waits for the request's answer, which is then its completion or the `Cancelled` error, so a task drains what it started.
- `join()` is not cancellable. It always waits for the child's actual result, so a timed-out request can cancel its work and still drain it before releasing what the work was using.
- **One commit point.** Cancellation and completion compete inside the runtime, and exactly one wins. If a send or a host write committed before the cancellation was processed, the operation reports success and the effect stays visible. A cancelled write reports how many bytes were written first.

**Resources.** The language has no destructors that run at scope exit, and this design adds none ([Object lifecycle](ObjectLifecycle), [Stdlib](Stdlib-Design#55-resources)). Concurrent code gets a cleanup path from scoped library helpers instead:

<!-- example: fragment: one call of files.with_open without its imports, path, and summarize -->
```neura
let outcome = files.with_open<Summary>(path, files.OpenMode.Read, func(file: files.File) -> result.Result<Summary> {
    return summarize(file);
});
```

`File.with_open<T>(path, mode, body)` and `TcpStream.with_connection<T>(host, port, body)` open a resource around a body. Each helper:

- opens the resource, and returns the open error without calling the body if that fails;
- runs the body in a scope it owns, so every task the helper started that borrows the handle has finished when the body's scope exits;
- closes the resource exactly once on every ordinary completion: a returned value, a returned error, and a cooperative cancellation;
- reports both failures when both happen: a body `Err` with a failed close returns a `Context` error whose cause is the body's error and whose message carries the close error's message (`closing the resource also failed: ...` from `File.with_open`, `close failed after the body failed: ...` from `TcpStream.with_connection`). A body `Ok` with a failed close returns the close error.

`Std.Io.Closeable.release<T>(resource, outcome)` is that closing rule on its own, for a resource the two helpers do not cover: it closes the resource and combines the result with the outcome of the work, and a program calls it exactly once, after the work, on every ordinary completion. `File.with_open` is `open`, the body in a scope, and `release`. A file is closed even when the body closed it already, which reports no error, because a second `close` does nothing.

A trap still ends the run without cleanup, and the runner then closes every file and socket the run left open, as it does for any run. A body can only return or end the run, which is what makes the helper sufficient.

## 8. Shared state

**Start with task-local mutable state.** Most shared state is better owned by one task that serves requests over a channel:

<!-- example: fragment: cache_owner without the CacheRequest enum and the channels and hash_maps imports it uses -->
```neura
const cache_owner = func(requests: channels.Receiver<CacheRequest>) {
    let entries = hash_maps.create<string, string>();  // Owned by this task alone.
    loop {
        match (requests.receive()) {
            channels.Received.Value(request) => {
                match (request) {
                    CacheRequest.Put { key, value } => {
                        entries.set(key, value);
                    },
                    CacheRequest.Get { key, reply } => {
                        reply.send(entries.get(key));
                    },
                }
            },
            _ => {
                return;
            },
        }
    }
};
```

`entries` is an ordinary map. No other task can reach it, so it needs no synchronization, and the request channel's capacity bounds the backlog.

Three synchronized handles exist, each transferable:

| Handle | Contract |
| --- | --- |
| `AtomicInt64` | `create(initial)`, `load`, `store`, `add`, `compare_exchange`. Sequentially consistent: all operations on one atomic form a single order consistent with each task's program order. `add` returns the sum and is checked like any `int64` addition: it traps on overflow, leaving the value unchanged. |
| `Semaphore` | `create(permits)`; `acquire()` parks until a permit is free and returns `Acquired` or `Cancelled`; `try_acquire()` returns a `bool` and never parks; `release()` wakes the longest-waiting task. A semaphore is a channel of `bool` permits, so waiting tasks are served first come, first served and a wait can be cancelled. Releasing more permits than were created traps with `invalid state: released more permits than were created`; a negative count traps with `invalid argument: permits`. |
| `Guarded<T>` | `create<T>(initializer)` runs `initializer` in the calling task and wraps the state it builds; the state is reachable only through the guard. The initializer's captures must be transferable, and it must be task-safe whichever task calls `create` (E0601), so it cannot return an object that a reassignable global also holds. `new Guarded<T>(state)` takes only a transferable `T` (E0602): the caller could keep an alias to any other state, so such a state is built by `create`. `with<U>(func(state: T) -> U) -> U` runs the function with exclusive access. The function's captures and `U` must be transferable, and it must be task-safe, so no reference to the state can escape. `Guarded` is `.ThreadSafe`, so a `with` body that is not task-safe is reported as E0608 on `with`. A second task calling `with` parks until the first returns, first come, first served, and that wait is not cancellable because `with` has no outcome for it. Calling `with` on a guard the task already holds is the program trap `invalid state: guard already held`, status 134. |

**Restriction: guard functions are checked by type.** The checks on the functions given to `create` and `with` apply the union rule of section 5.2. They do not follow which function value reaches the guard; that would need flow analysis. Instead every closure of the same function type that the program creates must have transferable captures (E0602) and be task-safe (E0601, or E0608 for `with`). So a program that makes an unrelated closure of type `func() -> Box`, one that reads a reassignable global, cannot call `create<Box>`. The report labels that other closure. To work around it, make the other closure task-safe, or give it a different signature, such as a named function or a wrapper class. A flow-sensitive check that looks only at the functions that reach the guard is a planned follow-up.

There are no concurrent collections; build one on `Guarded<T>` or as an owner task. Objects of the program's own classes are shared through the rule of section 8.1.

### 8.1 Monitors

A *monitor* is a class whose instances tasks share and whose methods exclude one another. `synchronized` on a method makes it run with exclusive access to its receiver; on a class it marks every exported method with a body ([Tags](Tags#synchronized)). A synchronized method, and a lambda passed directly to `Guarded.with`, does not emit a [`Std.Events`](Stdlib-Design#20-stdevents) event, directly or through calls the compiler resolves ([E0550](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0550.md)): the handlers would run while the state is locked.

<!-- example: run -->
```neura
import Std.Io.Console as console;
import Std.Program as program;

/// A running total that tasks share.
synchronized let Tally = class (
    let count: int64 = 0;

    export let add = func(amount: int64) -> int64 {
        for (let i: int64 = 0; i < amount; i++) {
            let seen = count;
            note();
            count = seen + 1;
        }
        return count;
    };

    export let add_twice = func(amount: int64) -> int64 {
        add(amount);
        return add(amount);
    };

    export let total = func -> int64 => count;

    let note = func {};
);

const contribute = func(tally: Tally) -> int64 => tally.add_twice(25);

let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let tally = new Tally();
        scope {
            for (let i = 0; i < 8; i++) {
                spawn contribute(tally);
            }
        }
        console.print_line(tally.total().to_string());
        return program.ExitCode.Ok;
    };
);
```

```text
400
```

Each addition reads the count, makes a call, which is a scheduling point (section 10.2), and writes the count back. Without the guard a task could be switched out between the read and the write and lose an update; with it, the total is exact under every schedule. [monitor.nra](https://github.com/libneura/neura/blob/main/examples/concurrency/monitor.nra) is a complete program with a monitor, an `.Immutable` value class, and `.Pure` and `.ThreadSafe` functions.

**The shared-object rule.** This release records the following decision, which [Status](Status#recorded-decisions) lists. An instance may be shared between tasks, which means captured by a spawned call, passed to one, or sent on a channel without its ownership moving, when its class is a monitor. The compiler decides it over the linked, specialized program:

- every exported method of the class and of its bases is `synchronized`. Constructors and destructors are exempt, because they run before the object is shared and when nothing refers to it any more; so are bodyless requirements, whose implementations are methods of subclasses. The accessors of a class with synchronized methods take the guard automatically;
- every exported instance field is `last` or `const` with an [immutable type](Types#immutable-classes), or has accessors, which code outside the class always goes through;
- every instance field, exported or not, has a transferable type (section 5.1): numbers, text, `.Immutable` objects, other monitors, and `Std.Concurrent` handles. State such as a map lives in a `Guarded<T>` field or with an owner task. The runtime checks the layout of every object reachable from a value it gives to another task ([NVR](NVR#scheduler-operations-15)), and this rule keeps a monitor's own fields inside that check;
- no code borrows an instance field with `&` ([Types](Types#primitive-references)), in any method, constructor or field initializer of the class or of a subclass, called or not. A borrowed field is kept in a reference box, the one box layout the program has for its primitive type, and the image cannot mark that layout transferable for one class without marking every primitive reference of the type, which tasks must not share. A borrow of a field may also be kept and returned ([Types](Types#primitive-references)), so a synchronized method could hand out an alias that outlives its guard. The field therefore breaks the rule even where the borrow lasts only for a call made under the guard. The error is reported where the instance crosses to another task, with a label at the borrow: `'Counter' is not shareable: its field 'count' is borrowed with '&' here, and tasks cannot share a borrowed field`. Borrow a local copy instead, and assign it back in the same method:

<!-- example: check -->
```neura
const bump = func(value: &int) {
    value += 1;
};

synchronized let Counter = class (
    let count: int = 0;

    export let add = func {
        let value = count;
        bump(&value);
        count = value;
    };
);

const work = func(counter: Counter) => counter.add();

const run = func() {
    let counter = new Counter();
    scope {
        spawn work(counter);
    }
};
```

- its state is reached only through the receiver of its own methods: no code reads or writes a field of an instance, or calls one of its methods that is not exported, through any reference other than `instance` (or a bare member name) in the class's own methods, constructors, and field initializers. A function value that captures the instance counts as another reference. A violation is reported as `'take_all' uses the field 'balance' of an instance other than its receiver, without that instance's guard`;
- every subclass is a monitor. A class marked `.NotThreadSafe`, or that extends one, cannot have `synchronized` methods (`E0610`).

Besides monitors, two kinds of objects that no code writes after they are built are shared as they are: instances of `.Immutable` classes (section 5.1) and the boxes that hold a recursive enum's payloads ([Types](Types#recursive-enums)), which no source code can name or change.

The parameters and results of a monitor's methods may have any type. A method runs in the task that calls it, so a list passed to it or returned by it stays with that task, and the field rule keeps every reference into the monitor's own state inside the monitor. A class that has synchronized methods and breaks a rule still runs each synchronized method under the guard; it is only its instances that cannot be shared, and a spawn that tries is rejected with the reason as a label (section 5.1). Lowering records `class.shareable` on a class whose declaration satisfies the first two rules ([NeuraIR format](NirFormat#revision-110-symbol-attributes-and-deferred-initialization)); the other rules depend on the whole program and are checked after linking.

**The guard.** Each instance's guard is built on the scheduler's guard operations, the ones `Guarded<T>` uses (`guard-open`, `guard-enter`, `guard-exit`), so it behaves as a guard does everywhere: a task that finds the guard held parks first come, first served, the wait is not cancellable, a task dump shows `parked: guard N (held by task M)`, a cycle of waits is a deadlock reported with its wait chain (section 10.5), and schedule exploration and record and replay treat it like any other scheduler operation. The field initializers of the base-most class that declares a synchronized method open the guard, before any constructor body runs, so a constructor may call synchronized methods. Each guard is charged 8 heap cells (section 10.3) and released when the instance is collected.

**Re-entry.** A synchronized method may call the methods of its own receiver, synchronized or not, written `instance.add(1)` or `add(1)`, without taking the guard again. This differs from `Guarded<T>.with`, which never re-enters. The compiler gives each synchronized method a locked copy of its body, named `$locked.<name>` in task dumps and traces: the method enters the guard, calls the locked copy, and leaves the guard, and a call on the receiver from a locked body goes to the locked copy of its target, and of the target's overrides, so dispatch is unchanged. Re-entry through any other path, such as passing `instance` to a function that calls back into it, calling through a function value that captured it, or calling through another reference to the same object, takes the guard again; the task already holds it, so that is the program trap `invalid state: guard already held` (status 134), as for `Guarded<T>.with`. A dynamic rule, with the holding task and a depth kept in the instance, would need an operation that tells a task its own identity, which the runtime does not have; the receiver rule covers a method calling its siblings without a runtime change.

**Release.** The locked copy's return is the only way out of a synchronized method: a trap ends the run (section 4.2), so does `Std.Program.Process.exit`, and cancellation is cooperative (section 7), so a cancelled task leaves a synchronized method by returning, and the guard passes to the next waiting task.

**Waiting inside.** A synchronized method may park (a receive, a send to a full channel, a join, a timer wait, a scope exit, an overlapping host request) and holds the guard while it waits; the tasks that call the instance meanwhile wait too. A task that a synchronized method spawns and that calls back into the same instance waits for the guard, so a method that then waits for that task, at a join or at its scope's exit, deadlocks. Keep waits out of synchronized methods where a caller does not expect them.

**Without tasks.** In a program that has no `spawn`, synchronized methods compile to plain methods: there is no guard, no locked copy, no extra step, and no heap cell, so the run is the same with and without the tag. A module compiled alone has no guard either and gets one when it is linked into a program that spawns, as it gets its polls (section 10.2).

**Stages.** NeuraIR lowering checks the placement of `synchronized` (E0921, E0922), sets the `synchronized` attribute, and records `class.shareable`. After linking and specialization, a program that spawns gets the locked copies, the guard calls around each synchronized method, and the guard opening in field initializers, and the isolation check of section 5 decides which classes are shareable. IR optimization leaves every scheduler operation in place and does not inline in a program with tasks, so no call moves across a guard. Conversion turns the guard calls into scheduler exits and marks the layouts of shareable classes in the `TRNS` table. The runtime is unchanged.

### 8.2 A monitor or `Guarded<T>`

| | Monitor (`synchronized`) | `Guarded<T>` |
| --- | --- | --- |
| State | Fields of transferable types | Any `T`, including collections and objects |
| Access | Calls of its methods, which may call each other | One function value at a time, through `with`; its captures and result are transferable |
| Re-entry | Calls on the receiver | The trap `invalid state: guard already held` |
| Interface | The class's own methods, so callers need not know about the guard | The state's type, behind `with` |
| Use it for | A small object whose fields change together, such as a counter, an account, or a rate limiter, with an API of methods | A collection, or state that holds references, shared by tasks |

A monitor may keep a `Guarded<T>` field for a collection and expose methods that call `with` on it, which gives a collection an API of methods.

### 8.3 Host resource handles

Some library resources live in the host, not in the program: a QUIC endpoint, connection or stream (`Std.Net.Quic`). The library represents each by an `.Immutable` handle that holds only the host's identifier and fixed settings, such as a default timeout. Because its fields are transferable, such a handle crosses a spawn or a channel (section 5.1), and several tasks can use one resource at the same time: a coordinator accepts the streams of a connection and gives each to a task of its own.

This shares no program state. Every operation on a handle is a host request, which the scheduler issues in order and a trace records and replays like any other (section 11). The memory model of section 5.4 is unchanged: two tasks still have no common program state, and what they do to the host resource is an external effect, as a write to the same file is.

- **One pending operation per direction.** A resource takes at most one waiting operation of each kind at a time: for QUIC, one `accept` per endpoint, one `accept` of a stream per connection, and on each stream one read and one write. Another one fails at once with the Custom error `quic.busy` and is never queued, so the order of completions never depends on a hidden queue. Different streams, and a read and a write on one stream, run concurrently. A started operation (`Std.Net.Quic.QuicPending`, section 6.1) holds its direction from its start until the provider has answered it, not until the program waits for it: a read, started or not, beside a started read still in flight fails with `quic.busy`, and a cancelled or abandoned one frees it when the provider settles the cancellation. The cancel reaches the provider at the next scheduling point (it is a `Cancel` event of the driver), and the provider settles it at once, so once `wait()` has returned `Cancelled` the direction is free; an operation started after `cancel()` or `abandon()` but before a scheduling point can still fail with `quic.busy`, depending on where the quantum ends. A TCP stream's started write (`Std.Net.TcpPending`) holds the writing direction longer, until the program has waited for it: the count it sent is part of that answer, and a write, or the end that `shutdown_write` sends, after an unknown count would leave the peer a byte stream with a gap. Abandoning it ends the writing direction for good.
- **Closing.** Any task may close a resource. Afterwards every operation on it, by any task and through any copy of the handle, fails with `IoErrorKind.Closed`, including operations already waiting, whose tasks wake with that error. The host never gives a closed resource's identifier to a later resource, so a stale handle cannot reach one.
- **When a connection is serviced.** A live QUIC connection sends what its writes left in OpenSSL's buffers, sends acknowledgments and keeps its timers running while the program computes, in an image with tasks or without: while the provider holds an endpoint or a connection, the driver runs the program in slices of steps and processes the connections' events between them ([NVM](NVM#host-services)). A slice changes no scheduling decision, tick or trace (section 10.2), so the same program records the same trace whether or not its connections were serviced. Not serviced: the inside of a kernel or of a joined parallel item, a blocking synchronous host call, a run under the shadow oracle (`NEURA_TIER_CHECK=2`), which services only at driver checks, and a debugger launch. `close` waits until the connection has sent its data and terminated or its timeout passed, and the end of the run closes every connection still open the same way, within two seconds.
- **The QUIC handles.** `QuicEndpoint`, `QuicConnection` and `QuicStream` are `const` and `.Immutable`, with fields of transferable types. Their default timeout is fixed when they are created, from `QuicConfig.read_timeout`, and each waiting operation has a form that takes its own timeout: an overload, or for `QuicEndpoint`, whose `accept` implements `Listener`, `accept_within`. Only the library can create them: their constructors are `.Internal` (`E0911` outside the library) and take a seal that no program can import.

### 8.4 Accepted connections: a single-owner hand-off

A listener and a stream are `.NotThreadSafe` class instances, so they stay in the task that holds them (section 5.1). A server that serves each connection in a task of its own hands the connection over before it becomes a stream. `TcpListener.accept_handle` accepts a connection and returns an `AcceptedConnection` (`Std.Net.AcceptedConnection`): an `.Immutable` handle of transferable fields, the host's connection ID and its address text, which only the library can create. It crosses a spawn or a channel, and the serving task calls `TcpStream.adopt` on it to get the stream.

`TlsAcceptor.accept_handle` hands a connection over before its handshake: it takes only the TCP connection, and the handle carries the acceptor's server settings. `TlsStream.adopt` runs the handshake in the adopting task, overlapped and within the acceptor's `handshake_timeout`, so a client that stalls its handshake delays only that task, never the accepting one. A failed handshake closes the connection and is reported only to the adopting task. So does a cancelled one: cancelling the adopting task's scope while `TlsStream.adopt` waits drops the handshake, which closes the connection, and `adopt` fails with Cancelled. Adopting a TLS handle with `TcpStream.adopt`, or a TCP one with `TlsStream.adopt`, fails with the Custom error `net.handoff_kind` and leaves it unadopted. The adopted stream waits through the overlapped TLS services, so its reads and writes let other tasks run.

- **The host decides the one adoption.** A handle can be copied into several tasks, so its type cannot make adoption happen once. The host marks the accepted connection unadopted, and `TcpStream.adopt` claims it with `neura.net.handoff.adopt`, which does not overlap and so completes before another task runs ([NVM](NVM#host-services)). Of two tasks that adopt copies of one handle, the first request gets the stream; the other fails with the Custom error `net.adopted`, or with Closed when the stream was already closed. `tests/concurrency/io/handoff-tests.nra` checks this under 16 explored schedules (section 14.4), and `stdlib-net-tls-loopback` checks the TLS hand-off with a client that never completes its handshake.
- **IDs are never reused** within a run, so a stale handle cannot reach a later connection.
- **Unadopted connections are bounded.** A listener keeps at most its `max_unadopted` connections (64 by default) accepted and not yet adopted. At the limit, `accept_handle` fails at once with the Custom error `net.unadopted_limit` and takes no connection, which waits in the system's queue. `AcceptedConnection.close` releases a connection no task will serve, and the end of the run closes any that are left, as it closes every socket.
- **Served connections are bounded too.** `Std.Net.Rpc.GrpcServer.serve_on` and `serve_tls_on` serve at most `ServeSettings.max_concurrent` connections at once (1,024 by default). The accept loop takes a `Semaphore` permit before each `accept_handle`, and each connection's task returns it when it ends, on every path. At the limit the loop waits, and the system's queue holds new connections, so a client that opens connections faster than they close cannot grow the run's tasks without bound. `stdlib-net-rpc` checks this with a limit of 2 and four clients. The limit is far above a listener's `max_unadopted`, so the accept loop treats `net.unadopted_limit` as a wait: it pauses, 10 ms at first and doubling up to a second, for the connections' tasks to adopt theirs, and accepts again.
- **One owner.** After adoption only the adopting task uses the stream, so the hand-off shares no program state and needs no rule for concurrent operations on one stream. The memory model of section 5.4 is unchanged.
- **Record and replay.** The hand-off requests are host requests like any other, recorded and replayed (section 11). `concurrency-io` replays a run with a hand-off and an adoption race and compares the output.
- **A parallel item can hold the handle but never adopt it (E0601).** The transfer rules accept an `AcceptedConnection` as a `Parallel.map` item, since it is `.Immutable`, but adopting is a host request, which a worker may not make (section 12): a worker that adopts is rejected with E0601, `the worker of a parallel map must compute in isolation` (`tests/ui/concurrency/handoff-parallel-worker.nra`). The handle is inert inside the item.

Serving a connection's streams, as HTTP/2 does, stays inside the one task that adopted it.

## 9. `Std.Concurrent`

One module per type, as in the rest of the [library](Stdlib-Design#42-source-layout). `Std.Concurrent` sits after `Std.Time` in the dependency order and imports only `Std.Core` and `Std.Time`, except `Pending`, which also imports `Std.Io.Closeable` so that `using` can abandon a request.

| Module | Contents |
| --- | --- |
| `Task` | `Task<T>` with `join()` and `is_finished()` |
| `Scope` | `Scope` with `cancel()`, `is_cancelled()`, `cancel_after`, `cancel_at`, `deadline()` |
| `Channel` | `open<T>`, `Sender<T>`, `Receiver<T>`, `Closer<T>`, and the outcome enums |
| `Cancellation` | `requested()`, `remaining()` for the current task |
| `Timer` | `after(duration)`, `at(instant)`; `wait()` is selectable and returns `Fired` or `Cancelled` |
| `Tasks` | `all`, `all_ok`, `first_ok` over a list of calls (section 4.2) |
| `WorkerGroup` | `with_workers<T>(workers, capacity, work, body)`, and the handle `WorkerGroup<T>` with `submit`, `try_submit`, and `close_and_drain` |
| `Parallel` | `map<T, U>(items: T[], worker, limits) -> U[]`, `limits(steps, heap_cells)`, and `ItemLimits` (section 12) |
| `AtomicInt64`, `Semaphore`, `Guarded` | Section 8 |
| `Pending` | `Pending<T>` with `wait()`, `cancel()`, `abandon()`, and `close()`; `wait()` is selectable. `start_sleep(span)` (section 6.1) |

[Standard library](StandardLibrary#stdconcurrent) gives each module's contract in one place.

**`WorkerGroup`** is the answer to overload: a service bounds its in-flight work with a group and a queue long before it reaches the run-wide limits of section 10.3. Because tasks need a scope, a group exists only inside `with_workers`:

<!-- example: fragment: one with_workers call without its groups import and its log_line function -->
```neura
groups.with_workers<string>(2, 8, log_line, func(group: groups.WorkerGroup<string>) -> void {
    group.submit("started");
    match (group.try_submit("optional detail")) {
        groups.TrySubmitOutcome.Full => { },  // Shed: the queue is full.
        _ => { },
    }
});
```

- `with_workers<T>(workers: int, capacity: int, work: func(T) -> void, body: func(WorkerGroup<T>) -> void)` starts `workers` tasks that take jobs from a queue of `capacity` jobs and run `work` on each. It runs `body` with the group, then closes the queue, lets the workers finish every queued job, and returns once they have stopped. `T` must be transferable and `work` task-safe with transferable captures, as for any spawn. Fewer than one worker traps with `invalid argument: workers`, and a negative capacity with `invalid argument: capacity`. Capacity 0 is a rendezvous: a job is handed straight to a waiting worker.
- `submit(job)` queues the job and parks while the queue is full. It returns `SubmitOutcome`: `Submitted`, `Closed` once the queue is closed, or `Cancelled` when the submitting task is cancelled while it waits; the job is then not queued.
- `try_submit(job)` never parks. It returns `TrySubmitOutcome`: `Submitted`, `Full`, or `Closed`. A service that must shed load counts `Full`.
- `close_and_drain()` closes the queue and returns once every queued job has been processed and every worker has stopped. Later submissions report `Closed`. `with_workers` calls it when the body returns, so a body calls it only to drain earlier. On one handle a second call returns at once. If the calling task is cancelled while it waits, it returns early, and `with_workers` waits for the workers instead.
- A worker also stops when its scope is cancelled. Queued jobs are then left unprocessed; the job a worker is running finishes first.
- The handle holds channel ends, so it is transferable and a task can be given it to submit jobs.

## 10. Runtime

### 10.1 What stays in the circuit and what crosses the boundary

Neuron graphs keep computing every arithmetic result, comparison, and branch decision, including which `match` arm handles an operation's outcome. Graph profile 1 does not change, and a task body is ordinary compiled blocks.

The scheduler is NVM state, like the heap: task records, the runnable queue, channel buffers and waiter queues, cancellation signals, timers, and pending host requests. A block reaches it through a typed scheduler-operation exit with resolved arguments and a resume block, the same shape as a [state operation](NVR#state-operations). Host I/O still crosses the runtime boundary only as host requests with declared signatures. The scheduler is not a host service: it has no import, needs no capability, and is fully determined by the image, the inputs, the limits, and the host completion trace.

Ordinary runs use [automatic scheduler selection](NVM#the-scheduler). It uses parallel workers only for tasks that compute, and one thread for a program that works on objects in loops or recursion. Use `neura run --scheduler=reference` when output depends on the reproducible FIFO order below. Use `--scheduler=parallel --scheduler-workers 4` to exercise a four-worker pool. Repeated parallel executions may choose different legal orders. The task isolation, scope and channel rules still apply.

### 10.2 The reference scheduler

One scheduler runs one task at a time.

- **Queues.** The runnable queue is FIFO. A newly spawned task and a newly woken task are appended. Every waiter queue (a channel's senders and receivers, a semaphore, a guard, a task's joiners) is FIFO.
- **Scheduling points.** The running task changes only when it parks (a `join` of an unfinished task, a `send` to a full channel, a `receive` from an empty one, a `select` with nothing ready, a wait for a permit or a guard, a timer wait, a scope exit with live tasks, and an overlapping host request), when it finishes, or at a poll that finds its quantum spent. At such a poll the task goes to the back of the runnable queue when another task is runnable, or when a deadline, a timer, or a host request is outstanding, so that the driver can read the clock and deliver completions before the next decision. Otherwise, with nothing else runnable and nothing outstanding, the poll restarts its count and the task continues. A program that arms no deadline or timer and issues no overlapping request therefore schedules exactly as it did before this rule.
- **Polls.** A program that uses tasks (one that contains a `spawn`, a task scope, or a scheduler operation, such as a `select`, a timer or a guard) gets a poll on every `Call`, every `VirtualCall`, every call through a function value, and every loop back edge. A program that never spawns needs them too: its only task may compute while a deadline or a host request is outstanding, and a poll is where its turn ends so that the driver can read the clock and deliver completions (`tests/concurrency/busy-select.nra`). The flag is a property of the whole program: a module compiled alone carries none, and gains them when it is linked into a program that uses tasks. A poll takes no step of its own, but conversion keeps a block whose only work is a polled jump instead of jumping past it, so a program that gains polls can take a few more steps. A poll counts one language operation; when a task has counted its quantum since it was last scheduled, its turn ends as the previous rule says. The quantum is a run setting (`--task-quantum`), default 1,024. A native executable uses the quantum recorded in its policy ([Standalone](Standalone#5-the-container)), and a trace records the quantum of the run it holds (section 11).
- **Why polls count language operations.** Steps and blocks depend on how conversion shaped the graphs. Loop iterations and calls do not. Optimized and unoptimized builds of one program therefore execute the same polls in the same order: a poll is a flag on the call or loop it counts, and no pass removes an executed call or back edge, duplicates one, or moves one across a scheduler operation ([NeuraIR optimization](IrOptimization#tasks-polls-and-scheduler-operations)).
- **Identity.** The root task is task 0. Tasks are numbered in spawn order. Channel and timer identities are numbered in creation order. A dump or trace names the same things in every run of the same trace.
- **Choosing the next task.** The reference scheduler takes the first task of the runnable queue. Any other runnable task would also be a legal choice: the memory model of section 5.4 holds under all of them. The NVM lets a `ScheduleChooser` make the choice, which is how schedule exploration and the reproduction of a saved schedule work (section 14.4).
- **Garbage collection.** The root set gains every task's frames, parked or runnable, every buffered message, every value held by a parked sender, every unjoined result, every pending host request's arguments, and every armed timer ([NVM](NVM#garbage-collection)). Collection remains invisible to the program.

### 10.3 Limits

Existing limits keep their meaning for the run as a whole: steps and heap cells are summed over tasks. `--max-frames` bounds each task's depth. New run-wide limits, each a trap at the operation that would exceed it, checked before any state changes:

| Option | Bounds | Default | Exit status when exceeded |
| --- | --- | --- | --- |
| `--max-tasks` | Live tasks | 65,536 | 137 |
| `--max-queued-messages` | Values buffered in all channels | 1,048,576 | 137 |
| `--max-pending-requests` | Host requests issued and not yet delivered, and started requests not yet released | 4,096 | 137 |
| `--max-held-answer-cells` | Cells of the answers of started requests delivered and not yet released, counted as a take would charge them | `--max-heap-cells` | 137 |
| `--task-quantum` | Polls per turn (section 10.2); a setting, not a limit | 1,024 | |

The defaults are confirmed against the memory a parked task actually costs by the measurement below.

- A parked request counts toward `--max-pending-requests` from the moment it parks its task until its completion is delivered.
- A started request (section 10.4) counts from its start until it is released: its success taken, its error reported by a wait, dropped by the task, or dropped when its task finishes. A delivered request that nobody has taken still counts, and so does a dropped one still in flight.
- The limit traps before the request reaches the provider. A native executable records all four settings and the worker count of section 12 in its policy ([Standalone](Standalone#5-the-container)).

**Frame storage.** In an image that carries a `TRNS` table, every live frame of every task counts toward `--max-heap-cells`: one cell for the frame and one for each of its slots, checked before the frame is pushed and released when it returns. The scheduler charges the records it keeps in the same budget: a task record 20 cells, released when the scope that owns it closes (at once when the task has no handle); an open scope 1 cell; a channel 16 cells and one more for each buffered message; a timer 8; a guard 8; a parallel-map item 8 plus the cells of its argument (section 12); and a started host request 8, from its start until it is released (section 10.4). The charge for a spawn, a channel, a timer, and a guard is checked before anything changes, so exhausting the budget traps at the operation that would exceed it with status 137. `--max-frames` still bounds each task's own depth. Until a started request's answer is taken, the answer is host data outside the heap, not heap cells. That data is bounded by `--max-held-answer-cells`, counted from each answer as its take would charge it (by default the heap limit, so a program confined to a small heap holds no more in untaken answers); an answer that would pass the bound is dropped at delivery, and the task that started it traps with status 137 where it next waits for, selects on, or takes it, and every start traps while that request is unreleased. With the answers still in flight, each within its service's own size limits, that is the host memory a run's untaken answers can hold. Its cells are charged when the take converts it, and a heap-limit trap there belongs to the task that takes it, at that operation. `stdlib-net-quic-loopback` shows it with a started 64 KiB QUIC read answered over loopback: a run that takes the answer peaks at least its 65,537 cells above an otherwise identical run that never does, and with `--max-held-answer-cells` below the answer only the run that takes it traps. Without a run-wide bound, up to `--max-tasks` times `--max-frames` frames could be live, so the existing `--max-heap-cells` limit bounds them. Images without a `TRNS` table count only what they counted before tasks existed, so their limits, traps, and `peak_heap_cells` statistics are those of a program without tasks. Fleet admission counts these cells as part of a member's live heap.

**Measured default.** The fixture `tests/backend/task-chain.nvra` is a chain in which every task opens a scope, spawns one child, and parks at the scope exit until `--max-tasks` ends the run. On Linux x86-64 with a Release build, the peak resident memory of `neura run --max-tasks N` (median of three runs, read from `getrusage` of the child process, including the trap diagnostic that ends the run) was 11.4 MiB at N = 1 and 38.5 MiB at N = 65,536: about 27 MiB more for 65,535 parked tasks, an average of 0.43 KB each and about 0.55 KB each between 16,384 and 65,536 tasks. The defaults are kept.

### 10.4 Host I/O

Host I/O can overlap and be cancelled. In an image with tasks the standard providers declare the services below overlapping, and the driver (`src/nvm/driver.hpp`) starts their requests without blocking, keeps them while other tasks run, and delivers their completions at scheduling points. It starts no thread. In an image without tasks every request completes before the run continues. [NVM](NVM#host-services) has the provider contract.

A provider may declare a service **overlapping**: the calling task parks, other tasks run, and the completion is delivered later.

- A request carries its execution-local sequence number, as now. That number is its ID.
- A live run delivers completions only at scheduling points, in ascending order of request number among those that are ready, appending each woken task to the runnable queue. If no task is runnable and requests are pending, the driver blocks until one completes or the earliest timer or deadline passes.
- Services that are not declared overlapping complete before the scheduler continues, as in a program without tasks. Console writes stay in this class, so output order is the order tasks ran.
- The overlapping set: `neura.net.connect`, `accept`, `read`, and `write`, `neura.console.read` when standard input is a descriptor, and `neura.clock.sleep`. See the runtime service table for additional providers. By default `neura.net.connect` resolves names synchronously. A Linux in-process server with network access uses a bounded pool for both TCP name resolution and `neura.net.resolve` in task images. For example, while one task waits for `SystemResolver.resolve("localhost", 4)`, a sibling can run. The version 1 resolver overlaps without task cancellation.
- **Cancellable requests.** The cancellable form of a service is interface version 2; version 1 keeps its contract and overlaps without being cancellable. The library binds version 2. That split is the history of the first overlapping services: a later service, such as `neura.net.accept` version 3, `neura.net.write` version 4 (which `TcpStream.write` binds since 0.3.1) or `neura.net.unix.seqpacket.receive`, is cancellable from its first version. Its provider answers a cancel request with exactly one of: the completion, if the operation finished first, or error 15 (`Cancelled`), with any partial effect stated in the result (a write that stored some bytes completes with that count). The library maps code 15 to `IoErrorKind.Cancelled`. A cancelled read consumed nothing, a cancelled accept took no connection, and a cancelled connect leaves no socket.
- **Started requests.** A request can also be started (NVR 1.14 `request-start`, [NVR](NVR#started-host-requests-114)): it is the same overlapping request, but its task does not park. Its answer is delivered at a scheduling point like any other and is kept, unconverted, until the task that started it takes it, or a wait reports it as an error; a `select` arm on it is ready once it is delivered, and the first of several arms on one request commits. The task can also drop a request it no longer wants: a pending one is cancelled when its service can be and its answer is dropped on arrival. When the service does not overlap, the request is answered before the task continues. Only the task that started a request can wait for, take, cancel, drop, or select on it. A cancel request reaches it from the task itself, from the cancellation of the task's context (in request order, whatever the task is doing), and from the task finishing first, when the service is cancellable; the provider then answers as for a parked request. When the task finishes, the answers it never took, delivered or still to come, are dropped. A delivered answer that nobody has taken does not keep a run from ending in a deadlock. No answer is ignored: a process exit answering a started `neura.process.exit` ends the run at its delivery as the plain call does, and an answer the import cannot have (another exit, or an error wider than `uint32`) traps as an ill-typed host completion in the owning task at the first wait, select or take that observes it. In source, a starting operation of the library returns a `Std.Concurrent.Pending<T>` (section 6.1); the compiler lowers a library host binding whose result is `Started<T>` to `request-start`, and `Pending` reaches the other operations through private scheduler bindings, so no other source construct starts a request.
- [NVM](NVM#host-services) states for each service whether it overlaps, whether it is cancellable, and what a cancelled operation may have done. The library pages of `Console`, `SystemClock`, `TcpStream`, and `TcpListener` say the same from the caller's side.

### 10.5 Deadlock

If no task is runnable, at least one is parked, no timer is armed, and no host request is pending, no event can ever wake a task. The run ends with `deadlock: all tasks are parked`, the wait chain (`wait chain: task 0 (parked: join of task 1) -> task 1 (parked: receive on channel 1 (0 of 1 queued, 0 senders waiting))`), a task dump (section 14.1), and status 134. If a host request is still pending, the run is waiting, not deadlocked; a dump taken then shows which request each task is waiting on.

## 11. Record and replay

`neura run --record` writes trace file version 3 for an image with tasks, or version 4 when the run starts a host request (section 10.4), and `neura run --replay` replays either. A trace of an image without tasks keeps its earlier version and bytes, and so does the trace of a task image that starts no request, so existing traces keep replaying. [NVM](NVM#traces-of-images-with-tasks) gives the grammar.

[Record and replay](NVM#determinism-limits-and-observability) extend to concurrent runs. The contract: given the same image, inputs, limits, quantum, and trace, a replay reproduces every scheduling decision, exit selection, effect, and the terminal outcome, without invoking any service and therefore without repeating any external write.

Trace file version 3 adds:

- the quantum and the scheduler limits in a `settings` line. A replay uses them in place of its own command-line settings, so replaying with another `--task-quantum` still reproduces the run;
- for each host request, the task that issued it, the tick at which it was issued, and whether it overlapped (and was cancellable);
- for each overlapping request, the tick at which its completion was delivered, and whether a cancel request had reached it before the answer was delivered (the answer is then the completion if the operation finished first, and error 15 otherwise). A request the run ended without delivering is recorded as abandoned;
- clock readings that expired a timer or a scope deadline, with their ticks (the replay hands each reading to the scheduler);
- in the outcome, a deadlock as its own kind;
- (version 4) for each request, whether it was started rather than parked (`started`). A started request's delivery is recorded like any other, and a replay checks that the run starts the same requests and takes a recorded cancel of a started request by its request, whether or not a task is parked on it.

A trace holds every host response, such as file contents and QUIC session tickets, so a recorded trace is as sensitive as the most secret data the run read and should be stored accordingly. A host response is recorded whole, whatever its shape: the peer address and port that `neura.net.accept` version 3 answers are in the trace beside the connection's ID, and a replay hands them back without accepting.

Parallel runs use [Trace v5](NVM#traces-of-images-with-tasks) to record dispatches and shared decisions. Replay uses the trace format to choose the engine.

A version 3 or 4 trace omits schedule choices. Its recording uses the reference scheduler, whose every decision follows from the image, the settings, and the recorded deliveries and clock readings. The schedules that `neura test --schedules` explores are saved in a file of their own (section 14.4).

A replay that reaches a recorded tick with different scheduler state stops with status 1 and names the first difference, as a diverging request does in any replay: a request that differs, a delivery for a request that is not pending, a run that waits at a tick where the trace records nothing, a `Cancel` that the trace does not record or one the run never makes, or a different outcome. A run under `--virtual-time` records and replays the same way: its clock readings are the virtual ones, and the replay needs neither the option nor a clock.

## 12. Multicore: `Parallel.map`

An isolated map can use several cores even with the reference scheduler.

<!-- example: fragment: one parallel.map call without Chunk, Digest, hash_chunk, chunks, limits, or the parallel import -->
```neura
let digests = parallel.map<Chunk, Digest>(chunks, hash_chunk, limits);
```

- **Meaning.** `map<T, U>(items: T[], worker: func(T) -> U, limits: ItemLimits) -> U[]` returns what calling `worker` on each item in index order would return. `T` and `U` are transferable.
- **Isolation, statically.** `worker` must be task-safe, issue no host request and no scheduler operation (it cannot spawn, open a scope, or use a channel, timer, or guard), and perform no identity operation (class hash or class text, whose numbers depend on request order). The compiler checks this from the same effect summaries as section 5.2, and reports a violation at the program's own call of `Parallel.map`: `the worker of a parallel map is not task-safe: ...` or `the worker of a parallel map must compute in isolation: ...`, each with the call chain. A worker written at the call, a function named there or a lambda, is checked alone and reported at that call. A worker that is a function value of unknown origin, such as a parameter, may be any function of its type that the program makes into a value, so all of them are checked, at the program's call that gives that value, with a label naming each one that fails where it is made into a value. The arguments given to an item and its result must be transferable (section 5.1). `neura check --task-safety` marks which task-safe functions could be the worker.
- **Order.** `map` takes and returns arrays. Results are published in input order. If several items trap, the run reports the trap of the lowest index, which is the one the reference executor would have reached, and names it: `(item 2 of a parallel map)`, where the index counts from zero in the array.
- **Limits.** Each item runs under `ItemLimits` (steps and heap cells, both positive, made with `parallel.limits(steps, heap_cells)` and read back from its read-only fields `max_steps` and `max_heap_cells`), the same under any worker count. An item that exceeds one traps as that item, with status 152 for steps and 137 for heap cells. The run's own `--max-steps` bounds every item: an item gets the fewer of its declared steps and the steps the run has left when the item is started (the value the program reads back from `max_steps` stays the declared one), so an item cannot outlast the run. An item that uses up its own declared steps traps as that item, as above; one that uses up the steps it was clamped to ends the run with the run's step-limit trap (status 152, `step limit exceeded: N steps` with the run's N), reported where item traps are, in index order; a map started with no steps left ends the run there. The run's totals add the steps of items in index order, and the run's limit applies to that sum as well. Heap cells are bounded the same way: an item's heap budget is the fewer of its declared `max_heap_cells` and the cells the run has left when the item starts (the run's `--max-heap-cells` less its live cells, counted after a collection so that the count does not depend on when collections ran), an item that uses up the budget it was clamped to ends the run with the run's heap-limit trap (status 137, reported at the join in index order), an item that uses up its own smaller declared cells traps as that item, and a map started with no cells left ends the run there. Items in flight together each get the same remaining count, with no reservation, so the work done before the join notices is bounded by the number of items in flight times what the run had left (steps or cells), not by what the run had left alone.
- **Execution.** Each item runs to its end in its own heap, without a scheduler. A worker may read only `const` globals whose types support copying into that heap. A `Std.Concurrent` handle does not: it is an identity of the run's scheduler state, and a copy's updates would be lost, so a handle as an item is E0602 and a `const` global handle that a worker reads is E0601. The same rule applies to reads in functions the worker calls. The reference executor evaluates items one after another on the scheduler's thread. With `--parallel-workers N`, where N is from 1 to 1,024 and the option applies to `run` and `test`, N threads evaluate items at once. Only wall time and peak process memory may differ; the values, the reported trap, and the statistics do not.

This is the same shape as a [fleet](GpuExecution#10-batched-running), many independent executions advanced together with results in member order, applied inside one run. The measurements below cover isolated items on the reference scheduler. Benchmarks report I/O concurrency (tasks) and CPU speedup (`Parallel.map`) separately; neither figure stands in for the other.

**Measured.** `tests/benchmarks/concurrency.py` runs the four workloads under `tests/benchmarks/concurrency/` and prints the tables below. These figures are from 2026-11-10 on an AMD Ryzen 7 9800X3D with 8 logical CPUs, Linux 7.1 on x86-64, with a Release build of `neura` configured with `NEURA_GPU=OFF`. Each is the median of three runs. Peak memory is the high-water mark of the process's resident memory, sampled from `/proc` every 5 ms while it runs. They describe this machine and this build; the script reproduces them elsewhere.

*Parallel map.* `parallel-primes.nra` maps a CPU-bound function over 64 items. The baseline is the same program calling the function in a plain loop on the root task.

| Configuration | Seconds | Items per second | Peak memory (KiB) |
| --- | ---: | ---: | ---: |
| Plain loop (baseline) | 20.67 | 3.10 | 6,012 |
| `--parallel-workers 1` | 20.31 | 3.15 | 6,120 |
| `--parallel-workers 2` | 10.30 | 6.21 | 6,400 |
| `--parallel-workers 4` | 5.15 | 12.42 | 6,552 |
| `--parallel-workers 8` | 2.72 | 23.56 | 6,804 |

Isolating each item costs nothing measurable with one worker, and eight workers are 7.6 times as fast as the loop. Every configuration prints the same answer.

*Channels.* `channel-pipeline.nra` moves 200,000 messages from a producer through four worker tasks to a collector over two channels of capacity 64. The baseline does the same arithmetic in a plain loop.

| Configuration | Seconds | Messages per second | Peak memory (KiB) |
| --- | ---: | ---: | ---: |
| Plain loop (baseline) | 4.84 | 41,327 | 5,512 |
| Producer, four workers, collector | 5.50 | 36,350 | 5,500 |

The two channel operations and the scheduling of a message add about 3.3 microseconds to it.

*Tail latency.* `request-latency.nra` starts 2,000 request tasks at once on one scheduler. Each makes a round trip over channels to the task that owns a table and then computes briefly. The latency of a request is the time from its `spawn` event to its `finish` event, read from `--trace-events --trace-wall-time`, so it includes the cost of writing the events. There is no baseline: the figure is what a burst of that size waits on a single scheduler.

| Median | 99th percentile | 99.9th percentile | Longest | Requests per second (untraced) | Peak memory (KiB) |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 1,319 ms | 2,631 ms | 2,703 ms | 2,710 ms | 767 | 15,160 |

*Cancellation latency.* `cancellation-latency.nra` starts 1,000 tasks under one scope, waits until each has reported that it started, and cancels the scope. The latency is the time from the `cancel` event to the last task's `finish` event. Parked tasks wait in a channel receive; running tasks loop and ask `Cancellation.requested()` between steps.

| Tasks | Median | Longest of three | Peak memory (KiB) |
| --- | ---: | ---: | ---: |
| 1,000 parked | 1.15 ms | 1.17 ms | 6,732 |
| 1,000 running | 0.40 ms | 0.42 ms | 6,248 |

## 13. Compiler stages and the artifact

| Stage | Change | Hands on |
| --- | --- | --- |
| C import | None. A program with C imports cannot spawn or use any other scheduler operation (section 16). | |
| Lexer | None. `scope`, `spawn`, and `select` stay identifiers. | |
| Parser | The three contextual forms of section 4.4, with spans for the keyword, the operand, and each `select` arm. No typing or name resolution. | Syntax nodes for scope, spawn, and select |
| NeuraIR | Resolves `Task<T>` and `Scope`; checks scope-bound values during lowering and transferable types and task-safe calls over the specialized, linked program, including prebuilt `.nir` modules; checks `synchronized` and records monitors, and in a program that spawns gives each synchronized method its guard (section 8.1); represents scope entry and exit (`task_scope`), spawn (`spawn`), each other scheduler operation (`scheduler_call`: join, cancellation, channels, timers, guards, select, parallel items), and polls (a flag on a call or loop) as explicit operations. Written as NeuraIR 1.9 or later ([NeuraIR format](NirFormat#revision-19-tasks)); a program that also carries symbol attributes, such as the tags of the standard library or a monitor's `synchronized` attribute, is written as 1.10. | No operation after this point needs a source-level rule. Every spawn starts a function value of no arguments whose captures are transferable. |
| IR optimization | A task scope is a statement region; no pass removes a `spawn`, a scope, a scheduler call, an executed call, or a loop back edge, or moves one across another. The passes rewrite only operations that cannot be any of these ([NeuraIR optimization](IrOptimization#tasks-polls-and-scheduler-operations)). | The same sequence of scheduler operations and polls as the unoptimized program |
| IRtoNeuronConversion | Task bodies become ordinary blocks. Each scheduler operation becomes a typed exit; `return`, `break`, and `continue` first leave the scopes they cross. A poll rides on the exit that takes the back edge or makes the call, so it adds no block. Marks the layouts of transferable classes, payload enums, and tuples in the required `TRNS` table. | Exits whose arguments and results are typed like state operations |
| Output | A new NVR minor version with the scheduler-operation exit and a required table marking transferable layouts. | An image a compatible runtime executes without source |

**Artifact.** [NVR](NVR#scheduler-operations-15) 1.5 carries the scheduler exit with its 26 operations (31, and a fifth select arm kind, from 1.14: started host requests, section 10.4), the poll bit on continue and call exits, and the required `TRNS` table. The writer emits the lowest version required, so an image of a program without tasks keeps its earlier version and bytes. A program is a task image when any function it links, used or not, holds a spawn, a scope or a scheduler operation: importing `Std.Concurrent.Timer`, `Std.Concurrent.Pending`, or a module that uses one (such as `Std.Net.Quic.QuicPending`) makes a program a task image even if it never starts a timer or a request, with the `TRNS` table, polls and task statistics that brings. This is why each starting operation lives in a module of its own (section 6.1). The loader validates the shape of each operation, the sorted and closed `TRNS` marks, and rejects a task image that contains `neura.ffi.*` imports, `CALB`, or `NATV`. The compiler emits all of it from source and from `.nir` 1.9 and later (`task_scope`, `spawn`, `scheduler_call`, and polls; the started-request operations and the request arm from `.nir` 1.20), and performs the scope-bound, transferability, and task-safety source checks of sections 4 and 5. The reference execution of section 10.2 checks the layout of every object a spawn or a send transfers against `TRNS`, enforces the limits of section 10.3, and exposes task snapshots (`Execution::dump_tasks()`), events, and per-spawn-site profiles. `nvm::record` and `nvm::replay` accept task images and use trace file version 3, or 4 for a run that starts a host request (section 11). A native executable records the task settings in its policy: container version 2 carries the task limit, the quantum, the queued-message and pending-request limits, and the parallel worker count, which `neura build --native` sets with the options of section 14.3 and `neura inspect` prints. `NEURA_RUN_OPTIONS` can lower the limits and the worker count and cannot change the quantum, because the quantum changes the interleaving and so the output order ([Standalone](Standalone#64-neura_run_options)).

**Inspection.** `disassemble` prints scheduler operations as it prints state operations, with no source map needed, and `assemble` reads them back to the same bytes. `decompile` labels each scheduler operation and poll `[decoded]`, because it is read from the exit record and not inferred, and pairs scope entries and exits when every path agrees on the open scopes; where it cannot pair them it shows the operations and says so ([Decompiler](Decompiler#tasks-and-scheduler-operations)). A recovered image that has tasks can be compared with its original by replaying the original's version 3 trace, which is an observed match under that trace, not a proof; the decompiler's own behavior tests do not include a task image yet.

## 14. Tooling

### 14.1 Task dump

A task dump is a read-only snapshot taken at a scheduling point. It never changes the run and is not part of a trace.

```text
task 0  root  parked: join of task 1
    Task.Task<int32>.join at std/concurrent/task.nra:17:40
    Main.main at dead.nra:18:32
    start Main.main at dead.nra:13:5
  task 1  spawned at dead.nra:16:27  parked: receive on channel 1 (0 of 1 queued, 0 senders waiting)
      Channel.Receiver<int32>.receive at std/concurrent/channel.nra:84:53
      wait_forever at dead.nra:6:19
      $closure662.$invoke at dead.nra:16:33
```

This is the dump of a run that ended in a deadlock. Each child is indented below its parent, and a task's frames follow its line, innermost first. A spawned task's innermost caller is the generated `$invoke` method of the function value that `spawn` created. A frame is shown where it resumes, except the innermost frame of a task parked in a `select`, which is shown at the `select`'s own line, not at the line of the arm whose result it binds when it resumes; without a source map, at the block of the `select`.

It shows the parent and child tree, each task's spawn site and stack, its wait reason, queue depths and waiter counts for the channel it waits on, pending host requests, and, for a task whose context is cancelled, a `cancellation:` line with the tick of the request. The wait reasons are `running`, `runnable`, `parked: join of task N`, `parked: scope exit, waiting for N tasks`, `parked: send on channel N (...)`, `parked: receive on channel N (...)`, `parked: timer N`, `parked: select of ...`, `parked: host request N`, and `finished`. Without a source map it shows function and block numbers.

| Trigger | Output |
| --- | --- |
| Deadlock (section 10.5) | Always, to standard error, before the run ends |
| A trap | The trapping task and its spawn chain always, in the trap diagnostic; the full dump before it with `--task-dump` |
| `SIGQUIT` to `neura run` | To standard error; the run continues |
| `nvm::Execution::dump_tasks()` | For embedders |

`--task-dump=json` selects a JSON form with the same content for collectors: an object with a `tasks` array whose members have `id`, `parent`, `spawned_at`, `state`, and `stack`.

### 14.2 Profiling and trace events

- `neura run --profile` adds, per spawn site (and for the root task), the number of tasks started there, the steps they executed, and the scheduling decisions that passed while they were runnable and waiting for a turn, parked on a channel or timer, and parked on a host request. This answers whether a slow request was computing, waiting on I/O, or waiting for a turn.
- `neura run --trace-events <file>` writes one JSON object per line: `spawn`, `start`, `park`, `wake`, and `finish` of tasks; channel `send`, `receive`, and `close`; `host-request` and `host-completion`; `cancel`; `deadline`. Every event carries its `tick` and `task`, and the others add the child, channel, scope, timer, or request it concerns, a park's reason, and a spawn's site. Wall-clock times are added only with `--trace-wall-time`, because they differ between runs.
- `--stats` adds peak live tasks, peak queued messages, and peak pending requests.

A native executable takes `--task-dump`, `--trace-events`, `--trace-wall-time`, `--stats`, and `--profile` through `NEURA_RUN_OPTIONS`, and answers `SIGQUIT` with a task dump as `neura run` does.

### 14.3 Command line

| Command | Options |
| --- | --- |
| `run`, `test` | `--max-tasks N`, `--task-quantum N`, `--max-queued-messages N`, `--max-pending-requests N` (section 10.3); `--parallel-workers N`, from 1 to 1,024 (section 12); `--task-dump[=text\|json]` (section 14.1); `--virtual-time` (section 14.4) |
| `run` | `--trace-events <file>` and `--trace-wall-time` (section 14.2); `--record` and `--replay` (section 11) |
| `test` | `--schedules N`, `--schedule-seed S`, `--save-schedule <file>`, and `--schedule <file>` (section 14.4) |
| `check` | `--task-safety` (section 5.2) |
| `build --native` | `--max-tasks`, `--task-quantum`, `--max-queued-messages`, `--max-pending-requests`, and `--parallel-workers`, recorded in the executable's policy |

Each option is rejected on the other commands: `--task-dump applies only to run and test`, `--trace-events applies only to run`, `--schedules applies only to test`, `--task-safety applies only to check`, and, for a task setting on `build` without `--native`, `--task-quantum applies only with --native`. A [native executable](Standalone) takes its task settings from its policy. Its options variable accepts only settings that restrict or observe a run: it can lower the three limits and the worker count and select a task dump or trace events, and it refuses `--task-quantum` and `--virtual-time`.

### 14.4 Testing concurrent code

Each of the three tools rests on one mechanism of the NVM: a `TaskClock` supplies the time that timers, deadlines, and the clock services read, and a `ScheduleChooser` picks which runnable task goes next at each scheduling decision. The reference scheduler is the chooser that always takes the first task, and the host's steady clock is the default `TaskClock`.

**Virtual time.** `--virtual-time` on `run` and `test` replaces the clock with a virtual one.

- The clock starts at zero and stands still while any task can run. When every task is parked it jumps to the earliest timer, deadline, or sleep. A two-hour timeout test takes no real time and is exact.
- The monotonic clock reads the virtual clock. The wall clock reads that many nanoseconds after 2000-01-01T00:00:00Z. A sleep in a program without tasks moves the clock by its length and returns at once.
- Under `neura test`, each test has its own clock, which starts at zero.
- The option changes what the clock reads, not who may read it: under `--deny-clock` the clock services still fail with `CapabilityDenied`.
- A virtual-time run records and replays like any other; the trace holds the virtual readings. `--virtual-time` is rejected with `--replay` (`--virtual-time cannot be combined with --replay: a replay takes its clock from the trace`) and with `--each` (`--each cannot be combined with --virtual-time`).
- Real sockets and standard input are still real. When every task is parked and a timer or deadline is armed, the clock jumps to it without waiting for I/O that is not ready yet, so under virtual time a timeout wins over a peer that has not answered. A test that needs both a timeout and a real peer runs without the option.
- A native executable refuses the option in `NEURA_RUN_OPTIONS`, which admits only settings that restrict or observe a run; virtual time changes what the program reads from the clock.

**Schedule exploration.** `neura test --schedules N` runs each test under up to `N` legal schedules.

- Schedule 1 is the reference scheduler's. Schedule `k` for `k` from 2 to `N` picks uniformly among the runnable tasks at every scheduling decision, from a fixed generator seeded with `S + k - 1`, where `S` is `--schedule-seed` (default 0). The same seed gives the same schedules on every machine and in every run.
- A test stops at its first failing schedule. A test in which no decision ever offered more than one runnable task has a single schedule and is reported as `[1 schedule]`.
- Every schedule obeys section 5.4, so a failure is a real bug in the program, not an artifact. Exploration is bounded and makes no claim about schedules it did not run; the report states how many ran.
- **Exploration varies which runnable task goes next and nothing else.** It does not vary where the completions of overlapping host requests are delivered: those arrive when the host makes them ready. A test whose host requests are deterministic is therefore explored and reproduced exactly; a test that uses timers or deadlines gets that by running under `--virtual-time`.
- **With `--schedules` above 1, or with `--virtual-time`, tests run one at a time on the CPU.** They are not advanced together as a fleet, and no graph device is used.

The report adds the count to each line and one line of totals, in this form:

```text
PASS OrderTests.test_sum_is_order_free [8 schedules]
FAIL OrderTests.test_assumes_spawn_order [schedule 2 of 8, seed 1]: expected <1>, got <2> at order-tests.nra:39:9
PASS OrderTests.test_without_tasks [1 schedule]
explored 11 schedule(s) of 3 test(s), seed 0
3 test(s), 2 passed, 1 failed
```

The `seed` in a `FAIL` line is the seed of the failing schedule, `S + k - 1`. The `explored` line gives the schedules that ran over all tests and the `--schedule-seed` of the command. Which schedule of a test fails first, and so the total, follow from the seed.

**Reproduction.** `--save-schedule <file>` writes the first failing schedule of the run (with `--schedules 1`, the default, that can only be the reference schedule, which has no choices), and prints `neura: note: the failing schedule of <test> was written to <file>` to standard error. `neura test --schedule <file>` runs that one test under exactly that schedule, with the file's quantum and clock, and reports it as `FAIL <test> [saved schedule]: ...` or `PASS <test> [saved schedule]`.

**A saved schedule is a small text file of its own, not a host trace.** A test is not a runnable program, so `run` has nothing to replay it against. `neura run --replay` does not accept the file. Its form, with one example choice:

```text
neura-schedule 1
test OrderTests.test_assumes_spawn_order
seed 1
quantum 1024
virtual-time off
choose 3 1
```

The `test`, `seed`, `quantum`, and `virtual-time on|off` lines follow the version line in that order. Each `choose <tick> <position>` line records one decision that differed from the reference scheduler's: at decision `tick`, the task at `position` of the runnable queue ran in place of the first. Positions count from zero, so a recorded position is never zero, and the lines are in ascending order of tick. A schedule of the reference scheduler has no `choose` line.

- The file must name a test of the listed files: otherwise the command fails with `<file>: the schedule is for test <name>, which these files do not define`.
- A file that is not in this form is refused before any test runs, with its line number and the reason, such as `bad.schedule:1: unsupported schedule version; expected 1`.
- When a recorded position does not exist in the run, the schedule belongs to another program, and the test fails with `the schedule does not fit this program: at decision <tick> fewer tasks could run than its choice needs`.
- `--schedule` cannot be combined with `--schedules`, `--schedule-seed`, or `--save-schedule`.
- The test runs under virtual time when the file says `virtual-time on` or the command gives `--virtual-time`.


## 15. Verification

Each row names its boundary, the CTest entry that establishes it, and the kind of evidence, as [Contributing](https://github.com/libneura/neura/blob/main/CONTRIBUTING.md#verify-behavior) asks. Run them with `ctest --test-dir build -R 'concurrency|stdlib-concurrent'`, which also matches `ir-optimization-concurrency` and `backend-concurrency`.

| Boundary | Check | Test | Kind |
| --- | --- | --- | --- |
| Parser | Each form accepted; each row of section 4.4 rejected at its span; programs using `scope`, `spawn`, and `select` as names unchanged | `concurrency-frontend` | Conformance |
| NeuraIR | Scope-bound, transfer, and effect checks, including through virtual calls and function values; the call chain in the diagnostic; `check` and `build` report the same diagnostic. Prebuilt `.nir` modules are checked as part of the linked program | `concurrency-frontend` | Conformance |
| IR optimization | The NeuraIR reference evaluator, extended with its own scheduler, runs the fixtures it models before and after optimization under several quanta and task limits; results, traps, host effects, and the schedule, tick for tick, must agree. It models the scope operations: scopes, `spawn`, `join`, and `is_finished`. The structure check shows that every scheduler operation and poll the evaluator can reach survives, and that removing the polls changes the schedule | `ir-optimization-concurrency` | Differential |
| Conversion and NVM | The scope fixtures built from source (optimized, unoptimized, and through a `.nir` file) and run on the NVM must match the reference evaluator on host requests, exit status or trap class, and schedule; a second run from clean state repeats everything; fleet members give each its serial result; hand-assembled task images exercise each operation, and a handle used after its scope closed is an invalid task operation | `backend-concurrency` | Differential, determinism |
| Build routes | Every fixture under `tests/concurrency/programs`, the ones that use channels, `select`, cancellation, timers, `Tasks`, and `WorkerGroup` included, is built optimized, unoptimized, and through a `.nir` file. The two routes give the same bytes, and the optimized and unoptimized images give the same output and status under six quanta, run after run. The evaluator does not model these operations, so this comparison is between two builds on the NVM, not against an independent model | `concurrency-programs` | Differential (optimized against unoptimized), determinism |
| Format | Hand-assembled 1.5 images; scheduler operations in an image that declares an earlier version, an unclosed transferable marking, and a concurrent image with `NATV` are rejected | `backend-format`, `backend-concurrency` | Structural |
| Channels, cancellation, and guards | Rendezvous, full buffers, close with parked senders, cancellation of parked operations, nested shutdown, the task, queue, and heap limits, collection with parked tasks, a deadline that stops a task that never parks | `backend-concurrency`, `concurrency-programs` | Runtime |
| Host I/O | Completions delivered in provider order while other tasks run, a busy task that does not starve a ready completion, the pending-request limit, cancellation racing completion in both orders, and the scoped helpers closing exactly once; an echo service, cancelled reads, accepts, and sleeps, and overlapping sleeps on the loopback interface and the real clock | `backend-concurrency`, `concurrency-io` | Runtime, end to end |
| Replay | Recorded runs replay with every capability denied; a perturbed trace reports the first difference; a deadlock, a limit trap, and a process exit delivered by a completion replay as outcomes | `backend-concurrency`, `concurrency-io` | Replay |
| Library | `Tasks` and `WorkerGroup`: results in call order, the first failure or success by completion order, cancellation of the remaining calls, shedding, draining, and their traps | `stdlib-concurrent` | End to end |
| Test modes | Virtual time under `run` and `test`; exploration from a seed, repeated; a saved schedule and its reproduction; malformed and foreign schedules; the service fixture `tests/concurrency/schedules/service-tests.nra` | `concurrency-schedules` | End to end |
| Native executables | Recorded task settings, the options variable lowering them, and the observing options | `native-build`, `native-container` | End to end, structural |
| Decompiler | Scheduler operations and polls in images without `SMAP` and `NAME` | `decompiler-*` | Structural, observed |
| `Parallel.map` | One worker against several: values, the trapping item, item limits, and every statistic | `concurrency-parallel` | Differential |
| Monitors | A monitor shared by tasks gives the exact total under six quanta and under explored schedules; re-entry through the receiver; cancellation while tasks wait for the guard; a deadlock between two monitors; a trap inside a synchronized method; record and replay; a monitor and a `.Pure` function exported by a prebuilt `.nir` module; the rejected spawns with their reasons; a program without tasks takes the same steps with and without the tag | `concurrency-monitors`, `ui-concurrency`, `ui-tags` | Runtime, differential (optimized against unoptimized), replay, conformance |

These establish observed agreement on the fixtures and quanta they run. They are not proofs of equivalence, and the evaluator shares the language rules as written with the compiler. The independent model covers scopes, `spawn`, `join`, and `is_finished` only: for channels, `select`, cancellation, timers, guards, and the library helpers, the evidence that optimization preserves behavior is the comparison of optimized and unoptimized builds on the same NVM, which cannot show an error the two builds share.

## 16. Limits

- **Native code.** A program that uses a scheduler operation (a scope, a spawn, a channel, a timer, a guard, a select, or a parallel map) cannot use `Std.DynamicForeign` or `import c(...)`. The compiler rejects the combination (section 4.4).
- **Cores.** The reference scheduler runs ordinary tasks on one thread and can use other threads for `Parallel.map` (section 12). Parallel task execution is experimental.
- **Collections.** There are no concurrent collections. Build one on `Guarded<T>` or as an owner task.
- **Monitors.** A monitor's fields have transferable types, so a monitor keeps a collection in a `Guarded<T>` field. Re-entry is recognized only for calls on the method's own receiver; any other path back into a held monitor traps. A synchronized method that waits holds the guard, and the wait for a guard is not cancellable (section 8.1). Other shared mutable objects are not allowed: the general ownership and aliasing rules stay open under Lifecycle in [Status](Status#open-language-decisions).
- **Transfer.** A class instance is transferable only if it is a `Std.Concurrent` handle, an `.Immutable` class, or a monitor (section 5.1). `Error` and `Result<T>` are not transferable; `PortableError` is the transferable copy of an error.
- **Initialization.** `scope` is a function-body statement. In a top-level statement or an initializer it is an error, because globals are still being initialized (section 4.1).
- **Task safety.** The union rule for virtual calls and function values (section 5.2) can reject a call because of an implementation that never runs. `check --task-safety` reports the verdict for every function. Counting every closure of the linked program rejected a `BufferedReader` or `Utf8Reader` read in any program that linked `Std.Io.Console`, because the console's input source has the same function type; the rule counts only closures that code which can run creates, which leaves that case to programs that call `Console.input()`.
- **File I/O.** File services complete before the scheduler continues; they do not overlap other work (section 10.4), so a long synchronous file call holds every task.
- **Exploration.** Schedule exploration varies which runnable task goes next. It does not vary where the completions of overlapping host requests are delivered (section 14.4).
- **Platforms.** Tasks are tested on Linux. Windows is unverified.
