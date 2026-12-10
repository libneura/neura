if(NOT DEFINED NEURA OR NOT DEFINED SOURCE_DIR OR NOT DEFINED TEST_DIR)
    message(FATAL_ERROR "Provide NEURA, SOURCE_DIR, and TEST_DIR")
endif()

file(MAKE_DIRECTORY "${TEST_DIR}")

function(run_success output)
    execute_process(
        COMMAND "${NEURA}" ${ARGN}
        WORKING_DIRECTORY "${TEST_DIR}"
        RESULT_VARIABLE status
        OUTPUT_VARIABLE stdout
        ERROR_VARIABLE stderr
    )
    if(NOT status STREQUAL "0")
        message(FATAL_ERROR "${ARGN} failed with status ${status}\n${stderr}")
    endif()
    set("${output}" "${stdout}" PARENT_SCOPE)
endfunction()

function(check_rejection name source location message_pattern)
    set(file "${name}.nra")
    file(WRITE "${TEST_DIR}/${file}" "// Rejected frontend fixture.\n${source}\n")
    execute_process(
        COMMAND "${NEURA}" check --error-format=short "${file}"
        WORKING_DIRECTORY "${TEST_DIR}"
        RESULT_VARIABLE status
        OUTPUT_VARIABLE stdout
        ERROR_VARIABLE stderr
    )
    if(NOT status MATCHES "^[1-9][0-9]*$")
        message(FATAL_ERROR "Expected ${name} to fail with a diagnostic, got ${status}\n${stdout}\n${stderr}")
    endif()
    if(NOT stderr MATCHES "${name}[.]nra:${location}: error(\\[[EW][0-9]+\\])?:" OR NOT stderr MATCHES "${message_pattern}")
        message(FATAL_ERROR "Missing diagnostic for ${name}\n${stderr}")
    endif()
endfunction()

file(GLOB_RECURSE examples "${SOURCE_DIR}/examples/*.nra")
if(NOT examples)
    message(FATAL_ERROR "No Neura examples were found")
endif()
# A program cannot both spawn a task and use native bindings
# (docs/lang/Concurrency.md, C15), and the examples include one of each, so
# the concurrency examples, and the web applications whose roots run in a
# scope, are checked as programs of their own.
set(concurrency_examples ${examples})
list(FILTER concurrency_examples INCLUDE REGEX "/examples/(concurrency|apps/web-[^/]+)/")
list(FILTER examples EXCLUDE REGEX "/examples/(concurrency|apps/web-[^/]+|apps/stock)/")
if(NOT concurrency_examples)
    message(FATAL_ERROR "No concurrency examples were found")
endif()
list(SORT examples)
run_success(unused check ${examples})
foreach(example IN LISTS concurrency_examples)
    run_success(unused check "${example}")
endforeach()

# The reference project (docs/apps/Projects.md): each target's entry with the project as its import root.
set(stock "${SOURCE_DIR}/examples/apps/stock")
foreach(entry IN ITEMS ui/main.nra server/main.nra desktop/main.nra)
    run_success(unused check -I "${stock}" "${stock}/${entry}")
endforeach()

set(multi_file "${SOURCE_DIR}/examples/modules/multi-file")
run_success(unused check -I "${multi_file}" "${multi_file}/main.nra")
run_success(unused check -I "${SOURCE_DIR}/examples/guide" "${SOURCE_DIR}/examples/testing/math-tests.nra")

set(core "${SOURCE_DIR}/examples/guide/core.nra")
set(types "${SOURCE_DIR}/examples/types")
set(predicate "${TEST_DIR}/predicate.nra")
file(WRITE "${predicate}" [=[
const both = func(left: bool, right: bool) -> bool {
    return left && right;
};
]=])
set(ir_inputs "${core}" "${types}/classes.nra" "${types}/collections.nra"
    "${types}/polymorphism.nra" "${predicate}")
# Inspect lowering output directly; the optimizer has its own tests.
run_success(ir emit-ir --no-optimize ${ir_inputs})
run_success(repeated_ir emit-ir --no-optimize ${ir_inputs})
if(NOT ir MATCHES "^neura[.]ir" OR NOT ir MATCHES "sum_to" OR NOT ir MATCHES "int32")
    message(FATAL_ERROR "Expected typed NeuraIR for the frontend fixtures\n${ir}")
endif()
foreach(operation IN ITEMS loop branch short_circuit virtual_call append remove_at)
    if(NOT ir MATCHES "\n +${operation} ")
        message(FATAL_ERROR "Expected a ${operation} operation in NeuraIR\n${ir}")
    endif()
endforeach()
if(NOT ir MATCHES "type_arguments=<Alert#[0-9]+>" OR NOT ir MATCHES "bound=Renderable#[0-9]+")
    message(FATAL_ERROR "Expected resolved generic arguments and bounds\n${ir}")
endif()
if(NOT ir STREQUAL repeated_ir)
    message(FATAL_ERROR "Repeated frontend runs emitted different NeuraIR for the same input")
endif()

check_rejection(lexical "let count = @;" "2:13" "[@]")

# The lexer and the parser report every syntax error in source order, up to
# --max-errors, and the first one is the one a single-error run reported.
function(count_errors output)
    execute_process(
        COMMAND "${NEURA}" check --error-format=short ${ARGN}
        WORKING_DIRECTORY "${TEST_DIR}"
        RESULT_VARIABLE status
        ERROR_VARIABLE stderr
    )
    string(REGEX MATCHALL "error\\[E[0-9]+\\]" found "${stderr}")
    list(LENGTH found count)
    if(status STREQUAL "0")
        message(FATAL_ERROR "Expected ${ARGN} to fail\n${stderr}")
    endif()
    set("${output}" "${count}" PARENT_SCOPE)
    set("${output}_stderr" "${stderr}" PARENT_SCOPE)
endfunction()
file(WRITE "${TEST_DIR}/several-lexical.nra" "let a = 1 $ 2;\nlet b = 3 @ 4;\nlet c = 5 ` 6;\n")
count_errors(lexical several-lexical.nra)
if(NOT lexical EQUAL 3 OR NOT lexical_stderr MATCHES "^[^\n]*several-lexical[.]nra:1:11: error\\[E0101\\]")
    message(FATAL_ERROR "Expected three lexical errors, the first at 1:11\n${lexical_stderr}")
endif()
count_errors(limited --max-errors 2 several-lexical.nra)
if(NOT limited EQUAL 2)
    message(FATAL_ERROR "--max-errors 2 should stop after two errors\n${limited_stderr}")
endif()
file(WRITE "${TEST_DIR}/several-syntax.nra" [=[
const a = func() -> int {
    let x = (1 + 2;
    return x;
};
let b = ;
let C = class (
    export let size;
    export let label: string = "c";
);
let d = 4
let e = 5;
]=])
count_errors(syntax several-syntax.nra)
if(NOT syntax EQUAL 4 OR NOT syntax_stderr MATCHES "2:19: error\\[E0203\\][^\n]*\n[^\n]*5:9: error\\[E0204\\][^\n]*\n[^\n]*7:20: error\\[E0205\\][^\n]*\n[^\n]*10:10: error\\[E0201\\]")
    message(FATAL_ERROR "Expected four syntax errors with no cascade\n${syntax_stderr}")
endif()
count_errors(one --max-errors=1 several-syntax.nra)
if(NOT one EQUAL 1)
    message(FATAL_ERROR "--max-errors=1 should stop after one error\n${one_stderr}")
endif()
check_rejection(syntax "let count: int32 = ;" "2:20" "expected")
check_rejection(old-parameter-syntax "const f = func(int value) {};" "2:20" "expected ':'")
check_rejection(rest-position "const f = func(args: ..., last: int) {};" "2:25" "variadic parameter must be last")
check_rejection(range-float "let values = 1.5 .. 4.5;" "2:14" "range requires integer bounds")
check_rejection(type "let count: int32 = true;" "2:[1-9][0-9]*" "int32|bool|type")
check_rejection(import "import Missing.Module as missing;" "2:[1-9][0-9]*" "Missing|import")
check_rejection(return [=[
const compute = func() -> int32 {
    return true;
};
]=] "[23]:[1-9][0-9]*" "int32|bool|type")
check_rejection(assignment [=[
const Limit: int32 = 4;
Limit = 5;
]=] "3:[1-9][0-9]*" "const|assign|writable|mutable")
check_rejection(array-mutation [=[
let names: string[] = ["Ada"];
names.append("Lin");
]=] "3:[1-9][0-9]*" "append|list|array|member")
check_rejection(closure-capture-assignment [=[
const make = func() -> func() -> int {
    let number = 1;
    return func() -> int {
        number = 2;
        return number;
    };
};
]=] "5:[1-9][0-9]*" "a captured binding cannot be reassigned")
check_rejection(closure-argument-type [=[
const run = func() -> int {
    let callback = func(number: int) -> int { return number; };
    return callback(true);
};
]=] "4:[1-9][0-9]*" "expected int32, got bool")
check_rejection(forward-value [=[
let earlier: int32 = later;
let later: int32 = 0;
]=] "2:[1-9][0-9]*" "before its declaration")
check_rejection(duplicate-super [=[
let Base = class ();
let Derived = class:Base (
    export let init = func() -> void {
        super.init();
        super.init();
    };
);
]=] "6:[1-9][0-9]*" "super.init must be the first statement")

check_rejection(duplicate-overload [=[
const identify = func(value: int) -> int => value
    or func(other: int32) -> bool => other == 0;
]=] "3:[1-9][0-9]*" "duplicate|same parameter")
check_rejection(ambiguous-overload [=[
const identify = func(value: int16) -> bool => true
    or func(value: int64) -> bool => false;
const use = func -> bool => identify(2);
]=] "4:[1-9][0-9]*" "ambiguous")
check_rejection(crossed-overload [=[
const identify = func(first: int32, second: int16) -> bool => true
    or func(first: int16, second: int32) -> bool => false;
const use = func -> bool => identify(1, 2);
]=] "4:[1-9][0-9]*" "ambiguous")
check_rejection(no-overload [=[
const identify = func(value: int16) -> bool => true
    or func(value: string) -> bool => false;
const use = func -> bool => identify(nil, nil);
]=] "4:[1-9][0-9]*" "overload|argument")
check_rejection(cast-result [=[
import { Convertible } from Std.Core.Convertible;
let Box = class implements Convertible<int64> (
    export let convert = func -> string => "wrong type";
);
]=] "4:[1-9][0-9]*" "E0504.*'convert' does not implement")
check_rejection(cast-parameter [=[
import { Convertible } from Std.Core.Convertible;
let Box = class implements Convertible<int64> (
    export let convert = func(value: int64) -> int64 => value;
);
]=] "4:[1-9][0-9]*" "E0504.*'convert' does not implement")
check_rejection(duplicate-cast [=[
import { Convertible } from Std.Core.Convertible;
let Box = class implements Convertible<int64>, Convertible<int64> (
    export let convert = func -> int64 => 1;
);
]=] "3:[1-9][0-9]*" "E0503.*more than once")
check_rejection(missing-cast [=[
import { Convertible } from Std.Core.Convertible;
let Box = class implements Convertible<int64>, Convertible<string> (
    export let convert = func -> int64 => 1;
);
]=] "4:[1-9][0-9]*" "E0504.*no alternative that returns string")
check_rejection(result-only-overload [=[
let Box = class (
    export let read = func -> int64 => 1
        or func -> string => "one";
);
]=] "4:[1-9][0-9]*" "E0433.*duplicate overload parameter signature for 'read'")
check_rejection(private-cast [=[
import { Convertible } from Std.Core.Convertible;
let Box = class implements Convertible<int64> (
    let convert = func -> int64 => 1;
);
const use = func -> int64 => new Box() as int64;
]=] "4:[1-9][0-9]*" "E0504.*'convert' does not implement")
check_rejection(implicit-argument-cast [=[
import { Convertible } from Std.Core.Convertible;
let Box = class implements Convertible<int64> (
    export let convert = func -> int64 => 1;
);
const accept = func(value: int64) -> int64 => value;
const use = func -> int64 => accept(new Box());
]=] "7:[1-9][0-9]*" "E0584.*write 'as int64'")
check_rejection(no-chained-cast [=[
import { Convertible } from Std.Core.Convertible;
let Middle = class implements Convertible<int64> (
    export let convert = func -> int64 => 1;
);
let Box = class implements Convertible<Middle> (
    export let convert = func -> Middle => new Middle();
);
const use = func -> int64 => new Box() as int64;
]=] "9:30" "error\\[E0415\\]: cannot convert Box to int64")
check_rejection(retired-cast [=[
let Box = class (
    export let.as int64 = func -> int64 => 1;
);
]=] "3:[1-9][0-9]*" "E0223.*'let[.]as' is retired")
check_rejection(optional-initializer-not-converted [=[
import { Convertible } from Std.Core.Convertible;
let Box = class implements Convertible<string> (
    export let convert = func -> string => "box";
);
const use = func(box: Box) -> string? { const text: string? = box; return text; };
]=] "6:[1-9][0-9]*" "E0403.*expected string[?], got Box")
# A type parameter bounded by Base and by Convertible<Base>: `as Base`,
# lifted or under an optional layer, is the built-in upcast (a class_cast),
# and only `convert()` calls the member (docs/lang/Types.md, Conversions).
file(WRITE "${TEST_DIR}/conversion-upcast-bound.nra" [=[
import { Convertible } from Std.Core.Convertible;
let Base = class ( export let size = func() -> int64 => 3; );
const plain = func<T: [Base, Convertible<Base>]>(item: T) -> Base => item as Base;
const lifted = func<T: [Base, Convertible<Base>]>(item: T) -> Base? => item as Base?;
const both = func<T: [Base, Convertible<Base>]>(item: T?) -> Base? => item as Base?;
const called = func<T: [Base, Convertible<Base>]>(item: T) -> Base => item.convert();
]=])
run_success(upcast_bound_ir emit-ir --no-optimize "${TEST_DIR}/conversion-upcast-bound.nra")
string(REGEX MATCHALL "class_cast : Base#" upcast_bound_casts "${upcast_bound_ir}")
string(REGEX MATCHALL "virtual_call %[0-9]+ : Base#" upcast_bound_calls "${upcast_bound_ir}")
list(LENGTH upcast_bound_casts upcast_bound_cast_count)
list(LENGTH upcast_bound_calls upcast_bound_call_count)
if(NOT upcast_bound_cast_count EQUAL 3 OR NOT upcast_bound_call_count EQUAL 1)
    message(FATAL_ERROR "Expected three upcasts and one convert call, got ${upcast_bound_cast_count} and "
                        "${upcast_bound_call_count}\n${upcast_bound_ir}")
endif()

check_rejection(reference-nil [=[
let unavailable: &int = nil;
]=] "2:[1-9][0-9]*" "nil requires an optional type")
check_rejection(reference-literal [=[
let temporary: &int = 10;
]=] "2:[1-9][0-9]*" "requires mutable storage")
check_rejection(reference-const [=[
const Constant = 10;
let alias: &int = Constant;
]=] "3:[1-9][0-9]*" "requires mutable storage")
check_rejection(reference-collection [=[
let invalid: &int[] = [1];
]=] "2:[1-9][0-9]*" "primitive reference needs")
check_rejection(reference-field-implicit [=[
let View = class (
    let value: &int;
);
]=] "3:[1-9][0-9]*" "needs an initializer or constructor")
check_rejection(reference-field-missing-path [=[
let View = class (
    let value: &int;
    let init = func(storage: &int, bind: bool) {
        if (bind) {
            value = &storage;
        }
    };
);
]=] "4:[1-9][0-9]*" "exit before binding reference field 'value'")
check_rejection(reference-field-ambiguous [=[
let View = class (
    let value: &int;
    let init = func(storage: &int, bind: bool) {
        if (bind) {
            value = &storage;
        }
        value = &storage;
    };
);
]=] "8:[1-9][0-9]*" "reference field.*value.*bound")
check_rejection(reference-field-read [=[
let View = class (
    let value: &int;
    let snapshot: int = value;
    let init = func(storage: &int) {
        value = &storage;
    };
);
]=] "4:[1-9][0-9]*" "reference field.*value.*bound")

# Loops, conversions, and remainders lower to existing control flow plus the
# NeuraIR 1.1 operations; a for loop's step is a latch.
set(loops "${TEST_DIR}/loops.nra")
file(WRITE "${loops}" [=[
const count = func(values: List<int32>, limit: int) -> int {
    let total: int = 0;
    for (let i: int = 0; i < limit; i = i + 1) {
        total = total + i % 3;
    }
    for (let value in values) {
        total = total + value;
    }
    return total + (limit as int8) as int32;
};
]=])
run_success(loop_ir emit-ir --no-optimize "${loops}")
foreach(operation IN ITEMS loop latch convert collection_version fail length index)
    if(NOT loop_ir MATCHES "\n +${operation}")
        message(FATAL_ERROR "Expected ${operation} in the lowered loops\n${loop_ir}")
    endif()
endforeach()
if(loop_ir MATCHES "[:<, ]int[^0-9a-z_]" OR loop_ir MATCHES "byte")
    message(FATAL_ERROR "int and byte should lower to int32 and uint8\n${loop_ir}")
endif()

check_rejection(float-remainder "let r: float64 = 1.5 % 2.0;" "2:[1-9][0-9]*" "operator '%' is not defined for float64")
check_rejection(do-condition "do {} while (1);" "2:14" "expected bool or an optional class or interface reference, got int32")
check_rejection(conditional-arm "let result: int = if (true) 1 else false;" "2:36" "expected int32, got bool")
check_rejection(const-update [=[
const Fixed = 1;
Fixed++;
]=] "3:1" "cannot assign to const 'Fixed'")
check_rejection(compound-remainder [=[
let value: float64 = 2.0;
value %= 1.0;
]=] "3:1" "operator '%' is not defined for float64")
check_rejection(bool-conversion "let n: int32 = true as int32;" "2:[1-9][0-9]*" "cannot convert bool to int32")
check_rejection(string-conversion [=[
const n = func(text: string) -> int32 {
    return text as int32;
};
]=] "3:[1-9][0-9]*" "cannot convert string to int32")
check_rejection(for-each-scalar [=[
const f = func(value: int32) -> void {
    for (let item in value) {
    }
};
]=] "3:22" "for-each requires an array or list or Iterable<T>, got int32")
check_rejection(for-each-element-type [=[
const f = func(values: int32[]) -> void {
    for (let item: string in values) {
    }
};
]=] "3:20" "expected string, got int32")
check_rejection(for-each-class [=[
let Bag = class (
    export let size: int32 = 0;
);
const f = func(bag: Bag) -> void {
    for (let item in bag) {
    }
};
]=] "6:22" "for-each requires an array or list or Iterable<T>, got Bag")
check_rejection(for-each-iterable-element-type [=[
import Std.Core.IntRange as ranges;
const f = func(r: ranges.IntRange) -> void {
    for (let item: string in r) {
    }
};
]=] "4:20" "expected string, got int32")
check_rejection(for-step-break [=[
const f = func() -> void {
    for (let i: int32 = 0; i < 3; break) {
    }
};
]=] "3:35" "a for loop step must be an assignment or an expression")
check_rejection(for-scope [=[
const f = func() -> int32 {
    for (let i: int32 = 0; i < 3; i = i + 1) {
    }
    return i;
};
]=] "5:12" "unknown name 'i'")
check_rejection(element-scope [=[
const f = func(values: int32[]) -> int32 {
    for (let value in values) {
    }
    return value;
};
]=] "5:12" "unknown name 'value'")
check_rejection(for-each-const [=[
const f = func(values: int32[]) -> void {
    for (const value in values) {
        value = 1;
    }
};
]=] "4:9" "cannot assign to const 'value'")
check_rejection(in-keyword "let in = 3;" "2:5" "expected an identifier")

# Generic rules: bounds are checked at the type argument, generic inheritance
# is not part of the language, and generic methods do not override.
check_rejection(unsatisfied-bound [=[
let Shape = class (
    export let sides = func() -> int32 {
        return 0;
    };
);
const count = func<T:Shape>(item: T) -> int32 {
    return item.sides();
};
const use = func() -> int32 {
    return count<int32>(3);
};
]=] "11:18" "type argument int32 does not satisfy the bound Shape of type parameter 'T'")
check_rejection(generic-inheritance [=[
let Box = class<T> (
    export let value: T;
    export let init = func(value: T) { instance.value = value; };
);
let Labeled = class:Box (
);
]=] "6:21" "generic inheritance is not supported")
check_rejection(generic-override [=[
let Base = class (
    export let make = func() -> int32 {
        return 0;
    };
);
let Derived = class:Base (
    export override let make = func<T>() -> int32 {
        return 1;
    };
);
]=] "8:5" "override does not match inherited member 'make'")
# A call writes all of its type arguments or none (docs/design/Calls030.md,
# Contextual inference); none are inferred, some are an error.
check_rejection(missing-type-arguments [=[
const pair = func<A, B>(a: A, b: B) -> B {
    return b;
};
const use = func() -> string {
    return pair<int32>(3, "three");
};
]=] "6:12" "expected 2 type argument")

# Enums: variants are qualified values of their enum; only equality and
# conversion to an integer apply.
check_rejection(unknown-variant [=[
const Light = enum (Red, Green);
const pick = func() -> Light {
    return Light.Blue;
};
]=] "4:12" "unknown or inaccessible name 'Light.Blue'|unknown or inaccessible member 'Blue'")
check_rejection(empty-enum "const Nothing = enum ();" "2:23" "an enum needs at least one variant")
check_rejection(enum-ordering [=[
const Light = enum (Red, Green);
const before = func(a: Light, b: Light) -> bool {
    return a < b;
};
]=] "4:12" "operator '<' is not defined for Light")
check_rejection(integer-to-enum [=[
const Light = enum (Red, Green);
const pick = func() -> Light {
    return 0 as Light;
};
]=] "4:12" "cannot convert int32 to Light")
check_rejection(duplicate-variant "const Light = enum (Red, Red);" "2:26" "duplicate declaration of 'Red'")

check_rejection(nonexhaustive-match [=[
const Option = enum (None, Some(int));
const unwrap = func(value: Option) -> int {
    return match (value) { Option.Some(n) => n };
};
]=] "4:12" "non-exhaustive match, missing variant 'None'")
check_rejection(wrong-payload-type [=[
const Option = enum (None, Some(int));
let result = Option.Some(true);
]=] "3:[1-9][0-9]*" "expected int32, got bool")
check_rejection(wrong-tuple-arity [=[
const f = func() -> (int, bool) { return [1, true]; };
let (value,) = f();
]=] "3:1" "destructuring requires a tuple with one element per binding")

check_rejection(chain-with-comparison [=[
const wrong = func(x: int, y: int) -> bool {
    return x == 0 and y == 1;
};
]=] "3:12" "error\\[E0292\\]: a comparison chain is retired")
check_rejection(mixed-chain-connectors [=[
const wrong = func(x: int) -> bool {
    return x == 1 or 2 and 3;
};
]=] "3:12" "error\\[E0292\\]: a comparison chain is retired")
check_rejection(noninteger-shift-count [=[
const wrong = func(x: int) -> int {
    return x << true;
};
]=] "3:17" "a shift count must be an integer")

check_rejection(implicit-base-constructor [=[
let Base = class (
    export let init = func(value: int) -> void {};
);
let Middle = class:Base ();
let Derived = class:Middle (
    export let init = func() -> void {
        super.init();
    };
);
]=] "8:9" "class 'Middle' needs a constructor to initialize its base")

# Float literals convert directly to their format; values that do not fit are
# compile-time errors.
check_rejection(float16-overflow "let big: float16 = 65520.0;" "2:20" "float literal is outside the range of float16")
check_rejection(float64-overflow "let big: float64 = 1e309;" "2:20" "float literal is outside the range of float64")
check_rejection(float32-underflow "let tiny: float32 = 1e-50;" "2:21" "nonzero float literal rounds to zero in float32")
check_rejection(mixed-float "let x: float32 = 1.0; let y: float64 = x;" "2:40" "expected float64, got float32")
check_rejection(float-int-mix [=[
const f = func(x: float32, n: int32) -> float32 {
    return x * n;
};
]=] "3:16" "expected float32, got int32")

check_rejection(nil-scalar "let number: int = nil;" "2:19" "nil requires an optional type")
check_rejection(construct-umbrella "let value = new class();" "2:13" "class is an umbrella type and cannot be constructed")

check_rejection(read-discard "let _ = 3; let read = _;" "2:23" "unknown name '_'")
check_rejection(missing-discard-value "let _: int;" "2:1" "requires a value initializer")
check_rejection(invalid-promotion "let.promote x = 3;" "2:4" "the dot modifier 'let[.]promote' is retired")
check_rejection(named-wildcard "let.promote time = import:Std.Time.*;" "2:20" "'import:' expressions are retired")
check_rejection(ambiguous-promoted-name [=[
import * from Std.Time.*;
let parse_time = parse;
]=] "3:18" "ambiguous promoted name 'parse'")
check_rejection(static-receiver [=[
let Record = class (
    let value = 1;
    export static const read = func -> int => value;
);
]=] "4:47" "instance member 'value' requires a receiver")
check_rejection(static-type-parameter [=[
let Record = class<T> (
    export static const read = func(value: T) -> T => value;
);
]=] "3:[1-9][0-9]*" "static member cannot use an enclosing class type parameter")
check_rejection(singleton-new "const one = singleton (); let another = new one();" "2:41" "singleton cannot be constructed")
check_rejection(singleton-destroy "const one = singleton (); destroy one;" "2:35" "singleton cannot be destroyed")

# Accessors of exported instance fields (Types.md, Accessors).
check_rejection(accessor-read-only [=[
let Ticket = class (
    export let code = "XY";
        | get: code;
);
let ticket = new Ticket();
ticket.code = "AB";
]=] "7:1" "E0510.*'code' is read-only outside its class")
check_rejection(accessor-read-only-subclass [=[
let Ticket = class (
    export let code = "XY";
        | get: code;
);
let Renewed = class:Ticket (
    export let renew = func {
        code = "AB";
    };
);
]=] "8:9" "E0510.*'code' is read-only outside its class")
check_rejection(accessor-write-only [=[
let Sink = class (
    export let level: int = 0;
        | set: level = value;
);
let sink = new Sink();
let current = sink.level;
]=] "7:15" "E0515.*'level' is write-only outside its class")
check_rejection(accessor-write-only-update [=[
let Sink = class (
    export let level: int = 0;
        | set: level = value;
);
let sink = new Sink();
sink.level--;
]=] "7:1" "E0515.*'level' is write-only outside its class")
check_rejection(accessor-not-exported [=[
let Account = class (
    let balance = 0;
        | get: balance;
);
]=] "4:9" "E0516.*accessors require an exported field")
check_rejection(accessor-static [=[
let Limits = class (
    export static let calls = 0;
        | get: calls;
);
]=] "4:9" "E0517.*a static field cannot have accessors")
check_rejection(accessor-method [=[
let Shape = class (
    export let area = func -> int => 4;
        | get: 4;
);
]=] "4:9" "E0518.*'area' is a function")
check_rejection(accessor-module [=[
let Settings = module (
    export let retries = 3;
        | get: retries;
);
]=] "4:9" "E0519.*only allowed on class fields")
check_rejection(accessor-interface [=[
let Sized = interface (
    let size = func -> int;
        | get: 0;
);
]=] "4:9" "E0518.*'size' is a function")
check_rejection(accessor-duplicate [=[
let Counter = class (
    export let count = 0;
        | set: count = value;
        | set: count = value + 1;
);
]=] "5:11" "E0520.*duplicate 'set' accessor for 'count'")
check_rejection(accessor-constant [=[
let Config = class (
    export const name = "default";
        | set: name = value;
);
]=] "4:11" "E0521.*a .const. field cannot have a setter")
check_rejection(accessor-value-field [=[
let Cell = class (
    export let value = 0;
        | set: value = value;
);
]=] "4:11" "E0522.*a field named 'value' cannot have a setter")
check_rejection(accessor-reference-field [=[
let Tracker = class (
    export let target: &int;
        | get: target;
);
]=] "4:9" "E0523.*a primitive reference field cannot have accessors")
check_rejection(accessor-reference-binding [=[
let Counter = class (
    export let count: int = 0;
        | get: count;
        | set: count = value;
);
let counter = new Counter();
let alias: &int = counter.count;
]=] "8:19" "E0524.*cannot refer to 'count', which has accessors")
check_rejection(accessor-getter-type [=[
let Counter = class (
    export let count: int = 0;
        | get: count > 0;
);
]=] "4:16" "E0403.*expected int32, got bool")
check_rejection(accessor-clause-word [=[
let Counter = class (
    export let count = 0;
        | put: count;
);
]=] "4:11" "E0202.*expected 'get' or 'set' after '[|]'")

# Host callbacks are reserved for the trusted standard library.
check_rejection(user-host-callback [=[
let Tools = module (
    let handler = func(value: int64) -> int64 {
        return value;
    } callback("user.callback", 1);
);
]=] "3:5" "host callbacks are only allowed in standard library modules")

# `last` bindings (CoreLanguage.md, "Deferred assignment"). `last` declares
# only when an identifier follows it; as a name it is a member's.
file(WRITE "${TEST_DIR}/last-accepted.nra" [=[
let Collection = class (
    export let last = func -> int => 3;
    export last first: int;
    export last size: int = 2;
    static last limit: int = 9;
    export let init = func(value: int) {
        if (value > 0) {
            first = value;
        } else {
            instance.first = 0;
        }
    };
);
let Pick = module (export let last = func(values: int[]) -> int => values[values.length - 1];);
const tail = func(values: int[]) -> int {
    let pair = [0, 0];
    pair[0] = values[0];
    pair = [1, 2];
    return pair[0];
};
const latest = func(items: Collection) -> int => items.last() + Pick.last([1, 2]);
const choose = func(flag: bool, other: bool) -> int {
    last value: int;
    if (flag && other) {
        value = 1;
    } else if (flag || other) {
        value = 2;
    } else {
        return 0;
    }
    last doubled = value * 2;
    let read = func() -> int => doubled + value;
    return read();
};
const guarded = func(flag: bool) -> int {
    last value: int;
    if (!flag) {
        trap_with_message("unreachable");
    }
    value = 1;
    while (true) {
        last step: int;
        step = value;
        if (step > 0) {
            break;
        }
    }
    return value;
};
]=])
run_success(unused check "${TEST_DIR}/last-accepted.nra")
run_success(last_ir emit-ir --no-optimize "${TEST_DIR}/last-accepted.nra")
if(NOT last_ir MATCHES "@binding[.]last[(]true[)]" OR NOT last_ir MATCHES "@binding[.]last[(]false[)]")
    message(FATAL_ERROR "Expected binding.last attributes on the `last` bindings\n${last_ir}")
endif()

check_rejection(last-twice [=[
const f = func() -> int {
    last x: int;
    x = 10;
    x = 20;
    return x;
};
]=] "5:5" "\\[E0440\\]: cannot assign twice to 'x'")
check_rejection(last-maybe-twice [=[
const f = func(flag: bool) -> int {
    last x: int;
    if (flag) {
        x = 1;
    }
    x = 2;
    return x;
};
]=] "7:5" "\\[E0440\\]: cannot assign twice to 'x'")
check_rejection(last-update [=[
const f = func() -> int {
    last x: int;
    x = 1;
    x += 1;
    return x;
};
]=] "5:5" "\\[E0440\\]: cannot assign twice to 'x'")
check_rejection(last-unassigned-read [=[
const f = func() -> int {
    last x: int;
    return x;
};
]=] "4:12" "\\[E0441\\]: 'x' is used before it is assigned")
check_rejection(last-maybe-read [=[
const f = func(flag: bool) -> int {
    last x: int;
    if (flag) {
        x = 1;
    }
    return x;
};
]=] "7:12" "\\[E0441\\]: 'x' may be used before it is assigned")
check_rejection(last-match-read [=[
const Shape = enum(Circle(int), Dot);
const f = func(shape: Shape) -> int {
    last x: int;
    match (shape) {
        Shape.Circle(r) => {
            x = r;
        },
        Shape.Dot => {
        },
    }
    return x;
};
]=] "12:12" "\\[E0441\\]: 'x' may be used before it is assigned")
check_rejection(last-short-circuit-read [=[
const f = func(flag: bool) -> bool {
    last x: bool;
    return flag && x;
};
]=] "4:20" "\\[E0441\\]")
check_rejection(last-in-loop [=[
const f = func(count: int) -> int {
    last x: int;
    while (count > 0) {
        x = count;
        break;
    }
    return 0;
};
]=] "5:9" "\\[E0442\\]: 'x' is assigned inside a loop")
check_rejection(last-early-capture [=[
const f = func() -> int {
    last x: int;
    let read = func() -> int => x;
    x = 1;
    return read();
};
]=] "4:33" "\\[E0443\\]: closure captures 'x' before it is assigned")
check_rejection(last-without-type [=[
const f = func() -> int {
    last x;
    x = 1;
    return x;
};
]=] "3:10" "\\[E0444\\]: a deferred 'last' binding needs a type")
check_rejection(last-reassigned [=[
const f = func() -> int {
    last x = 10;
    x = 20;
    return x;
};
]=] "4:5" "\\[E0401\\]: cannot assign twice to 'x'")
check_rejection(last-field-method [=[
let Box = class (
    export last size: int;
    export let init = func(initial: int) {
        size = initial;
    };
    export let grow = func {
        size = size + 1;
    };
);
]=] "8:9" "\\[E0445\\]: cannot assign to 'last' field 'size' here")
check_rejection(last-field-outside [=[
let Box = class (
    export last size: int;
    export let init = func(initial: int) {
        size = initial;
    };
);
const resize = func(box: Box) {
    box.size = 3;
};
]=] "9:5" "\\[E0445\\]")
check_rejection(last-field-skipped [=[
let Box = class (
    export last size: int;
    export let init = func(initial: int) {
        if (initial > 0) {
            size = initial;
        }
    };
);
]=] "4:16" "\\[E0446\\]: 'init' may end without assigning 'last' field 'size'")
check_rejection(last-field-overload [=[
let Box = class (
    export last size: int;
    export let init = func(initial: int) {
        size = initial;
    } or func() {
    };
);
]=] "6:10" "\\[E0446\\]")
check_rejection(last-field-early-return [=[
let Box = class (
    export last size: int;
    export let init = func(initial: int) {
        if (initial < 0) {
            return;
        }
        size = initial;
    };
);
]=] "6:13" "\\[E0446\\]: 'init' may return without assigning 'last' field 'size'")
check_rejection(last-field-no-init [=[
let Box = class (
    export last size: int;
);
]=] "3:17" "\\[E0446\\]: class 'Box' has no 'init'")
check_rejection(last-field-read-in-init [=[
let Box = class (
    export last size: int;
    export let doubled: int = 0;
    export let init = func(initial: int) {
        doubled = instance.size * 2;
        size = initial;
    };
);
]=] "6:19" "\\[E0441\\]: 'size' is used before it is assigned")
check_rejection(last-field-with-value [=[
let Box = class (
    export last size: int = 3;
    export let init = func(initial: int) {
        size = initial;
    };
);
]=] "5:9" "\\[E0401\\]: cannot assign twice to 'size'")
check_rejection(last-global-deferred "last limit: int;" "2:6" "\\[E0447\\]")
check_rejection(last-static-deferred [=[
let Counter = class (
    static last limit: int;
);
]=] "3:17" "\\[E0447\\]")
check_rejection(let-without-value-mentions-last [=[
const f = func() -> int {
    let x: int;
    return 0;
};
]=] "3:5" "\\[E0404\\]")
# Target-typed new (ObjectLifecycle.md, Target-typed new): the expected type
# must be a concrete class, and constructor errors are those of new T(...).
set(pair_class "let Pair = class (\n    export let left: int = 0;\n    export let init = func(a: int) { left = a; };\n);\n")
check_rejection(new-no-expected-type "let a = new;" "2:9" "E0420.*target-typed 'new' needs a concrete class type")
check_rejection(new-umbrella "let a: class = new;" "2:16" "E0420")
check_rejection(new-primitive "let a: int = new;" "2:14" "E0420")
check_rejection(new-type-parameter "const make = func<T>() -> T { return new; };" "2:38" "E0420")
check_rejection(new-singleton "const one = singleton (); let a: one = new;" "2:40" "E0420")
check_rejection(new-interface [=[
let Shape = interface (
    let area = func() -> int;
);
let a: Shape = new;
]=] "5:16" "E0420")
check_rejection(new-unknown-member "let a = new.left;" "2:9" "E0420")
check_rejection(new-argument-count "${pair_class}let a: Pair = new;" "6:15" "E0407.*expected 1 argument")
check_rejection(new-argument-type "${pair_class}let a: Pair = new(\"x\");" "6:19" "E0403.*expected int32, got string")
check_rejection(new-parenthesized-type "${pair_class}let a = new (Pair)(1);" "6:9" "E0435")
check_rejection(new-ambiguous-overload [=[
let A = class ( export let x: int = 0; );
let B = class ( export let y: int = 0; );
const pick = func(a: A) -> int => 1 or func(b: B) -> int => 2;
let chosen = pick(new);
]=] "5:14" "E0409.*ambiguous overload")
check_rejection(new-abstract [=[
let Shape = class (
    export let area = func() -> int;
);
let a: Shape = new;
]=] "5:16" "E0505.*cannot instantiate abstract class")
check_rejection(new-hidden-constructor [=[
let Locked = class (
    let init = func() { };
);
let a: Locked = new;
]=] "5:17" "E0507.*constructor is not exported")
check_rejection(new-in-untyped-list "let items = [new];" "2:14" "E0420")

# Typed multi-binding (Types.md, Tuples).
check_rejection(multi-binding-value-count "let (a, b) = 1, 2, 3;" "2:14" "E0436.*3 values for 2 names")
check_rejection(multi-binding-type-count "let (a, b): (int,) = 1, 2;" "2:13" "E0436.*1 type for 2 names")
check_rejection(multi-binding-annotation "let (a, b): int[] = 1, 2;" "2:13" "E0437")
check_rejection(multi-binding-element-type "let (a, b): (int, string) = 1, 2;" "2:32" "E0403.*expected string, got int32")
check_rejection(multi-binding-tuple-type "let (a, b): (int, string) = (1, 2);" "2:33" "E0403.*expected string, got int32")
check_rejection(multi-binding-names-not-in-scope [=[
const f = func() -> int {
    let (a, b) = 1, a;
    return b;
};
]=] "3:21" "E0304.*unknown name 'a'")
check_rejection(multi-binding-duplicate [=[
const f = func() -> int {
    let (a, a) = 1, 2;
    return a;
};
]=] "3:13" "E0301.*duplicate local binding 'a'")

# Anonymous classes (Types.md, Anonymous classes).
check_rejection(anonymous-distinct-occurrences [=[
let first: class (export let n: int = 0; export let get = func() -> int => n;) = new;
let second: class (export let n: int = 0; export let get = func() -> int => n;) = first;
]=] "3:83" "E0403.*expected class[(]n: int32[)]@anonymous-distinct-occurrences[.]nra:3:13, got class[(]n: int32[)]@anonymous-distinct-occurrences[.]nra:2:12")
check_rejection(anonymous-field-order [=[
let point: class (export let x: int = 0; export let label: string = "";) = new;
let swapped: class (export let label: string; export let x: int;) = point;
]=] "3:69" "E0403.*expected class[(]label: string, x: int32[)], got class[(]x: int32, label: string[)]")
check_rejection(anonymous-field-type [=[
let point: class (export let x: int = 0;) = new;
let wide: class (export let x: int64;) = point;
]=] "3:42" "E0403.*expected class[(]x: int64[)], got class[(]x: int32[)]")
check_rejection(anonymous-initializer-in-parameter "const f = func(p: class (export let x: int = 1;)) -> int => p.x;" "2:46" "E0530")
check_rejection(anonymous-initializer-in-result "const f = func() -> class (export let x: int = 1;) { return new; };" "2:48" "E0530")
check_rejection(anonymous-initializer-in-element "let items: class (export let x: int = 1;)[] = [];" "2:39" "E0530")
check_rejection(anonymous-type-parameter "const f = func<T>(v: T) -> int { let b: class (export let item: T;) = new; return 0; };" "2:65" "E0531")
check_rejection(anonymous-unexported "let p: class (let x: int = 1;) = new;" "2:19" "E0532")
check_rejection(anonymous-assignment-new [=[
let p: class (export let x: int = 1;) = new;
const reset = func() { p = new; };
]=] "3:28" "E0533")
check_rejection(anonymous-element-new "let items: class (export let x: int;)[] = [new];" "2:44" "E0533")
check_rejection(anonymous-untyped "let p: class (export let x = 1;) = new;" "2:26" "E0534")
# A `const` or `last` field, or an accessor clause, makes a body a class of its
# own: its own field initializers run, and two such bodies are distinct.
check_rejection(anonymous-const-distinct [=[
let p: class (export const x: int = 1;) = new;
let q: class (export const x: int = 1;) = p;
]=] "3:43" "E0403.*expected class[(]const x: int32[)]@anonymous-const-distinct[.]nra:3:8")
check_rejection(anonymous-last-distinct [=[
let p: class (export last x: int = 1;) = new;
let q: class (export last x: int = 1;) = p;
]=] "3:42" "E0403.*expected class[(]last x: int32[)]@anonymous-last-distinct[.]nra:3:8")
check_rejection(anonymous-const-assigned "let p: class (export const x: int = 1;) = new; let f = func() { p.x = 2; };" "2:65" "E0401")
check_rejection(anonymous-last-outside-init [=[
let p: class (
    export last id: int;
    export let init = func() {
        id = 4;
    };
) = new;
const f = func() { p.id = 3; };
]=] "8:20" "E0445")
check_rejection(anonymous-last-destructuring "const f = func() { last (a, b) = 1, 2; };" "2:20" "E0536")
file(WRITE "${TEST_DIR}/anonymous-behaviour.nra" [=[
let p: class ( export last id: int = 1; ) = new;
let limits: class (
    last hidden: int = 2;
    export const most: int = 10;
    export last least: int;
    export let init = func() {
        least = hidden;
    };
) = new;
let named: class ( export let code = "XY"; | get: code; ) = new;
let code = named.code;
let total = p.id + limits.most + limits.least;
]=])
run_success(unused check "${TEST_DIR}/anonymous-behaviour.nra")
check_rejection(anonymous-duplicate-field "let p: class (export let x: int; export let x: int;) = new;" "2:45" "E0302.*duplicate declaration of 'x'")
check_rejection(anonymous-unknown-field "let p: class (export let x: int = 1;) = new; let y = p.y;" "2:54" "E0305.*unknown or inaccessible member 'y'")
check_rejection(anonymous-arguments "let p: class (export let x: int;) = new(1);" "2:37" "E0407.*expected 0 argument")
check_rejection(anonymous-new-structural-arguments "let p = new class (export let x: int = 1;)(2);" "2:9" "E0407")
check_rejection(anonymous-unexported-method-field [=[
let p: class (
    let x: int = 1;
    export let get = func() -> int => x;
) = new;
let y = p.x;
]=] "6:9" "E0305.*unknown or inaccessible member 'x'")
check_rejection(anonymous-hidden-init [=[
let p: class (
    export let x: int = 1;
    let init = func() { };
) = new;
]=] "5:5" "E0507.*constructor is not exported")
check_rejection(anonymous-not-a-base [=[
let Tools = module ( );
let p: class : Tools (export let x: int = 1;) = new;
]=] "3:16" "E0503.*base must have the same declaration kind")
check_rejection(anonymous-umbrella-construct "let value = new class();" "2:13" "class is an umbrella type and cannot be constructed")

# The umbrella type keeps its meaning where a class body could not begin, and
# a class body with a base or interfaces is accepted in a type position.
file(WRITE "${TEST_DIR}/umbrella.nra" [=[
let Point = class ( export let x: int = 0; );
let Named = interface ( let name = func() -> string; );
let thing: class = new Point();
let tested = thing is class;
let back = thing as class;
const pick = func(c: bool, a: Point, b: class) -> class => if (c) a as class else b;
let empty: class () = new;
let derived: class : Point implements Named ( export let name = func() -> string => "d"; ) = new;
let named: class implements Named ( export let name = func() -> string => "n"; ) = new;
const generic = func<T: class>(value: T) -> T => value;
]=])
run_success(unused check "${TEST_DIR}/umbrella.nra")

# Tags (docs/lang/Tags.md).
function(run_status output status_output)
    execute_process(
        COMMAND "${NEURA}" ${ARGN}
        WORKING_DIRECTORY "${TEST_DIR}"
        RESULT_VARIABLE status
        OUTPUT_VARIABLE stdout
        ERROR_VARIABLE stderr
    )
    set("${output}" "${stdout}${stderr}" PARENT_SCOPE)
    set("${status_output}" "${status}" PARENT_SCOPE)
endfunction()

file(WRITE "${TEST_DIR}/tag-warnings.nra" [=[
let Api = module (
    .Deprecated(as_of: "0.2.0", use_instead: fresh)
    export let stale = func() -> int32 {
        return 1;
    };

    export let fresh = func() -> int32 {
        return 2;
    };

    .Experimental
    export let preview = func() -> int32 {
        return 3;
    };
);

let a: int32 = Api.stale();
let b: int32 = Api.preview();
]=])
# Warnings print on success; -Wno-<name> hides one; -Werror fails the run.
run_status(output status check --error-format=short tag-warnings.nra)
if(NOT status STREQUAL "0" OR NOT output MATCHES "tag-warnings[.]nra:17:16: warning\\[W0001\\]: function 'stale' is deprecated since 0[.]2[.]0"
   OR NOT output MATCHES "tag-warnings[.]nra:18:16: warning\\[W0002\\]")
    message(FATAL_ERROR "Expected W0001 and W0002 on a successful check (${status})\n${output}")
endif()
run_status(output status check --error-format=short -Wno-deprecated tag-warnings.nra)
if(NOT status STREQUAL "0" OR output MATCHES "W0001" OR NOT output MATCHES "W0002")
    message(FATAL_ERROR "Expected -Wno-deprecated to hide only W0001 (${status})\n${output}")
endif()
run_status(output status check --error-format=short -Wno-experimental -Wno-deprecated tag-warnings.nra)
if(NOT status STREQUAL "0" OR NOT output STREQUAL "")
    message(FATAL_ERROR "Expected no output with both warnings disabled (${status})\n${output}")
endif()
run_status(output status check --error-format=short -Werror tag-warnings.nra)
if(NOT status STREQUAL "1" OR NOT output MATCHES "error\\[W0001\\]" OR NOT output MATCHES "error\\[W0002\\]")
    message(FATAL_ERROR "Expected -Werror to fail with both warnings as errors (${status})\n${output}")
endif()
# --fix applies the machine-applicable replacement and the tag spelling.
file(WRITE "${TEST_DIR}/tag-fix.nra" [=[
let Api = module (
    .Depricated(use_instead: fresh)
    export let stale = func() -> int32 {
        return 1;
    };

    export let fresh = func() -> int32 {
        return 2;
    };
);

let a: int32 = Api.stale();
]=])
run_success(unused check --fix tag-fix.nra)
file(READ "${TEST_DIR}/tag-fix.nra" fixed)
if(NOT fixed MATCHES "[.]Deprecated[(]use_instead: fresh[)]" OR NOT fixed MATCHES "let a: int32 = Api[.]fresh[(][)];")
    message(FATAL_ERROR "check --fix did not fix the tag and the deprecated use\n${fixed}")
endif()

# Tag validation: each rule's code at its span.
check_rejection(tag-unknown ".Depricated\nconst f = func() -> int32 {\n    return 1;\n};" "2:2" "unknown tag .Depricated")
check_rejection(tag-target ".Inline\nlet Shape = class ();" "2:2" ".Inline does not apply to a class")
check_rejection(tag-variant-target "const Color = enum (\n    .Final Red\n);" "3:6" "error\\[E0234\\]: the tag '.Final' is retired")
check_rejection(tag-parameter-target "const f = func(.Deprecated value: int32) -> int32 {\n    return value;\n};" "2:17" ".Deprecated does not apply to a parameter")
check_rejection(tag-local-target "const f = func() -> int32 {\n    .Stable\n    let value: int32 = 1;\n    return value;\n};" "3:6" ".Stable does not apply to a local binding")
check_rejection(tag-lambda-parameter "const f = func() -> int32 {\n    let g = func(.Unit(1) value: int32) -> int32 {\n        return value;\n    };\n    return g(1);\n};" "3:24" ".Unit expects a string")
check_rejection(tag-too-many ".Since(\"0.1.0\", \"0.2.0\")\nlet x: int32 = 1;" "2:17" ".Since takes 1 argument")
check_rejection(tag-no-arguments ".Stable(true)\nlet x: int32 = 1;" "2:9" ".Stable takes no arguments")
check_rejection(tag-list ".Since([\"0.1.0\"])\nlet x: int32 = 1;" "2:8" "found a list")
check_rejection(tag-integer-range ".Unit(\"ms\")\n.Range(min: 0, max: 99999999999999999999)\nlet x: int32 = 1;" "3:21" "does not fit in 64 bits")
check_rejection(tag-reserved-memoize ".Memoize\nconst f = func() -> int32 {\n    return 1;\n};" "2:1" ".Memoize is reserved")
check_rejection(tag-reserved-checked "let C = class (\n    .Isolated\n    export let f = func() -> int32 {\n        return 1;\n    };\n);" "3:5" ".Isolated is reserved")
# The checked tags (Tags.md): each rule's code at its span.
check_rejection(tag-immutable-target "let C = class (\n    .Immutable\n    let x: int32 = 0;\n);" "3:6" ".Immutable does not apply to a field")
check_rejection(tag-pure-global "let total: int32 = 0;\n.Pure\nconst f = func() -> int32 {\n    return total;\n};" "3:1" "error\\[E0917\\]: .Pure function 'f' is not pure: it reads the reassignable binding 'total'")
check_rejection(tag-pure-host "import Std.Io.Console as console;\n.Pure\nconst f = func() {\n    console.print_line(\"x\");\n};" "3:1" "error\\[E0917\\]: .Pure function 'f' is not pure: it reaches '[a-z_]+', which makes the host request neura[.]console")
check_rejection(tag-pure-closure ".Pure\nconst f = func(g: func(int32) -> int32) -> int32 {\n    return g(1);\n};" "2:1" "E0917.*calls a function value")
# A kernel writes the list it receives for a writable view or a state, so a
# #Pure function may pass it only a list it allocated (docs/lang/Tags.md).
check_rejection(tag-pure-kernel-write "import Std.Collections.Sorting as sorting;\n.Pure\nconst f = func(items: List<int64>) -> int64 {\n    sorting.sort_ascending(items);\n    return items[0];\n};" "3:1" "E0917.*it reaches 'sort_ascending', which passes a list it did not allocate to the kernel neura[.]sort[.]i64, which writes it")
check_rejection(tag-pure-kernel-state "import Std.Digest.Sha256 as sha;\n.Pure\nconst feed = func(hasher: sha.Sha256, data: List<uint8>) -> int {\n    hasher.update(data);\n    return 0;\n};" "3:1" "E0917.*it reaches 'update', which passes a list it did not allocate to the kernel neura[.]digest[.]sha256_update")
# A callee that writes only its parameter's objects keeps a caller pure that
# passes it objects of its own, and makes impure one that passes its own
# parameter or a value stored into one of its objects.
file(WRITE "${TEST_DIR}/tag-pure-fresh.nra" [=[
import Std.Collections.Sorting as sorting;

let Box = class (
    export let items: List<int64> = new;
);

const fill = func(box: Box, value: int64) {
    box.items.append(value);
};

.Pure
const smallest = func(a: int64, b: int64) -> int64 {
    let items: List<int64> = new([a, b]);
    sorting.sort_ascending(items);
    return items[0];
};

.Pure
const filled = func(value: int64) -> int64 {
    let box = new Box();
    fill(box, value);
    fill(box, value);
    return box.items.length as int64;
};
]=])
run_success(unused check tag-pure-fresh.nra)
check_rejection(tag-pure-helper-write "let Box = class (\n    export let items: List<int64> = new;\n);\nconst fill = func(box: Box, value: int64) {\n    box.items.append(value);\n};\n.Pure\nconst f = func(box: Box) -> int64 {\n    fill(box, 1);\n    return 0;\n};" "8:1" "E0917.*it reaches 'fill', which changes a list it did not allocate")
check_rejection(tag-pure-stored-argument "let Box = class (\n    export let inner: List<int64> = new;\n);\n.Pure\nconst f = func(items: List<int64>) -> int64 {\n    let box = new Box();\n    box.inner = items;\n    box.inner.append(1);\n    return 0;\n};" "5:1" "E0917.*changes a list it did not allocate")
# #Pure on a generic function holds for each specialization, which is checked
# when the program is built: a call through a type parameter reaches the type
# argument's member.
file(WRITE "${TEST_DIR}/tag-pure-generic.nra" [=[
import Std.Program as program;

let counter: int64 = 0;

let Box = class (
    export override let to_string = func -> string {
        counter = counter + 1;
        return "box";
    };
);

let Lib = module (
    .Pure
    export let text = func<T>(item: T) -> string {
        return item.to_string();
    };
);

let Main = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let plain = Lib.text<int32>(3);
        let boxed = Lib.text<Box>(new Box());
        return program.ExitCode.Ok;
    };
);
]=])
foreach(command IN ITEMS check build)
    set(arguments ${command} tag-pure-generic.nra)
    if(command STREQUAL "build")
        list(APPEND arguments -o tag-pure-generic.nvr)
    endif()
    run_status(output status ${arguments})
    if(status STREQUAL "0" OR NOT output MATCHES "error\\[E0917\\]: .Pure function 'text<Box>' is not pure: it reaches 'to_string', which assigns the binding 'counter'"
       OR NOT output MATCHES "tag-pure-generic[.]nra:13:5" OR NOT output MATCHES "in the specialization 'text<Box>'")
        message(FATAL_ERROR "Expected ${command} to reject the specialization text<Box>\n${output}")
    endif()
endforeach()
file(WRITE "${TEST_DIR}/tag-pure-generic-pure.nra" [=[
import Std.Program as program;

let Lib = module (
    .Pure
    export let text = func<T>(item: T) -> string {
        return item.to_string();
    };
);

let Main = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let plain = Lib.text<int32>(3);
        let pair = Lib.text<(int32, string)>((1, "a"));
        return program.ExitCode.Ok;
    };
);
]=])
run_success(unused build tag-pure-generic-pure.nra -o tag-pure-generic-pure.nvr)
check_rejection(tag-immutable-let ".Immutable\nlet P = class (\n    export let x: int32 = 0;\n);" "4:16" "error\\[E0918\\]")
check_rejection(tag-immutable-list ".Immutable\nlet P = class (\n    export const xs: int32[] = [1];\n);" "4:18" "error\\[E0919\\]")
# Components030 case 26: a FrozenList of StringBuilder (E0580); case 29: a UI
# state given to a spawned task (E0602).
check_rejection(frozen-string-builder "import Std.Collections.Frozen as frozen;\nimport Std.Core.StringBuilder as builder;\nlet parts = frozen.empty<builder.StringBuilder>();" "4:26" "error\\[E0580\\]: type StringBuilder is not deeply immutable")
check_rejection(spawned-ui-state "import Std.Ui as ui;\nconst read = func(state: ui.State<int32>) -> int32 => state.get();\nconst start = func() -> int32 {\n    let state = new ui.State<int32>(1);\n    scope {\n        let task = spawn read(state);\n        return task.join();\n    }\n};" "7:31" "error\\[E0602\\]")
check_rejection(tag-immutable-base "let B = class (\n    export let x: int32 = 0;\n);\n.Immutable\nlet P = class:B ();" "5:1" "error\\[E0920\\]: .Immutable class 'P' extends 'B'")
check_rejection(tag-synchronized-interface "let I = interface (\n    synchronized let f = func() -> int32;\n);" "3:5" "error\\[E0921\\].*interface method")
check_rejection(tag-synchronized-static "let C = class (\n    export static synchronized let f = func() -> int32 {\n        return 1;\n    };\n);" "3:19" "error\\[E0274\\]: 'synchronized' does not combine with 'static'")
check_rejection(tag-thread-safe-class ".ThreadSafe\nlet C = class (\n    export let x: int32 = 0;\n);" "2:1" "error\\[E0609\\]: .ThreadSafe class 'C' cannot be shared between tasks")
check_rejection(tag-not-thread-safe-class ".NotThreadSafe\nlet P = class (\n    export const x: int32 = 0;\n);\nconst use = func(p: P) {};\nconst run = func() {\n    scope {\n        spawn use(new P());\n    }\n};" "9:19" "error\\[E0602\\]: a value of type P is not transferable")
# #NotThreadSafe on a class keeps its instances in one task: it cannot be
# #Immutable or #Synchronized (E0907), and no class that extends it can be
# #ThreadSafe (E0610).
check_rejection(tag-not-thread-safe-immutable ".NotThreadSafe\n.Immutable\nlet P = class (\n    export const x: int32 = 0;\n);" "3:1" "error\\[E0907\\]: .Immutable conflicts with .NotThreadSafe")
check_rejection(tag-not-thread-safe-synchronized ".NotThreadSafe\nsynchronized let P = class (\n    let x: int32 = 0;\n);" "3:1" "error\\[E0907\\]: 'synchronized' conflicts with .NotThreadSafe")
check_rejection(tag-not-thread-safe-subclass ".NotThreadSafe\nlet B = class (\n    export let x: int32 = 0;\n);\n.ThreadSafe\nlet C = class:B ();" "6:1" "error\\[E0610\\]: class 'C' is .NotThreadSafe and cannot be .ThreadSafe")
check_rejection(tag-not-thread-safe-monitor-base "synchronized let Counter = class (\n    let n: int32 = 0;\n    export let bump = func() -> int32 {\n        n = n + 1;\n        return n;\n    };\n);\n.NotThreadSafe\nlet Local = class:Counter ();" "2:1" "error\\[E0610\\]: class 'Local' is .NotThreadSafe and cannot be a monitor: method 'bump' is 'synchronized'")
# A task may allocate and use an instance of a #NotThreadSafe class of its
# own, and the task that runs main may call a #NotThreadSafe function in a
# program that spawns other tasks: only what a spawned call or a parallel
# worker can reach is restricted.
file(WRITE "${TEST_DIR}/tag-not-thread-safe-own.nra" [=[
import Std.Io.Console as console;
import Std.Program as program;

.NotThreadSafe
let Bag = class (
    let count: int64 = 0;

    export let add = func(amount: int64) -> int64 {
        count = count + amount;
        return count;
    };
);

.NotThreadSafe
const report = func(value: int64) {
    console.print_line(value.to_string());
};

const work = func(n: int64) -> int64 {
    let bag = new Bag();
    bag.add(n);
    return bag.add(n);
};

let Main = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let mine = new Bag();
        mine.add(1);
        scope {
            let task = spawn work(3);
            report(task.join());
        }
        report(mine.add(1));
        return program.ExitCode.Ok;
    };
);
]=])
run_success(unused build tag-not-thread-safe-own.nra -o tag-not-thread-safe-own.nvr)
run_success(own_output run tag-not-thread-safe-own.nvr)
if(NOT own_output STREQUAL "6\n2\n")
    message(FATAL_ERROR "Unexpected output of tag-not-thread-safe-own.nvr: ${own_output}")
endif()
check_rejection(tag-final-sealed "sealed const C = class ();" "2:1" "error\\[E0907\\]: 'sealed' conflicts with 'const'")
# The retired 'law.invariant' (E0273); its fix gives 'invariant law', which
# is deferred (E1421), so it has no UI test with a fixed source.
# A 'const' interface method, which has a body (a 'const' requirement without
# one is E0583), implemented with 'override': E0913 at the name and E0591 at
# the word, both reported (the fixed source still has E0913).
check_rejection(interface-final-word "let Shape = interface (\n    const area = func() -> int => 0;\n);\nlet Square = class implements Shape (\n    export override let area = func() -> int => 4;\n);" "6:25" "error\\[E0913\\]: method 'area' implements a method declared 'const'")
check_rejection(interface-final-word-override "let Shape = interface (\n    const area = func() -> int => 0;\n);\nlet Square = class implements Shape (\n    export override let area = func() -> int => 4;\n);" "6:12" "error\\[E0591\\]: 'area' overrides nothing")
check_rejection(retired-law-invariant "let C = class (\n    let Ready = law.invariant (\n        holds: true;\n    );\n);" "3:17" "error\\[E0273\\]: the dot modifier 'law.invariant' is retired; write 'invariant law'")
check_rejection(tag-hot-cold ".Hot\n.Cold\nconst f = func() -> int32 {\n    return 1;\n};" "3:1" ".Cold conflicts with .Hot")
check_rejection(tag-discard-name ".Stable\nlet _ = 3;" "2:1" "tags cannot apply to '_'")
check_rejection(tag-end-of-file "let x: int32 = 1;\n.Stable" "3:8" "expected a declaration after tags")
check_rejection(tag-deny-code "let Api = module (\n    .Deprecated\n    export let old = func() -> int32 {\n        return 1;\n    };\n);\n.Deny(W0001)\nlet x: int32 = Api.old();" "9:16" "'old' is deprecated")
# A sealed type at the top of a file may be extended anywhere in the file.
file(WRITE "${TEST_DIR}/tag-sealed-file.nra" "sealed let Base = class ();\nlet Holder = module (\n    export let Inner = class:Base ();\n);\n")
run_success(unused check tag-sealed-file.nra)
# A tag on an or-func group applies to every branch.
file(WRITE "${TEST_DIR}/tag-overloads.nra" [=[
let Convert = module (
    .Deprecated
    export let show = func(value: int32) -> string {
        return value.to_string();
    } or func(value: bool) -> string {
        return value.to_string();
    };
);
let a: string = Convert.show(1);
let b: string = Convert.show(true);
]=])
run_status(output status check --error-format=short tag-overloads.nra)
string(REGEX MATCHALL "warning\\[W0001\\]" overload_warnings "${output}")
list(LENGTH overload_warnings overload_count)
if(NOT status STREQUAL "0" OR NOT overload_count EQUAL 2)
    message(FATAL_ERROR "Expected a W0001 for each call of a deprecated overload group (${status})\n${output}")
endif()

# #Internal: usable from the declaring file's directory and below, not from
# a parent directory.
file(MAKE_DIRECTORY "${TEST_DIR}/tag-library/acme")
file(WRITE "${TEST_DIR}/tag-library/acme/core.nra" [=[
let Core = module (
    .Internal
    export let raw = func() -> int32 {
        return 1;
    };
    export let cooked = func() -> int32 {
        return raw() + 1;
    };
);
]=])
file(WRITE "${TEST_DIR}/tag-library/acme/report.nra" [=[
import Acme.Core as core;
let Report = module (
    export let total = func() -> int32 {
        return core.raw() + core.cooked();
    };
);
]=])
file(WRITE "${TEST_DIR}/tag-library/app.nra" [=[
import Acme.Report as report;
import Acme.Core as core;
let total: int32 = report.total() + core.cooked();
]=])
run_success(unused check -I tag-library tag-library/acme/report.nra)
run_success(unused check -I tag-library tag-library/app.nra)
file(APPEND "${TEST_DIR}/tag-library/app.nra" "let raw: int32 = core.raw();\n")
run_status(output status check --error-format=short -I tag-library tag-library/app.nra)
if(NOT status STREQUAL "1" OR NOT output MATCHES "app[.]nra:4:18: error\\[E0911\\]: function 'raw' is internal to its library")
    message(FATAL_ERROR "Expected E0911 for a use from outside the library (${status})\n${output}")
endif()

# The catalogue and the explain pages of warnings.
run_success(catalogue tags)
if(NOT catalogue MATCHES "[.]Deprecated[(]as_of: string = \"\", use_instead: name = \"\", reason: string = \"\"[)]"
   OR NOT catalogue MATCHES "status:  reserved" OR NOT catalogue MATCHES "[0-9]+ tags: [0-9]+ implemented")
    message(FATAL_ERROR "neura tags did not print the catalogue\n${catalogue}")
endif()
run_success(one_tag tags Final)
if(NOT one_tag MATCHES "^[.]Final\n    status:  implemented" OR NOT one_tag MATCHES "applies to classes and methods")
    message(FATAL_ERROR "neura tags Final did not print the entry\n${one_tag}")
endif()
run_status(output status tags Depricated)
if(NOT status STREQUAL "1" OR NOT output MATCHES "did you mean Deprecated")
    message(FATAL_ERROR "Expected neura tags to reject an unknown tag with a suggestion (${status})\n${output}")
endif()
run_success(page explain deprecated)
run_success(code_page explain W0001)
if(NOT page MATCHES "^# W0001: use of a deprecated declaration" OR NOT page STREQUAL code_page)
    message(FATAL_ERROR "neura explain did not print the W0001 page by name and by code\n${page}")
endif()

# A tag persists in the NeuraIR as the `tag` attribute and survives a .nir
# round trip; inline.directive follows #Inline(always: true) and #NoInline.
file(WRITE "${TEST_DIR}/tag-ir.nra" [=[
let Lib = module (
    .[Deprecated(as_of: "0.2.0"), Since("0.1.0")]
    export let old = func() -> int32 {
        return 1;
    };
    .Inline(always: true)
    export let small = func(value: int32) -> bool {
        return value > 0;
    };
    .NoInline
    export let kept = func(value: int32) -> bool {
        return value < 0;
    };
);
]=])
run_success(listing emit-ir --no-optimize tag-ir.nra)
if(NOT listing MATCHES "function \"old\"[^\n]*@tag[(]\\[1u, \"Deprecated\", \\[\\[\"as_of\", \"0[.]2[.]0\"\\]\\]"
   OR NOT listing MATCHES "@tag[(]\\[5u, \"Since\""
   OR NOT listing MATCHES "function \"small\"[^\n]*@inline[.]directive[(]1u[)]"
   OR NOT listing MATCHES "function \"kept\"[^\n]*@inline[.]directive[(]2u[)]")
    message(FATAL_ERROR "Expected tag and inline.directive attributes in the listing\n${listing}")
endif()
run_success(unused emit-ir tag-ir.nra -o tag-ir.nir)
run_success(round_trip emit-ir --no-optimize tag-ir.nir)
string(REGEX MATCHALL "@tag[(][^\n]*" source_tags "${listing}")
string(REGEX MATCHALL "@tag[(][^\n]*" artifact_tags "${round_trip}")
if(NOT source_tags OR NOT source_tags STREQUAL artifact_tags)
    message(FATAL_ERROR "The tags differ after a .nir round trip\n${listing}\n---\n${round_trip}")
endif()
# The catalogue in docs/lang/Tags.md lists every registered tag.
file(READ "${SOURCE_DIR}/docs/lang/Tags.md" tags_page)
string(REGEX MATCHALL "\n[.][A-Za-z]+" registered_tags "\n${catalogue}")
list(LENGTH registered_tags registered_count)
if(registered_count LESS 60)
    message(FATAL_ERROR "Expected at least 60 tags in neura tags, found ${registered_count}")
endif()
foreach(tag IN LISTS registered_tags)
    string(STRIP "${tag}" tag)
    string(FIND "${tags_page}" "| `${tag}" position)
    if(position EQUAL -1)
        message(FATAL_ERROR "docs/lang/Tags.md does not list ${tag}")
    endif()
endforeach()
# -W and -Wno- take the name of a warning.
run_status(output status check -Wdepricated tag-warnings.nra)
if(NOT status STREQUAL "1" OR NOT output MATCHES "unknown warning 'depricated'; did you mean deprecated[?]")
    message(FATAL_ERROR "Expected -Wdepricated to be rejected with a suggestion (${status})\n${output}")
endif()
# The accessors' setter-never-stores warning (W0005) is a named warning like
# the others: -W and -Wno- take its name, and explain takes name or code.
file(WRITE "${TEST_DIR}/setter-warning.nra" [=[
let Gauge = class (
    export let level: int32 = 0;
        | get: level;
        | set: {
            let ignored = value;
        };
);
]=])
run_status(output status check --error-format=short -Wsetter-never-stores setter-warning.nra)
if(NOT status STREQUAL "0" OR NOT output MATCHES "setter-warning[.]nra:4:11: warning\\[W0005\\]: the setter of 'level' never stores 'level'")
    message(FATAL_ERROR "Expected W0005 under -Wsetter-never-stores (${status})\n${output}")
endif()
run_status(output status check --error-format=short -Wno-setter-never-stores setter-warning.nra)
if(NOT status STREQUAL "0" OR NOT output STREQUAL "")
    message(FATAL_ERROR "Expected -Wno-setter-never-stores to hide W0005 (${status})\n${output}")
endif()
run_success(setter_page explain setter-never-stores)
run_success(setter_code_page explain W0005)
if(NOT setter_page MATCHES "^# W0005: setter that never stores its field" OR NOT setter_page STREQUAL setter_code_page)
    message(FATAL_ERROR "neura explain did not print the W0005 page by name and by code\n${setter_page}")
endif()

# Line endings (W08): source text is read with each CR LF as LF, so a program
# checked out with CR LF line endings builds the same image, runs the same,
# and reports the same diagnostics, at the same lines, columns and byte
# offsets, as its LF original. file(CONFIGURE) writes the line endings it is
# given on every host (file(WRITE) writes CR LF on Windows).
set(line_endings_program [=[
/// Prints a sum whose expression spans lines.
import Std.Io.Console as console;
import Std.Program as program;

// The text of a stylesheet, line breaks included, is part of the image.
const sheet = css {
    .total {
        color: red;
    }
};

let Main = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        // A comment on a line of its own.
        let total = 1 +
            2;
        console.print_line("total " + total.to_string());
        return program.ExitCode.Ok;
    };
);
]=])
set(line_endings_rejected [=[
/// Names a count.
const label = func(count: int32) -> string {

    let text: string = count;
    return text;
};
]=])
foreach(style IN ITEMS LF CRLF)
    string(TOLOWER "${style}" name)
    set(dir "${TEST_DIR}/line-endings-${name}")
    file(MAKE_DIRECTORY "${dir}")
    file(CONFIGURE OUTPUT "${dir}/program.nra" CONTENT "${line_endings_program}" @ONLY NEWLINE_STYLE ${style})
    file(CONFIGURE OUTPUT "${dir}/rejected.nra" CONTENT "${line_endings_rejected}" @ONLY NEWLINE_STYLE ${style})
    file(READ "${dir}/program.nra" bytes HEX)
    string(FIND "${bytes}" "0d0a" crlf_at)
    if((style STREQUAL "CRLF" AND crlf_at EQUAL -1) OR (style STREQUAL "LF" AND NOT crlf_at EQUAL -1))
        message(FATAL_ERROR "line-endings-${name}/program.nra does not have ${style} line endings")
    endif()
    execute_process(COMMAND "${NEURA}" build program.nra -o program.nvr WORKING_DIRECTORY "${dir}"
        RESULT_VARIABLE status ERROR_VARIABLE stderr)
    if(NOT status STREQUAL "0")
        message(FATAL_ERROR "neura build of the ${style} program failed (${status})\n${stderr}")
    endif()
    file(SHA256 "${dir}/program.nvr" image_${name})
    execute_process(COMMAND "${NEURA}" run program.nvr WORKING_DIRECTORY "${dir}"
        RESULT_VARIABLE status OUTPUT_VARIABLE output_${name} ERROR_VARIABLE stderr)
    if(NOT status STREQUAL "0" OR NOT output_${name} STREQUAL "total 3\n")
        message(FATAL_ERROR "The ${style} program printed '${output_${name}}' (${status})\n${stderr}")
    endif()
    foreach(format IN ITEMS human json)
        execute_process(COMMAND "${CMAKE_COMMAND}" -E env COLUMNS=100
            "${NEURA}" check --error-format=${format} --color=never rejected.nra WORKING_DIRECTORY "${dir}"
            RESULT_VARIABLE status OUTPUT_VARIABLE stdout ERROR_VARIABLE diagnostics)
        if(status STREQUAL "0")
            message(FATAL_ERROR "neura check accepted the ${style} rejected.nra\n${diagnostics}")
        endif()
        # The two programs differ only in their directory.
        string(REGEX REPLACE "[^\"\n ]*line-endings-${name}/" "" ${format}_${name} "${stdout}${diagnostics}")
    endforeach()
    if(NOT human_${name} MATCHES "rejected[.]nra:4:")
        message(FATAL_ERROR "Expected the ${style} rejected.nra to be rejected at line 4\n${human_${name}}")
    endif()
endforeach()
if(NOT image_lf STREQUAL image_crlf)
    message(FATAL_ERROR "The CR LF program built another image than its LF original")
endif()
if(NOT human_lf STREQUAL human_crlf)
    message(FATAL_ERROR "The CR LF program's diagnostics differ from its LF original's\n"
        "LF:\n${human_lf}\nCR LF:\n${human_crlf}")
endif()
if(NOT json_lf STREQUAL json_crlf)
    message(FATAL_ERROR "The CR LF program's diagnostics (JSON) differ from its LF original's\n"
        "LF:\n${json_lf}\nCR LF:\n${json_crlf}")
endif()

# The C runtime's declaration files on Windows (ForeignInterop.md, C imports):
# the Universal C Runtime declares much of string.h in corecrt_*.h files, and
# the Visual C++ runtime memcpy, memset, memcmp and strchr in
# vcruntime_string.h. Each counts as part of the standard header that includes
# it, like an underscore header; vcruntime.h itself, which every standard
# header includes, does not.
if(CMAKE_HOST_WIN32)
    file(WRITE "${TEST_DIR}/vcruntime-string.nra" [=[
import c("string.h") as cstr;

const copy = func(target: string, source: string) -> void {
    cstr.memset(nil, 0, 0);
    cstr.memcpy(nil, nil, 0);
    cstr.memcmp(nil, nil, 0);
    cstr.strchr(target, 0);
    cstr.strlen(source);
    cstr.strcmp(target, source);
};
]=])
    run_success(unused check vcruntime-string.nra)
    file(WRITE "${TEST_DIR}/vcruntime-header.nra" [=[
import c("string.h") as cstr;

const cookie = func() -> void {
    cstr.__security_init_cookie();
};
]=])
    execute_process(COMMAND "${NEURA}" check --color=never vcruntime-header.nra WORKING_DIRECTORY "${TEST_DIR}"
        RESULT_VARIABLE status OUTPUT_VARIABLE stdout ERROR_VARIABLE stderr)
    if(status STREQUAL "0" OR NOT stderr MATCHES "error[[]E0305[]]" OR NOT stderr MATCHES "vcruntime-header[.]nra:4:5"
       OR NOT stderr MATCHES "the C declaration '__security_init_cookie' was not imported: it is declared in vcruntime[.]h, not in the imported header string[.]h")
        message(FATAL_ERROR "Expected E0305 for vcruntime.h's __security_init_cookie (${status})\n${stderr}")
    endif()
    # The Universal C Runtime defines the printf and scanf families inline
    # and does not export them, so stdio.h cannot provide them; the note says
    # why.
    file(WRITE "${TEST_DIR}/ucrt-printf.nra" [=[
import c("stdio.h") as cio;

const greet = func() -> void {
    cio.printf("hello\n");
};
]=])
    execute_process(COMMAND "${NEURA}" check --color=never ucrt-printf.nra WORKING_DIRECTORY "${TEST_DIR}"
        RESULT_VARIABLE status OUTPUT_VARIABLE stdout ERROR_VARIABLE stderr)
    if(status STREQUAL "0" OR NOT stderr MATCHES "error[[]E0305[]]" OR NOT stderr MATCHES "ucrt-printf[.]nra:4:5"
       OR NOT stderr MATCHES "the C declaration 'printf' was not imported: it is a variadic inline function of the Universal C Runtime, which does not export it; use Std[.]Io")
        message(FATAL_ERROR "Expected E0305 for the UCRT's inline printf (${status})\n${stderr}")
    endif()
endif()
