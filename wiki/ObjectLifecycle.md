<!-- Generated from docs/lang/ObjectLifecycle.md by scripts/generate-wiki.py. Edit that file, not this one. -->
# Object lifecycle

[Wiki home](https://github.com/libneura/neura/wiki) · [Language overview](https://github.com/libneura/neura/wiki/Overview) · [Feature status and open decisions](https://github.com/libneura/neura/wiki/Status)

This page specifies constructors and explicit destruction for the class model illustrated by [polymorphism.nra](https://github.com/libneura/neura/blob/main/examples/types/polymorphism.nra). The compiler lowers `new`, `init`, `super.init`, `deinit`, and `destroy` to NeuraIR operations, and the Neura Virtual Machine executes them. Ownership, alias safety, definite initialization of fields other than [`last` fields](#last-fields), and cleanup on failure are not specified; each limit is stated where it applies and listed in [Status](Status#open-language-decisions).

## Construction

A class may declare an `init` function. `new` first ensures the class's
[static initialization](Types#static-initialization). It then allocates
an instance and passes its arguments to `init`. The function returns
`void` and is called through construction. The resulting expression has
the constructed class type.

<!-- example: check -->
```neura
let Message = class (
    export last text: string;

    export let init = func(initial_text: string) {
        text = initial_text;
    };
);

let message = new Message("Hello");
```

Field initializers run before the body of their declaring class's `init`; in a class with a [header](#class-headers) they run after its constructor has stored the components. A field of optional type without an initializer starts absent. Any other field without an initializer starts uninitialized, and the compiler checks that construction gives it a value ([Definite initialization](#definite-initialization)). A class without a declared `init` has an implicit zero-argument constructor when its base can be initialized with no arguments; otherwise `new` is rejected with `class 'C' needs a constructor to initialize its base`.

For a derived class, `super.init(...)` must be the first statement of each declared constructor. It initializes the direct base before derived field initializers and the rest of the derived constructor execute. A class without a declared constructor implicitly invokes the base's zero-argument constructor. `new Derived(...)` selects from the constructors declared by `Derived`, and `super.init(...)` selects from the direct base. A derived class uses its direct base's constructor as `new` does, so a class outside the base needs that constructor exported ([E0507](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0507.md)), whether it calls `super.init(...)` or has no constructor. Both use [function overload resolution](CoreLanguage#function-overloads). A trap during construction ends the run, as every trap does: nothing unwinds, so no `deinit`, `defer` or `using` close runs for the object or anything else, and no code observes the partly constructed object.

### Definite initialization

Every path that completes an `init` assigns every field of its class that has no initializer and whose type is not optional: a [`last` field](#last-fields) exactly once, a `let` field at least once, value types included ([E0446](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0446.md)). A `return` before the assignment is such a path; a trap ends its path. A class with such a field and no `init` is E0446 at the field, so `let count: int;` that code sets after `new` is an error. A field with only a getter whose storage no body of the class names needs no value. A field that may stay empty is declared `T?` and starts absent. Checked source therefore cannot read a field before its store, and reflection builds no object with an unwritten field. The run-time trap `read of an uninitialized field` stays in NVM for an artifact that skips the check: a forged `.nir` or image whose constructor returns before a store traps when the field is read.

Until every such field is assigned, `instance` is partly constructed: the constructor may assign a field and read one already assigned on every path to that point. Calling a method of the class, taking a method as a value, passing, storing or returning `instance`, and creating a closure that captures `instance`, a field or a method wait until then ([E0593](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0593.md)). A class whose fields all have values from their declarations has no partial state. The arguments of `super.init(...)` are evaluated before the base exists, so they use only the constructor's parameters, globals and statics. Field initializers run in declaration order before the body of `init`: an initializer, and the body of a closure it creates, reads only earlier fields that have a value by then, and uses neither `instance` nor a method. Outside a closure, `instance.f` there is the read `f`: it may name an earlier field that has a value, a field of a base included, and nothing else. A closure created by a field initializer may read the fields declared before it, while one created in `init` while `instance` is partly constructed may not capture a field at all: in an initializer the fields that have values when the closure is created are known from the declaration order, and in `init` they are a fact of each path that the check does not carry into closures.

A subclass's constructor calls its base's constructor first and assigns its own fields after it returns. So the constructor of a class that can be subclassed, one that is not `const`, never lets code that a subclass can supply run on `instance` ([E0594](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0594.md)): it may call a `const` method, a private one or a static one, which no subclass replaces, and pass `instance` to a function only when the callee is init-safe. A callee is init-safe when its body is known and it calls no overridable method on what may be `instance`, counting a property with a `virtual` accessor as a method, and does not store `instance`, return it, capture it in a closure, start a task with it, or give it to a function value, a host binding or a callee that is not init-safe. The field initializers are not part of this check in any class, a class with a header included: they run no method and do not use `instance` (E0593), and a closure they store that reads earlier fields runs no code a subclass supplies. The check reads callee bodies, so a change in a callee can make a constructor that calls it an error; the error shows the chain of calls. A callee in an imported `.nir` artifact has no body to read and is not init-safe.

<!-- example: check -->
```neura
let Counter = class (
    export let count: int;
    export let label: string? = nil;

    export let init = func(start: int) {
        count = start;
    };
);
```

### Class headers

A class written with a [header](Types#class-headers), `class (x: int, y: int)`, has one constructor, which stores each parameter in the field of the same component, in order; then the field initializers of the body run, in the order they are declared, so they may read the components. Each initializer reads the components and the body fields declared before it; reading a later body field, using `instance` or calling a method is E0593, as in any class. The body of a closure that an initializer creates follows the same rule, whether the closure is called at once or stored in a field, since a later initializer may call it while the instance is partly built. A header cannot name a base (E0202), but a class written out in full may extend a header class: its field initializers run after `super.init(...)` returns, when the base is built, so they may read the base's components. A `last` component is assigned by the constructor and a [reference](Types#primitive-references) component is bound as by a written assignment, before the initializers run, so an initializer may read it; a reference field of the body that `init` binds is still unbound in an initializer (E0513). Since a class with an explicit `init` runs its field initializers first, a header class whose field initializers read its components is the class whose `init` stores the components and then gives each of those fields its value.

<!-- example: run -->
```neura
import Std.Io.Console as console;
import Std.Program as program;

let Point = class (export x: int, export y: int);

let Main = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let point = new Point(3, 4);
        console.print_line((point.x + point.y).to_string());
        return program.ExitCode.Ok;
    };
);
```

```text
7
```

The constructor shorthand `init = func(x, y: int) => set;`, which stored each parameter in the instance field of the same name, is retired ([E0296](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0296.md)). `neura check --fix` writes the header in its place, or, where a header would change the class, the explicit constructor with one assignment per parameter, which calls `super.init()` first in a derived class.

### `last` fields

A field declared `last` is assigned once. `last name: T = value;` is assigned by its initializer, and no constructor or method can assign it again (`E0401`). `last name: T;` has no initializer, and every `init` of its class assigns it exactly once, as `name = value;` or `instance.name = value;`, under the [deferred assignment](CoreLanguage#deferred-assignment) rules:

- Each path through each `init` overload that returns, by `return` or by reaching the end, assigns the field (`E0446`). A class with such a field must declare an `init` (`E0446`).
- `init` reads the field, or creates a closure that uses it, only where every path has assigned it (`E0441`, `E0443`). A second assignment, or one inside a loop, is an error (`E0440`, `E0442`).
- Nothing else assigns it: not a method, a closure, another class, a derived class's `init`, or `other.name` for another instance (`E0445`). Any code can read it.

<!-- example: check -->
```neura
let Account = class (
    export last owner: string;
    export last limit: int;
    export last currency: string = "EUR";

    export let init = func(owner: string) {
        instance.owner = owner;
        limit = 100;
    } or func(owner: string, premium: bool) {
        instance.owner = owner;
        if (premium) {
            limit = 1000;
        } else {
            limit = 10;
        }
    };
);
```

The analysis checks the body of `init` only. A method that `init` calls before assigning a field, or a base class constructor that calls an overriding method, can still read the field before its store; that read traps at run time as for any field without an initializer.

### Target-typed new

Where the type of a value is already known, `new` can leave the class out:

```text
new-expression := "new" type "(" arguments ")"
                | "new" "(" arguments ")"
                | "new"
```

After `new`, an opening parenthesis always begins the constructor arguments, and `new` followed by anything that cannot begin a type, such as `;`, `,`, `)`, `]`, or `}`, is the form without arguments. A class in parentheses, `new (T)(x)`, is therefore [E0435](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0435.md); write `new T(x)`. `let a: T = new;` is the same as `let a: T = new T();`, and `let a: T = new(x, y);` is the same as `let a: T = new T(x, y);`: the constructor is selected, checked for access, and run exactly as for the written class, and errors in its arguments are the errors of `new T(...)`.

The class to construct is the expected type of the `new`, which comes from:

- the annotation of the binding or field it initializes, including a name of a [multiple declaration](CoreLanguage#multiple-declarations) and an element of a [typed destructuring declaration](Types#typed-destructuring);
- the declared type of the variable, field, or element that an assignment stores to;
- the declared result type of the function, for the value of a `return`;
- the parameter, for a call argument, once the callee is known. Among overloads, a target-typed `new` fits every alternative whose parameter is a class it can construct, as a contextual argument, and an ambiguity is the usual [overload error](CoreLanguage#function-overloads);
- the element type of a collection literal whose type is expected, and the arms of a conditional expression whose type is expected.

Where the expected type, or the type written after `new`, is a list, `new` constructs a list, not an object: its one argument is the initializer, a list literal or a range, as in `new([1, 2, 3])`, `new(0 .. count)` and `new int[list]([1, 2, 3])`, and `new` alone is an empty list ([Arrays and lists](Collections#construction-and-length)). Among overloads, a `new(...)` of that form fits an alternative whose parameter is a list that its literal fits, and also a class it can construct, so write the type, `new int[list](...)`, where both fit.

A generic class takes its type arguments from the expected type, so `let box: Box<string> = new("text");` constructs `Box<string>`. The expected type must be a concrete class. With no expected type, or with an interface, the umbrella type `class`, a singleton, a type parameter, or a type that is not a class, the `new` is [E0420](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0420.md). An abstract class is rejected as for `new T()`. The class is held to what its written name is held to: its name could be written in the place of the `new` ([E0525](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0525.md) for a class that is not exported to that place, or that belongs to a standard library module only the library imports), and its [tags](Tags#internal) apply ([E0911](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0911.md)).

<!-- example: check -->
```neura
let Point = class (
    export let x: int = 0;
    export let y: int = 0;
    export let init = func() {
    } or func(x0: int, y0: int) {
        x = x0;
        y = y0;
    };
);

let Box = class<T> (
    export let item: T;
    export let init = func(value: T) {
        item = value;
    };
);

const distance = func(from: Point, to: Point) -> int => (to.x - from.x) + (to.y - from.y);

let origin: Point = new;
let corner: Point = new(3, 4);
let label: Box<string> = new("corner");
let far = distance(new, new(10, 10));
const make = func() -> Point {
    return new(1, 1);
};
```

[Anonymous classes](Types#anonymous-classes) describe which field initializers `new` runs for a class written in a type position.

## Destruction

A class may declare a zero-argument `deinit` function returning `void`. The `destroy object;` statement ends the object's lifetime and invokes cleanup from the most-derived class toward its bases, regardless of the static type of the reference. Each class's `deinit` runs at most once; base cleanup is automatic and must not be called explicitly. A class without `deinit` has no cleanup body of its own. Cleanup should release resources owned by that class, not resources it merely borrows.

A [record](Types#records) cannot be destroyed ([E0514](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0514.md)): a [copy](Types#copy-construction) shares its source's children, so the collector owns every record. Destruction invalidates the object for every alias. The VM traps with `invalid reference handle` if an operation subsequently dereferences the invalid handle. The example uses `destroy` only after the last use of its object. The compiler performs no ownership or alias check, and nothing in the language specifies cleanup on errors, destructor visibility, the behavior of failing cleanup, or calls to overridable methods during cleanup.

The VM automatically reclaims unreachable heap storage, including cyclic object graphs. Reclamation can occur at allocation and list growth. It does not run `deinit`, and leaving a source scope does not schedule cleanup. Use explicit `destroy` for cleanup with program-visible effects. [Garbage collection in NVM](NVM#garbage-collection) describes which references retain an object and how reclamation interacts with runtime limits.

## Singleton lifecycle

A [singleton](Types#singletons) runs its field initializers and optional
zero-argument `init` at its declaration's place in program initialization.
Its construction also initializes the singleton type's own statics and any
base dependencies. Ordinary static fields of an enclosing class still wait
for an active use of that class.
The instance remains reachable for the life of the program. Singletons
cannot declare `deinit`. Attempting to destroy a reference known to be a
singleton is a compile-time error. When its type has been erased to
`class` or to an interface, an attempted destruction traps before
invalidating the reference.

## Generic and polymorphic values

A generic class can define `init` and `deinit` like any other class. A type parameter does not grant permission to construct or destroy a value of that type; the language has no constructor bounds, no ownership transfer, and no rule for cleanup of generic fields. Destroying through a base-typed reference runs the actual derived object's cleanup. Generic type arguments do not change dispatch of overridden methods.
