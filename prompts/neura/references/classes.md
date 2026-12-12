# Classes: fields, `last`, accessors, construction, and anonymous records

How 0.2.0 writes classes. [syntax.md](syntax.md#classes) has the basics (members, `init`, `instance`, inheritance, interfaces); this page covers the features that change how a class is written. Specification: [Types, Accessors](https://github.com/libneura/neura/blob/main/docs/lang/Types.md#accessors), [Anonymous records](https://github.com/libneura/neura/blob/main/docs/lang/Types.md#anonymous-records), [Object lifecycle](https://github.com/libneura/neura/blob/main/docs/lang/ObjectLifecycle.md).

## Contents

- [Choosing a field's form](#choosing-a-fields-form)
- [`last` fields](#last-fields)
- [Accessors](#accessors)
- [Target-typed `new`](#target-typed-new)
- [Multiple declarations and destructuring](#multiple-declarations-and-destructuring)
- [Anonymous records](#anonymous-records)

## Choosing a field's form

| The field | Write | Outside the class |
| --- | --- | --- |
| is set once, by the initializer or by `init` | `export last name: string;` | read `obj.name`; assigning is `E0445`/`E0401` |
| is changed by the class, read by callers | `export let size: int = 0;` + `\| get: size;` | read `obj.size`; assigning is `E0510` |
| is checked or reacted to on every write | `export let level: int = 0;` + `\| get: level;` + `\| set: { ... };` | read and assign; the setter runs |
| is plain data callers may change | `export let retries: int = 3;` | read and assign |
| is internal | `let cache: List<int> = new;` (or `last`) | not visible |

A field is read as `obj.field`, never `obj.field()`: calling a field is `E0423` `expression is not callable`. Keep a method for a value that is computed, takes arguments, or implements an interface member (an accessor cannot satisfy an interface member).

## `last` fields

<!-- example: check -->
```neura
let Account = class (
    export last owner: string;              // assigned exactly once by every init
    export last limit: int;
    export last currency: string = "EUR";   // assigned by its initializer; no init may assign it

    export let init = func(name: string) {
        owner = name;
        limit = 100;
    } or func(name: string, premium: bool) {
        owner = name;
        if (premium) {
            limit = 1000;
        } else {
            limit = 10;
        }
    };
);
```

- Every `init` overload assigns every `last` field that has no initializer, once, on every path that returns (`E0446`); a class with such a field must declare `init`.
- Inside `init`, the field is readable only after it is assigned on every path (`E0441`); a second assignment is `E0440`, one inside a loop `E0442`.
- Nothing else assigns it: no method, closure, subclass, or other class (`E0445`). Anyone may read it.
- A `last` field cannot have a setter (`E0521`).
- A `last` field holding an object fixes the reference, not the object.

## Accessors

<!-- example: check -->
```neura
import Std.Core.Failure as failure;

let Thermostat = class (
    // Read-only outside the class: only the class changes it.
    export let readings: int = 0;
        | get: readings;

    // Checked on every write from outside.
    export let target: int = 20;
        | get: target;
        | set: {
            if (value < 5 || value > 30) {
                failure.trap("target out of range");
            }
            target = value;
        };

    export let record = func(celsius: int) {
        readings++;                          // inside the class: the storage
    };
);

const use = func(device: Thermostat) -> int {
    device.target = 22;                      // calls the setter
    device.target += 1;                      // getter, add, then setter
    device.record(21);
    return device.readings + device.target;  // calls the getters
};
```

- Clauses follow the field's `;`, one per line, indented under it: `| get: expression;` and `| set: statement;` or `| set: { ... };`. Each clause ends with `;`. At most one of each, in either order (write `get` first).
- In a setter, `value` is the incoming value. The setter must store it somewhere or warning `W0005` (`setter-never-stores`) is reported.
- **Inside the declaring class** (its methods, `init`, initializers, accessor bodies), a bare field name and `instance.field` are the raw storage. That is why `target = value;` inside the setter stores instead of recursing.
- **Everywhere else** (other classes, functions, subclasses, and `other.field` for another instance even inside the class), `obj.field` calls the getter and `obj.field = v` the setter. There is no call syntax.
- A compound assignment, `++`, or `--` from outside evaluates the receiver once, calls the getter, computes, and calls the setter. A setter that traps ends the run.
- Get-only fields are read-only outside (`E0510`); set-only fields write-only (`E0515`).
- Accessors are allowed only on `export let`/`export last`/`export const` **instance** fields (`E0516`–`E0519`); a `last` or `const` field takes only a getter (`E0521`); a field named `value` cannot have a setter (`E0522`).
- Accessors are not virtual, cannot be overridden or redeclared by a subclass, and cannot satisfy an interface member.
- A field reached through accessors cannot be passed to a `&T` reference parameter (`E0524`); copy it to a local.
- Tags go above the field: `#Deprecated(...)` then `export let x...` then the clauses.

## Target-typed `new`

When the type is already known, `new` leaves out the class:

<!-- example: check -->
```neura
let Point = class (
    export last x: int;
    export last y: int;

    export let init = func() {
        x = 0;
        y = 0;
    } or func(left: int, top: int) {
        x = left;
        y = top;
    };

    export let moved = func(dx: int, dy: int) -> Point => new(x + dx, y + dy);   // result type
);

let Box = class<T> (
    export last item: T;

    export let init = func(value: T) {
        item = value;
    };
);

const distance = func(from: Point, to: Point) -> int => (to.x - from.x) + (to.y - from.y);

let origin: Point = new;                     // annotation: new Point()
let corner: Point = new(3, 4);               // new Point(3, 4)
let label: Box<string> = new("corner");      // type arguments from the annotation
let far = distance(new, new(10, 10));        // parameter types
let path: List<Point> = new([new, new(1, 1)]);    // element type of an expected collection

const make = func(flag: bool) -> Point {
    let p: Point = if (flag) new(1, 1) else new;   // both arms of an expected conditional
    return p;
};
```

- The expected type comes from: a binding or field annotation, an assignment's destination, a function's result type for `return`, a call parameter (among overloads, a contextual argument), the element type of an expected collection, an expected conditional.
- `new;` is `new T()`, `new(args)` is `new T(args)`: same constructor selection and errors.
- No expected type, or an interface, `class`, a singleton, or a type parameter: `E0420`. So `let a = new;` is an error; write `let a: Point = new;` or `let a = new Point();`.
- `new (T)(x)` is `E0435`; write `new T(x)`.

## Multiple declarations and destructuring

<!-- example: check -->
```neura
let Point = class (
    export let x: int = 0;
);

let width, height = 640, 480;                   // one value per name
const origin, corner: Point = new, new;         // a type follows its group of names
let name: string, scale: float64 = "zoom", 2.0;
let (a, b) = (1, 2);                            // names in parentheses: one tuple
```

- Without parentheses, the names take one value each or a single tuple (`E0436` otherwise), evaluated left to right before any name is bound; `_` drops a value. A type after a name covers the names since the previous type, as with parameters. `last a, b: int;` defers both.
- Names in parentheses take one tuple, whose annotation is a tuple type (`E0437`). `let (a, b) = x, y;` is retired (`E0224`): write `let a, b = x, y;`.
- Both work with `let` and `const`, in blocks and at file level, not as a module or class member. `last` does not take a tuple apart (`E0536`): use `const (a, b) = pair;`, or `last a, b = x, y;`.
- `a, b = b, a;` assigns several places: their receivers and indices first, then the values, then the stores, left to right. Only `=`; the same place twice is `E0598`.

## Anonymous records

A record type can be written where it is used, and a value of it without a name:

<!-- example: check -->
```neura
const describe = func(point: record (x: int, y: int)) -> string {
    return point.x.to_string() + "," + point.y.to_string();
};

let origin = record { x: 0, y: 0 };            // fields evaluated in written order
let text = describe(origin);                   // the same fields: the same type
let moved = with(origin) { y: 4 };             // a copy with a field replaced
```

- The type is its set of fields: `record (y: int, x: int)` is the same type, in every module. Fields are `last`; no `let` field or default value (`E0570`). It is a value: `==` compares fields, and it is never `nil`.
- A field type may use an enclosing type parameter: `record (item: T)`.
- Only documentation tags on its fields (`E0570` otherwise); declare a named record or class for tags, methods, or accessors.
- `class ( ... )` in a type position and `new class ( ... )()` are retired (`E0298`); `neura check --fix` writes an anonymous record for a body of exported `let` fields.
