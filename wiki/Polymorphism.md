<!-- Generated from docs/lang/Polymorphism.md by scripts/generate-wiki.py. Edit that file, not this one. -->
# Polymorphism

[Wiki home](https://github.com/libneura/neura/wiki) · [Language overview](https://github.com/libneura/neura/wiki/Overview) · [Feature status and open decisions](https://github.com/libneura/neura/wiki/Status)

Polymorphism lets one piece of code work with values of different types. This document develops the language design illustrated by [polymorphism.nra](https://github.com/libneura/neura/blob/main/examples/types/polymorphism.nra). The frontend represents inheritance, overrides, generic types, and dynamic calls in NeuraIR. Runtime representation and dispatch behavior remain part of the execution design.

## Subtypes and dynamic dispatch

A derived class is a subtype of its base. A value of a derived class can be passed to a parameter of the base type. The parameter exposes the base interface, while calls to overridden methods use the actual object's implementation. For example, `display(Renderable item)` calls `item.framed()`. The inherited `framed` method calls `render()` on that same object, so passing an `Alert` produces `[Alert: Attention]`, even though `framed` is defined on `Renderable`.

An override uses `override let` or `override const` and must match the inherited method's parameter and return types. Calls through the base and calls from inherited methods dispatch to the most-derived override. Classes inherit fields and [overload groups](CoreLanguage#function-overloads). Overload groups support calls through the declaring class or a subclass. Override and interface declarations currently require a single signature per name.

A bodyless class method declares a requirement. A class with an unimplemented requirement is abstract and cannot be instantiated; a concrete subclass must implement every inherited requirement. An intermediate subclass may remain abstract. The example's `Renderable` is abstract, `Text` implements `render`, and `Alert` overrides it again. This extends the existing use of bodyless function signatures in module interfaces to classes.

A class declared [`const`](CoreLanguage#closed-and-open-declarations) forbids subclasses (`E0912`), and a method declared `const` forbids overrides (`E0913`). `sealed` on a class or interface allows subclasses and implementations only inside the module that declares it, or its file for a type declared at the top of a file (`E0914`), so every subtype is known where the type is declared.

<!-- example: check -->
```neura
let Shapes = module (
    export sealed let Shape = interface (
        let sides = func() -> int32;
    );

    export const Square = class implements Shape (
        export const sides = func() -> int32 {
            return 4;
        };
    );
);
```

### Private members

A member that is not exported is private to the class or module that declares it. A subclass, or a module that inherits it, cannot see, call or override it. A call written in the declaring class names that member and runs it, whatever the class of the receiver at run time: `helper()`, `instance.helper()`, and `other.helper()` on a parameter of the class all run the declaring class's `helper`. Dispatch by name, which picks the implementation in the receiver's class, its bases and then its interface defaults, considers exported members only.

A member of the same name in a subclass is another member with a slot of its own, exported or not, and needs no `override`. A private namesake is called only from its own class. An exported namesake is a new member: its class's subclasses override it with `override`, and it never replaces the base's private member. A private method without a body is never implemented, so a class that has one cannot be instantiated ([E0505](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0505.md)). A base's private member does not implement an interface requirement for a subclass, so an interface default of that name still runs for the subclass. Exported members keep the rules above: an inherited exported member is replaced only with `override` ([E0502](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0502.md)).

<!-- example: run -->
```neura
import Std.Io.Console as console;
import Std.Program as program;

let Base = class (
    let helper = func() -> int => 1;
    export let run = func() -> int => helper();
);

let Derived = class : Base (
    let helper = func() -> int => 2;
    export let own = func() -> int => helper();
);

let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let item = new Derived();
        console.print_line(item.run().to_string() + " " + item.own().to_string());
        return program.ExitCode.Ok;
    };
);
```

```text
1 2
```

The rule binds the call, not the declaration, so a base constructor that calls its private helper runs the base's helper before a subclass has set its fields. The format of `.nir` modules does not change: each call already records the member it names, so a module written before the rule links unchanged and runs the declared member once built. An image keeps the method selection it was built with, because the compiler resolves dispatch into the image's tables and a runtime selects nothing by name. Reflection lists both members, the class's own first, and `invoke_named` calls the one exported method of the name; a private method traps there as before. `method(name)` gives the exported one and `methods_named(name)` lists both. The debugger stops in the member that runs and names it with its class, and the editor's references and rename of one private member leave the other alone.

## Generic functions and classes

A generic declaration introduces type parameters in angle brackets after `func` or `class`. A call or type application supplies arguments in angle brackets:

<!-- example: check -->
```neura
const identity = func<T>(value: T) -> T {
    return value;
};
let name: string = identity<string>("Neura");
```

`T` is one type throughout an application. An unconstrained type parameter supports only operations valid for every type; it does not promise arbitrary members. A generic class such as `Box<T>` uses its type argument for its fields and methods, so `Box<Text>.get()` returns `Text`. The example initializes `value` before reading it; general initialization rules remain open.

A bound, written `T:Renderable`, requires the supplied type to be `Renderable` or a subtype and makes the bound's exported interface available inside the generic body. Thus `render_twice<Alert>(alert)` can call `render` while retaining `Alert` as the type argument. The bound is checked at compile time; overridden methods still dispatch using the actual object. Unlike `display`, a function returning `T` can preserve the caller's chosen type rather than returning only the base type.

### Type arguments and specialization

A function or a module can also have a [module parameter](Module-Interfaces#module-parameters). Its bound is a module. Write the complete provider explicitly, as in `first_moves<Classic>()` or `Opening<Classic>.twice(move)`. Specialization resolves each use of the parameter's associated types to that provider's bindings. A [module handle](Module-Interfaces#module-handles) allows a provider to be chosen at run time.

Uses of generic classes supply their type arguments explicitly, and a call of a generic function either writes all of its type arguments or [infers](#type-argument-inference) them. A class or function can have several type parameters, as in `class<K, V>`. A bound can name one class or interface, as in `<T: Comparable>`, or a bracketed list, as in `<T: [Comparable<T>, Iterable<int>], K: Key>`. A type argument must satisfy every bound on its parameter. Type arguments include enums, collections, function types, and other generic instances such as `Box<Box<int32>>` and `Box<int32>[]`. `Box<int>` and `Box<int32>` are the same type because `int` is an alias.

A method of a class can be generic itself:

<!-- example: check -->
```neura
let Pair = class<A, B> (export let first: A, export let second: B);

let Box = class<T> (export let value: T) (
    export let pair = func<U>(other: U) -> Pair<T, U> => new Pair<T, U>(value, other);
);
```

A type argument that does not satisfy its parameter's bound is a compile-time error at the type argument, naming the bound. Written type arguments that are too few or too many are errors too (`E0417`).

### Type argument inference

A call of a generic function or method that writes no type arguments infers them from its arguments and its context.

<!-- example: check -->
```neura
const identity = func<T>(value: T) -> T => value;
const same = func<T>(a: T, b: T) -> T => b;
const empty = func<T>() -> List<T> => new;

const use = func(big: int64) {
    let seven = identity(7);          // T is int32, a literal's default type
    let wide = same(1, big);          // T is int64 from big; the literal takes it
    let names: List<string> = empty(); // T is string from the expected type
};
```

| Rule | Detail |
| --- | --- |
| Inference has four steps, in order and without going back. | 1: the receiver and every argument except a lambda with untyped parameters give constraints. 2: each such lambda, in written order, takes its parameter types from its parameter's function type, which must by then mention no unsolved type parameter ([Core language](CoreLanguage#function-values-and-closures)). 3: the result type of each lambda gives constraints. 4: a type parameter still unsolved is taken from the expected type of the call, when there is one. |
| A constraint matches a parameter's type against an argument's static type, structure by structure. | `T` against `A` gives `T = A`; `T[]` against `A[]` gives `T = A`; a generic instance is matched argument by argument, also through the class or interface instance that the argument's type extends or implements. |
| Every constraint on one type parameter gives the same type. | Two different types are `E0480`, also when one is assignable to the other: no common base is computed. Inference never chooses `any`, never widens a number, and never inserts a constructor or a box. |
| A numeric literal, `nil`, an empty collection literal and a target-typed `new` give no constraint. | They are typed from the solution. When numeric literals are the only source of a type parameter, each gives its default type, `int32` or `float64`, and those must agree. A type parameter that nothing gives is `E0419`. |
| The solution is checked like written type arguments. | Bounds (`E0418`, at the argument that gave the type), `void`, primitive references, scope-bound types, and the specialization limits. |
| An inferred call is the written call. | It lowers to the NeuraIR of the same call with the type arguments written, and builds the same image apart from its source map. Overload groups have no function type parameters, so inference and overload selection never meet in one call; `new` and enum constructors keep written or target-typed type arguments. |

Every generic class and function is specialized: the compiler makes a concrete copy for each combination of declaration and type arguments that the program instantiates, and each distinct combination gets exactly one copy. Specialization happens when the program is built, so generic code runs at the same cost as code written for the concrete types. A program whose instances never stop growing, such as a function that calls itself with `T[]` or `Box<T>`, is rejected. The compiler stops when a type argument nests more than 32 generic instances or collections deep, or when a program needs more than 4,096 instances. The type arguments of one instance may have at most 4,096 parts: a type counts as one part with each of its type arguments at any depth, and an instance of a generic type counts with its own arguments, so `W<(int, int)>` has four. Arguments that grow past this limit at each instantiation, as an enum `E<T>` holding `E<(T, T)>` or `E<W<(T, T)>>` doubles them, are reported at once; a single instantiation over the limit is reported with its size. The diagnostic points at the instantiating call and names the chain's starting instantiation.

These restrictions apply:

- Class inheritance requires a non-generic base class. Interface inheritance and implementation can name a generic interface instance.
- A class or interface implements one instance of a generic interface ([E0503](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0503.md)), with one exception: a class or interface may list `Convertible<T>` once for each of several types. A class's `convert` alternatives, which differ by result alone, implement one each; a call of `convert` through an interface or a type parameter that reaches several instances goes through the instance whose `T` is wanted ([Conversions](Types#conversions)).
- A generic method cannot override or be overridden.
- Constructors and destructors cannot have their own type parameters.
- A type parameter grants no construct or destroy permission; `new T()` is not valid.

`Box<Alert>` is not a subtype of `Box<Renderable>`; mutable boxes would make such a conversion unsafe. These rules do not specify ownership, nullability, or lifetime behavior.

For constructor and destructor behavior, including cleanup through a base-typed reference, see [Object lifecycle](ObjectLifecycle).

## Interfaces

An interface declares method signatures and can give methods default bodies. An interface extends other interfaces after its colon. A class lists implemented interfaces after `implements` and can also name one class base after its colon. A member that implements an interface's requirement is declared without `override`, which marks only the replacement of a base class's or module's member; `override` on a member that only implements a requirement is [E0591](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0591.md). An implementation is bound to the requirement it implements as an override is to its base member, written with the word or without it: a requirement declared `const` cannot be implemented ([E0913](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0913.md)), and one marked `.Deprecated` warns at each implementation.

<!-- example: check -->
```neura
let Comparable = interface<T> (
    let compare_to = func(other: T) -> int;
);

let Rank = class (export let value: int) implements Comparable<Rank> (
    export let compare_to = func(other: Rank) -> int {
        return value - other.value;
    };
);
```

Interfaces can be used in bindings, parameters, return types, and bounds. A call on an interface reference dispatches using the receiver's concrete class. Interface requirements with identical signatures are shared. A class method with a matching signature takes precedence over interface defaults. A more specific declaration takes precedence over its ancestor, and independent inherited defaults for the same method require the class to declare that method itself, without `override` ([E0504](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0504.md)). A class must declare a method for each remaining requirement, and can leave that declaration bodyless to make the class abstract.

### Interface properties

*Status: proposed in [the 0.3.0 records note](https://github.com/libneura/neura/blob/main/docs/design/Records030.md); implemented.*

An interface member `let name: T;` followed by `| get;`, or by `| get;` and `| set;` in either order, is a property requirement. It declares no storage: it takes no initializer, its clauses have no body, and it is declared with `let` and needs `| get;` ([E0573](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0573.md)). A property of a generic interface may use the interface's type parameters.

A class satisfies a `get` requirement with an exported instance field of the same name and exactly the same type, its own or inherited, that code outside the class may read: a field without accessors, or one with a `get` clause. It satisfies `set` with a field that outside code may write: a `let` field without accessors, or one with a `set` clause. Anything else is [E0504](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0504.md), naming the property and what is missing. Requirements of one name from several interfaces must have the same type and are joined, so the class must supply `set` when any of them asks for it. A record satisfies a requirement that needs only `get`.

Reading `value.name` through an interface-typed receiver, or one whose type is a type parameter bounded by the interface, evaluates the receiver once and calls the getter of the receiver's class; writing calls its setter, and writing a property that has no `set` is [E0510](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0510.md). A compound assignment, `++` and `--` evaluate the receiver once, call the getter, evaluate the right operand, compute with the property's type (a checked-arithmetic trap comes before the setter), and call the setter. A property has no addressable storage, so `&value.name` is [E0524](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0524.md). A property read through the interface promises neither purity nor equal results on two reads, and a nil receiver traps as for any method call. Access through a class-typed receiver is unchanged.

<!-- example: check -->
```neura
let Named = interface (
    let name: string;
        | get;
);
let Counter = interface (
    let count: int;
        | get;
        | set;
);

let Rank = class implements Named, Counter (
    export let name: string = "rank";
    export let count: int = 0;
);

const bump = func(counter: Counter) {
    counter.count += 1;
};
const label = func<T: Named>(value: T) -> string => value.name;
```

A property requirement is a pair of hidden bodyless functions of the interface, `$get_name` and `$set_name`, marked `property.requirement` ([NeuraIR format](NirFormat#symbol-attributes)). The read is a virtual call that reaches the getter of the receiver's class by the runtime's usual rule. For a field without clauses, lowering generates a hidden *adapter* that reads or stores the field, marked `accessor.of` and `generated`, in each class that implements the interface and has no method of that name; a class that implements no such interface gains no function.

### Virtual accessors

*Status: proposed in [the 0.3.0 records note](https://github.com/libneura/neura/blob/main/docs/design/Records030.md); implemented.*

`| virtual get: body;` and `| virtual set: body;` are [accessor clauses](Types#accessors) that also establish a *slot*: the field keeps its storage and every rule of accessors, and outside access through a receiver of the declaring class or a subclass runs the most derived override of the clause. An unmarked clause keeps its static behaviour exactly. The two clauses of one field are independent.

A subclass overrides with `export override let name: T;` followed by `| override get: body;`, `| override set: body;` or both. The declaration names the inherited property, declares no field, takes no initializer and repeats the property's type exactly; a clause it does not replace is inherited. Each `override` clause needs a slot of that kind in a base, virtual or already overridden, so a further subclass may override again. Errors are [E0575](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0575.md), and `virtual` together with `override`, or in an interface, is [E0574](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0574.md).

Inside an override clause of property `p`, the bare name `p` and `instance.p` call the accessor of the nearest base statically: a read calls its getter and a store its setter ([E0510](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0510.md) or [E0515](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0515.md) when the base has none). They never reach the storage, which stays private to the declaring class, and they never dispatch, so the override below does not call itself. In a setter override, `value` is the incoming value. Everywhere else in the subclass the inherited name dispatches, as an outside access does. A virtual accessor satisfies an [interface property](#interface-properties), and interface dispatch reaches the most derived override.

<!-- example: check -->
```neura
let Shape = class (
    export let label: string = "shape";
        | virtual get: label;
);
let Circle = class : Shape (
    export override let label: string;
        | override get: "circle of " + label;
);
const describe = func(shape: Shape) -> string => shape.label;
```

A slot's accessor is the field's hidden method with the attribute `accessor.virtual`; an override is a hidden method of the same name in the subclass, linked to the method it overrides and to the inherited field by `accessor.of`. No field is added to any layout. Since the runtime calls a method only by dispatch, each slot and override also has a hidden *twin* with the same body under a name that only its class declares, which is what an override clause calls for the base's accessor.

### Static interface requirements

*Status: proposed in [the 0.3.0 records note](https://github.com/libneura/neura/blob/main/docs/design/Records030.md); implemented for classes. Primitive conformance through the standard library's companions is listed in [Status](Status).*

A static function without a body in an interface is a *static requirement*. Unlike other static members, it may use the interface's type parameters. It is not generic, not variadic, not an overload group and has no parameter default ([E0576](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0576.md)); elsewhere a static function still needs a body ([E0501](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0501.md)).

A class that lists the interface after `implements`, directly or through an interface that extends it, must itself declare an exported static function of that name with exactly the requirement's parameter types and result type after substituting the interface's type arguments, and parameter names that agree; otherwise [E0504](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0504.md). An inherited static function does not implement it, and a subclass inherits its base's conformance. A generic class cannot implement a requirement that mentions its own type parameters, since its static members cannot use them.

Inside a generic body, `T.name(arguments)` calls the requirement `name` of the bounds of the type parameter `T`. A name that no bound requires is [E0305](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0305.md); one that two bounds require with different signatures is [E0577](https://github.com/libneura/neura/blob/main/docs/diagnostics/E0577.md), and with equal signatures it is one requirement. Arguments are evaluated in written order, named ones included. A requirement is called only through a type parameter or through an implementing class's own name; `Additive<int>.zero()`, `value.zero()` on an interface-typed value, and `T.zero` without a call are E0576. A local named like the type parameter hides it.

<!-- example: check -->
```neura
let Additive = interface<T> (
    static const zero = func() -> T;
    static const add = func(left: T, right: T) -> T;
);

let Money = class (export cents: int64) implements Additive<Money> (
    export static const zero = func() -> Money => new Money(0);
    export static const add = func(left: Money, right: Money) -> Money => new Money(left.cents + right.cents);
);

const sum = func<T: Additive<T>>(items: T[]) -> T {
    let total = T.zero();
    for (let item in items) {
        total = T.add(total, item);
    }
    return total;
};

let total = sum<Money>([new Money(1), new Money(2)]);
```

Specialization replaces every such call with a direct call of the implementation for the type argument, the class's own function or that of its nearest base that has one, so nothing is resolved at run time. A requirement adds no storage. A contract's name promises nothing: each specialization has the effects of the implementation it calls, and `.Pure` and task safety are checked on the specialized program. In NeuraIR the call is the operation `conformance call` and each implementation carries `static.implements` ([NeuraIR format](NirFormat#revision-113-conformance-calls)).
