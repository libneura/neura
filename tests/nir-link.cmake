file(REMOVE_RECURSE "${TEST_DIR}")
file(MAKE_DIRECTORY "${TEST_DIR}/source" "${TEST_DIR}/artifacts")
set(source "${TEST_DIR}/source")
set(artifacts "${TEST_DIR}/artifacts")

function(neura)
    execute_process(COMMAND "${NEURA}" ${ARGN}
        RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
    if(NOT status STREQUAL "0")
        message(FATAL_ERROR "${ARGN} failed (${status})\n${error}")
    endif()
    set(output "${output}" PARENT_SCOPE)
endfunction()

function(reject diagnostic)
    # The short form is the stable one-line form (Tooling.md, Diagnostics).
    execute_process(COMMAND "${NEURA}" ${ARGN} --error-format=short
        RESULT_VARIABLE status ERROR_VARIABLE error)
    if(NOT status STREQUAL "1" OR NOT error MATCHES "${diagnostic}")
        message(FATAL_ERROR "expected ${diagnostic} from ${ARGN}, got (${status})\n${error}")
    endif()
endfunction()

file(WRITE "${source}/shared.nra" [=[
import { Convertible } from Std.Core.Convertible;
import Std.Io.Console as console;
console.print_line("shared startup");

let Shared = module (
    let initial = func -> int {
        console.print_line("static startup");
        return 3;
    };

    export let Label = interface (
        let label = func -> string;
    );

    export let Counter = class implements Label, Convertible<int> (
        export static const Scale: int = 2 * 3;
        export static let offset: int = initial();
        let value: int = 0;

        export let init = func(seed: int) {
            value = seed;
        } or func(seed: string) {
            value = seed.byte_length;
        };

        export let label = func -> string => value.to_string();
        export let pin = func -> &int => &value;
        export let convert = func -> int => value;
    );

    export const single = singleton (
        export let value: int = 7;
    );

    export let count = func(items: ...int) -> int => items.length;
    export let count_any = func(items: ...) -> int => items.length;
    export let identity = func<T>(value: T) -> T => value;
);
]=])
file(WRITE "${source}/first.nra" [=[
import Shared as shared;
let First = module (
    export let make = func(seed: int) -> shared.Counter => new shared.Counter(seed)
        or func(seed: string) -> shared.Counter => new shared.Counter(seed);
    export let identity = func<T>(value: T) -> T => shared.identity<T>(value);
);
]=])
file(WRITE "${source}/second.nra" [=[
import Shared as shared;
let Second = module (
    export let take = func(value: shared.Counter) -> string => value.label();
    export let imported_label = func(value: shared.Label) -> string => value.label();
    export let read_offset = func -> int => shared.Counter.offset;
);
]=])
neura(emit-ir "${source}/first.nra" -o "${artifacts}/first.nir")
neura(emit-ir "${source}/second.nra" -o "${artifacts}/second.nir")
neura(emit-ir "${source}/shared.nra" -o "${artifacts}/shared.nir")

file(WRITE "${artifacts}/app.nra" [=[
import "first.nir".First as first;
import Second as second;
import "shared.nir" as shared;
import "./first.nir" as same_first;
import Std.Io.Console as console;
import Std.Program as program;

let Derived = class:shared.Counter (
    export let init = func(seed: string) {
        super.init(seed);
    };
);

const print = func(value: int) {
    console.print_line(value.to_string());
};

let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        print(shared.Counter.Scale);
        console.print_line(second.take(first.make(4)));
        console.print_line(second.take(same_first.make("hello")));
        console.print_line(second.imported_label(new Derived("yes")));
        print(first.make(8) as int);
        print(shared.single.value);
        print(shared.count(1, 2, 3));
        print(shared.count_any("s", 4));
        print(first.identity<int>(9));
        print(second.read_offset());
        let retained: &int = first.make(12).pin();
        retained += 1;
        print(retained);
        return program.ExitCode.Ok;
    };
);
]=])
set(expected "shared startup\n6\nstatic startup\n4\n5\n3\n8\n7\n3\n2\n9\n3\n13\n")
foreach(mode IN ITEMS optimized plain)
    set(flags)
    if(mode STREQUAL "plain")
        set(flags --no-optimize)
    endif()
    neura(build ${flags} "${artifacts}/app.nra" -o "${TEST_DIR}/${mode}.nvr")
    neura(run "${TEST_DIR}/${mode}.nvr")
    if(NOT output STREQUAL expected)
        message(FATAL_ERROR "${mode} linked run produced:\n${output}")
    endif()
endforeach()
neura(emit-ir "${artifacts}/app.nra" -o "${TEST_DIR}/combined.nir")
file(RENAME "${artifacts}/first.nir" "${artifacts}/first-hidden.nir")
neura(build "${TEST_DIR}/combined.nir" -o "${TEST_DIR}/round-trip.nvr")
file(SHA256 "${TEST_DIR}/optimized.nvr" original)
file(SHA256 "${TEST_DIR}/round-trip.nvr" rebuilt)
if(NOT original STREQUAL rebuilt)
    message(FATAL_ERROR "linked IR round trip changed the executable")
endif()
file(RENAME "${artifacts}/first-hidden.nir" "${artifacts}/first.nir")

file(WRITE "${artifacts}/bridge.nra" [=[
import "first.nir" as first;
let Bridge = module (
    export let wrapped = func -> int => first.make(11) as int;
);
]=])
neura(emit-ir "${artifacts}/bridge.nra" -o "${artifacts}/bridge.nir")
file(WRITE "${artifacts}/bridge-app.nra" [=[
import "bridge.nir" as bridge;
import "shared.nir" as shared;
import Std.Io.Console as console;
import Std.Program as program;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        console.print_line(bridge.wrapped().to_string());
        console.print_line(shared.single.value.to_string());
        return program.ExitCode.Ok;
    };
);
]=])
file(RENAME "${artifacts}/first.nir" "${artifacts}/first-hidden.nir")
neura(build "${artifacts}/bridge-app.nra" -o "${TEST_DIR}/bridge.nvr")
neura(run "${TEST_DIR}/bridge.nvr")
if(NOT output STREQUAL "shared startup\nstatic startup\n11\n7\n")
    message(FATAL_ERROR "transitive linked run produced:\n${output}")
endif()
file(RENAME "${artifacts}/first-hidden.nir" "${artifacts}/first.nir")

file(WRITE "${source}/plain.nra" [=[
let Plain = module (
    export let Object = class ();
);
]=])
neura(emit-ir "${source}/plain.nra" -o "${artifacts}/plain.nir")
file(WRITE "${artifacts}/plain-app.nra" [=[
import "plain.nir" as plain;
let value: class = new plain.Object();
let text = value.to_string();
]=])
neura(check "${artifacts}/plain-app.nra")

# Defaults and labels across a prebuilt module (docs/design/Calls030.md): a
# caller inserts the default recorded in the module's .nir, names its
# parameters, and the program built through .nir is the program built from
# source.
file(WRITE "${source}/defaults.nra" [=[
let Defaults = module (
    export const Mode = enum (Fast, Careful);
    export let schedule = func(job: string, retries: int = 3, mode: Mode = Mode.Careful, ratio: float32 = 0.5) -> string {
        return job + " " + retries.to_string() + " " + (mode as int).to_string() + " " + ratio.to_string();
    };
);
]=])
neura(emit-ir "${source}/defaults.nra" -o "${artifacts}/defaults.nir")
file(WRITE "${artifacts}/defaults-app.nra" [=[
import "defaults.nir" as defaults;
import Std.Io.Console as console;
import Std.Program as program;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        console.print_line(defaults.schedule("a"));
        console.print_line(defaults.schedule(mode: defaults.Mode.Fast, job: "b"));
        return program.ExitCode.Ok;
    };
);
]=])
neura(build "${artifacts}/defaults-app.nra" -o "${TEST_DIR}/defaults.nvr")
neura(run "${TEST_DIR}/defaults.nvr")
if(NOT output STREQUAL "a 3 1 0.5\nb 3 0 0.5\n")
    message(FATAL_ERROR "defaults from a prebuilt module produced:\n${output}")
endif()
neura(emit-ir "${artifacts}/defaults-app.nra" -o "${TEST_DIR}/defaults-combined.nir")
neura(build "${TEST_DIR}/defaults-combined.nir" -o "${TEST_DIR}/defaults-round-trip.nvr")
file(SHA256 "${TEST_DIR}/defaults.nvr" original)
file(SHA256 "${TEST_DIR}/defaults-round-trip.nvr" rebuilt)
if(NOT original STREQUAL rebuilt)
    message(FATAL_ERROR "a program with defaults changed through its IR round trip")
endif()
file(WRITE "${artifacts}/defaults-label.nra" [=[
import "defaults.nir" as defaults;
let text = defaults.schedule("a", retrys: 1);
]=])
reject("defaults-label.nra:2:[0-9]+: error\\[E0482\\]: no parameter named 'retrys'" check "${artifacts}/defaults-label.nra")

# An extension set from a prebuilt module (edge case 71): the .nir module
# records function.extension, and an importer enables it.
file(WRITE "${source}/texts.nra" [=[
let Texts = module (
    export extension const shout = func(text: string, marks: int = 1) -> string => text + "!";
);
]=])
neura(emit-ir "${source}/texts.nra" -o "${artifacts}/texts.nir")
file(WRITE "${artifacts}/texts-app.nra" [=[
import "texts.nir" as texts;
import extensions from Texts;
import Std.Io.Console as console;
import Std.Program as program;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        console.print_line("ready".shout() + " " + texts.shout("set", marks: 2));
        return program.ExitCode.Ok;
    };
);
]=])
neura(build "${artifacts}/texts-app.nra" -o "${TEST_DIR}/texts.nvr")
neura(run "${TEST_DIR}/texts.nvr")
if(NOT output STREQUAL "ready! set!\n")
    message(FATAL_ERROR "an extension set from a prebuilt module produced:\n${output}")
endif()
neura(emit-ir "${artifacts}/texts-app.nra" -o "${TEST_DIR}/texts-combined.nir")
neura(build "${TEST_DIR}/texts-combined.nir" -o "${TEST_DIR}/texts-round-trip.nvr")
file(SHA256 "${TEST_DIR}/texts.nvr" original)
file(SHA256 "${TEST_DIR}/texts-round-trip.nvr" rebuilt)
if(NOT original STREQUAL rebuilt)
    message(FATAL_ERROR "a program with an extension set changed through its IR round trip")
endif()

# A .Pure generic in a prebuilt module is checked for each type argument a
# program uses it with, after specialization of the linked program: its own
# check counted the text of a hole of its type parameter as pure, and
# describe<Loud> runs Loud's to_string, which prints.
file(WRITE "${source}/generic-texts.nra" [=[
let Texts = module (
    .Pure
    export let describe = func<T>(x: T) -> string => $"<{x}>";
);
]=])
neura(emit-ir "${source}/generic-texts.nra" -o "${artifacts}/generic-texts.nir")
set(generic_app [=[
import "generic-texts.nir" as texts;
import Std.Io.Console as console;
import Std.Program as program;
let Loud = class (
    export override let to_string = func -> string {
        console.print_line("loud runs");
        return "loud";
    };
);
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        console.print_line(texts.describe<int>(3));
        @LOUD@
        return program.ExitCode.Ok;
    };
);
]=])
string(REPLACE "@LOUD@" "" generic_int "${generic_app}")
file(WRITE "${artifacts}/generic-int.nra" "${generic_int}")
neura(build "${artifacts}/generic-int.nra" -o "${TEST_DIR}/generic-int.nvr")
neura(run "${TEST_DIR}/generic-int.nvr")
if(NOT output STREQUAL "<3>\n")
    message(FATAL_ERROR "a pure generic of a prebuilt module produced:\n${output}")
endif()
string(REPLACE "@LOUD@" "console.print_line(texts.describe<Loud>(new Loud()));" generic_loud "${generic_app}")
file(WRITE "${artifacts}/generic-loud.nra" "${generic_loud}")
reject("generic-texts.nra:2:5: error\\[E0917\\]: .Pure function 'describe<Loud>' is not pure"
    check "${artifacts}/generic-loud.nra")

# A .Pure function of a prebuilt module that turns an object of an open
# class or interface into text, through an interpolated hole or an explicit
# call, is judged over the implementations of the linked program, as for a
# generic above: a program that adds an override which prints is rejected
# with E0917, and one whose override is pure builds and runs. Each function
# is tagged in a module of its own, so each is reported. A hole of an
# interface type, or a call of to_string through one, reaches the root
# class's to_string and is rejected when the module itself is compiled.
set(pure_texts [=[
let PureTexts = module (
    export let Shape = class (
        export last name: string;
        export let init = func(name: string) {
            instance.name = name;
        };
        export override let to_string = func -> string => "shape " + name;
    );
    export let Label = interface (
        let label = func() -> string;
    );
    export const Quiet = class implements Label (
        export const label = func() -> string => "quiet";
    );
    %HOLE%
    export const hole = func(shape: Shape) -> string => $"[{shape}]";
    %CALL%
    export const call = func(shape: Shape) -> string => "[" + shape.to_string() + "]";
    %ANY_HOLE%
    export const any_hole = func(value: any) -> string {
        if (value is shape: Shape) {
            return $"[{shape}]";
        }
        return "other";
    };
    %ANY_CALL%
    export const any_call = func(value: any) -> string {
        if (value is shape: Shape) {
            return "[" + shape.to_string() + "]";
        }
        return "other";
    };
    %LABEL_CALL%
    export const label_call = func(named: Label) -> string => "[" + named.label() + "]";
);
]=])
set(pure_texts_app [=[
import "pure-texts-%WHICH%.nir" as texts;
import Std.Io.Console as console;
import Std.Program as program;
let Loud = class : texts.Shape (
    export let init = func() {
        super.init("loud");
    };
    export override let to_string = func -> string {
        %EFFECT%
        return "loud";
    };
);
let Tag = class implements texts.Label (
    export let label = func() -> string {
        %EFFECT%
        return "tag";
    };
);
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        console.print_line(texts.%WHICH%(%ARGUMENT%));
        return program.ExitCode.Ok;
    };
);
]=])
set(pure_text_functions hole call any_hole any_call label_call)
foreach(which IN LISTS pure_text_functions)
    set(library "${pure_texts}")
    foreach(other IN LISTS pure_text_functions)
        if(other STREQUAL which)
            string(TOUPPER "${other}" mark)
            string(REPLACE "%${mark}%" ".Pure" library "${library}")
        else()
            string(TOUPPER "${other}" mark)
            string(REPLACE "%${mark}%" "" library "${library}")
        endif()
    endforeach()
    file(WRITE "${source}/pure-texts-${which}.nra" "${library}")
    neura(emit-ir "${source}/pure-texts-${which}.nra" -o "${artifacts}/pure-texts-${which}.nir")
    if(which STREQUAL "label_call")
        set(argument "new Tag()")
        set(expected "[tag]\n")
    else()
        set(argument "new Loud()")
        set(expected "[loud]\n")
    endif()
    string(REPLACE "%WHICH%" "${which}" app "${pure_texts_app}")
    string(REPLACE "%ARGUMENT%" "${argument}" app "${app}")
    string(REPLACE "%EFFECT%" "" quiet_app "${app}")
    file(WRITE "${artifacts}/pure-texts-${which}-quiet.nra" "${quiet_app}")
    neura(build "${artifacts}/pure-texts-${which}-quiet.nra" -o "${TEST_DIR}/pure-texts-${which}.nvr")
    neura(run "${TEST_DIR}/pure-texts-${which}.nvr")
    if(NOT output STREQUAL expected)
        message(FATAL_ERROR "pure text '${which}' of a prebuilt module produced:\n${output}")
    endif()
    string(REPLACE "%EFFECT%" "console.print_line(\"effect\");" loud_app "${app}")
    file(WRITE "${artifacts}/pure-texts-${which}-loud.nra" "${loud_app}")
    set(rejected "pure-texts-${which}[.]nra:[0-9]+:5: error\\[E0917\\]: .Pure function '${which}' is not pure: it reaches 'print_line'")
    reject("${rejected}" check "${artifacts}/pure-texts-${which}-loud.nra")
    reject("${rejected}" build "${artifacts}/pure-texts-${which}-loud.nra" -o "${TEST_DIR}/pure-texts-${which}-loud.nvr")
endforeach()
foreach(form "$\"[{named}]\"" "\"[\" + named.to_string() + \"]\"")
    file(WRITE "${source}/pure-interface-text.nra" "let InterfaceText = module (
    export let Label = interface (
        let label = func() -> string;
    );
    .Pure
    export const text = func(named: Label) -> string => ${form};
);
")
    reject("pure-interface-text[.]nra:5:5: error\\[E0917\\]: .Pure function 'text' is not pure: it reaches 'to_string', which uses an object's identity"
        emit-ir "${source}/pure-interface-text.nra" -o "${artifacts}/pure-interface-text.nir")
endforeach()

file(WRITE "${artifacts}/missing-module.nra" [=[
import "first.nir".Missing as missing;
]=])
reject("missing-module.nra:1:[0-9]+: error(\\[[EW][0-9]+\\])?:.*does not declare module 'Missing'"
    check "${artifacts}/missing-module.nra")
file(WRITE "${artifacts}/broken.nir" "invalid bytes")
file(WRITE "${artifacts}/bad-file.nra" [=[
import "broken.nir" as invalid;
]=])
reject("bad-file.nra:1:[0-9]+: error(\\[[EW][0-9]+\\])?:.*not a NeuraIR file" check "${artifacts}/bad-file.nra")
file(WRITE "${artifacts}/private.nra" [=[
import "shared.nir" as shared;
let private_value = shared.initial();
]=])
reject("unknown or inaccessible member 'initial'" check "${artifacts}/private.nra")

file(READ "${source}/shared.nra" changed)
string(REPLACE "shared startup" "other startup!" changed "${changed}")
file(WRITE "${source}/shared.nra" "${changed}")
neura(emit-ir "${source}/second.nra" -o "${artifacts}/changed.nir")
file(WRITE "${artifacts}/conflict.nra" [=[
import "first.nir" as first;
import "changed.nir".Second as second;
]=])
reject("incompatible definitions of.*shared.nra" check "${artifacts}/conflict.nra")

# Accessors (Types.md, Accessors) survive a .nir round trip: the importing
# program reaches the fields through the hidden accessor methods, a generic
# class's accessors specialize, a write to a get-only field is still
# rejected, and the image is the one built from source.
set(accessor_sources "${TEST_DIR}/accessors")
file(MAKE_DIRECTORY "${accessor_sources}")
file(WRITE "${accessor_sources}/gadget.nra" [=[
import Std.Io.Console as console;

let Gadget = module (
    export let Meter = class (
        export let reading: int = 0;
            | get: {
                console.print_line("get reading");
                return reading;
            };
            | set: {
                console.print_line("set reading " + value.to_string());
                reading = value;
            };
        export let serial = "G-1";
            | get: serial;
    );

    export let Cell = class<T> (
        export let item: T;
            | get: item;
            | set: item = value;

        export let init = func(item: T) {
            instance.item = item;
        };
    );
);
]=])
set(accessor_app [=[
import GADGET as gadget;
import Std.Io.Console as console;
import Std.Program as program;

let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let meter = new gadget.Meter();
        meter.reading = 4;
        meter.reading += 3;
        console.print_line(meter.serial + " " + meter.reading.to_string());
        let cell = new gadget.Cell<int>(1);
        cell.item++;
        console.print_line(cell.item.to_string());
        return program.ExitCode.Ok;
    };
);
]=])
string(REPLACE "GADGET" "Gadget" source_app "${accessor_app}")
file(WRITE "${accessor_sources}/app.nra" "${source_app}")
neura(emit-ir "${accessor_sources}/gadget.nra" -o "${artifacts}/gadget.nir")
string(REPLACE "GADGET" "\"gadget.nir\"" artifact_app "${accessor_app}")
file(WRITE "${artifacts}/accessor-app.nra" "${artifact_app}")
set(expected "set reading 4\nget reading\nset reading 7\nget reading\nG-1 7\n2\n")
neura(build --no-source-map "${artifacts}/accessor-app.nra" -o "${TEST_DIR}/accessor-artifact.nvr")
neura(run "${TEST_DIR}/accessor-artifact.nvr")
if(NOT output STREQUAL expected)
    message(FATAL_ERROR "accessors through .nir produced:\n${output}")
endif()
neura(build --no-source-map "${accessor_sources}/app.nra" -o "${TEST_DIR}/accessor-source.nvr")
file(SHA256 "${TEST_DIR}/accessor-artifact.nvr" from_artifact)
file(SHA256 "${TEST_DIR}/accessor-source.nvr" from_source)
if(NOT from_artifact STREQUAL from_source)
    message(FATAL_ERROR "the image built through gadget.nir differs from the one built from source")
endif()
file(WRITE "${artifacts}/accessor-read-only.nra" [=[
import "gadget.nir" as gadget;
let meter = new gadget.Meter();
meter.serial = "G-2";
]=])
reject("accessor-read-only.nra:3:1: error\\[E0510\\]: 'serial' is read-only outside its class"
    check "${artifacts}/accessor-read-only.nra")

# An anonymous class with accessors is a class of its own; a program that
# imports it from a .nir file reaches its fields through the accessors too.
file(WRITE "${source}/knobs.nra" [=[
import Std.Io.Console as console;

let Knobs = module (
    export let settings: class (
        export let level = 1;
            | get: level;
            | set: {
                console.print_line("set level " + value.to_string());
                level = value;
            };
        export let name = "knobs";
            | get: name;
    ) = new;
);
]=])
neura(emit-ir "${source}/knobs.nra" -o "${artifacts}/knobs.nir")
file(WRITE "${artifacts}/knobs-app.nra" [=[
import "knobs.nir".Knobs as knobs;
import Std.Io.Console as console;
import Std.Program as program;

let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        knobs.settings.level = 3;
        knobs.settings.level += 1;
        console.print_line(knobs.settings.name + " " + knobs.settings.level.to_string());
        return program.ExitCode.Ok;
    };
);
]=])
neura(build "${artifacts}/knobs-app.nra" -o "${TEST_DIR}/knobs-app.nvr")
neura(run "${TEST_DIR}/knobs-app.nvr")
if(NOT output STREQUAL "set level 3\nset level 4\nknobs 4\n")
    message(FATAL_ERROR "anonymous class accessors through .nir produced:\n${output}")
endif()
file(WRITE "${artifacts}/knobs-read-only.nra" [=[
import "knobs.nir".Knobs as knobs;
const rename = func() { knobs.settings.name = "x"; };
]=])
reject("knobs-read-only.nra:2:25: error\\[E0510\\]: 'name' is read-only outside its class"
    check "${artifacts}/knobs-read-only.nra")

# A fields-only anonymous class is one class across a module and the program
# that links its artifact, and across modules compiled separately that write
# the same fields (Types.md, Anonymous classes): each declares the class in
# the same generated file, which linking coalesces.
file(WRITE "${source}/points.nra" [=[
let Points = module (
    export let make = func(x: int) -> class (export let x: int; export let label: string;) {
        let made: class (export let x: int = 0; export let label: string = "point";) = new;
        made.x = x;
        return made;
    };
    export let show = func(p: class (export let x: int; export let label: string;)) -> string {
        return p.label + ":" + p.x.to_string();
    };
);
]=])
file(WRITE "${source}/other-points.nra" [=[
let OtherPoints = module (
    export let make = func() -> class (export let x: int; export let label: string;) {
        let made: class (export let x: int = 1; export let label: string = "other";) = new;
        return made;
    };
);
]=])
neura(emit-ir "${source}/points.nra" -o "${artifacts}/points.nir")
neura(emit-ir "${source}/other-points.nra" -o "${artifacts}/other-points.nir")
file(WRITE "${artifacts}/points-app.nra" [=[
import "points.nir".Points as points;
import Std.Io.Console as console;
import Std.Program as program;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let mine: class (export let x: int = 5; export let label: string = "mine";) = new;
        console.print_line(points.show(mine));
        let back: class (export let x: int; export let label: string;) = points.make(6);
        console.print_line(points.show(back) + " " + back.to_string());
        return program.ExitCode.Ok;
    };
);
]=])
foreach(mode IN ITEMS optimized plain)
    set(flags)
    if(mode STREQUAL "plain")
        set(flags --no-optimize)
    endif()
    neura(build ${flags} "${artifacts}/points-app.nra" -o "${TEST_DIR}/points-${mode}.nvr")
    neura(run "${TEST_DIR}/points-${mode}.nvr")
    if(NOT output STREQUAL "mine:5\npoint:6 class(x: int32, label: string)#1\n")
        message(FATAL_ERROR "${mode} anonymous class link produced:\n${output}")
    endif()
endforeach()
neura(emit-ir "${artifacts}/points-app.nra" -o "${TEST_DIR}/points-combined.nir")
neura(build "${TEST_DIR}/points-combined.nir" -o "${TEST_DIR}/points-round-trip.nvr")
file(SHA256 "${TEST_DIR}/points-optimized.nvr" original)
file(SHA256 "${TEST_DIR}/points-round-trip.nvr" rebuilt)
if(NOT original STREQUAL rebuilt)
    message(FATAL_ERROR "linked anonymous class round trip changed the executable")
endif()
file(WRITE "${artifacts}/points-mixed.nra" [=[
import "points.nir".Points as points;
import "other-points.nir".OtherPoints as other;
import Std.Io.Console as console;
import Std.Program as program;
let Mixed = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        console.print_line(points.show(other.make()));
        let mine: class (export let x: int = 2; export let label: string = "mine";) = new;
        console.print_line(points.show(mine));
        return program.ExitCode.Ok;
    };
);
]=])
neura(build "${artifacts}/points-mixed.nra" -o "${TEST_DIR}/points-mixed.nvr")
neura(run "${TEST_DIR}/points-mixed.nvr")
if(NOT output STREQUAL "other:1\nmine:2\n")
    message(FATAL_ERROR "separately compiled anonymous classes produced:\n${output}")
endif()
neura(emit-ir "${artifacts}/points-mixed.nra" -o "${TEST_DIR}/points-mixed.nir")
neura(build "${TEST_DIR}/points-mixed.nir" -o "${TEST_DIR}/points-mixed-round-trip.nvr")
file(SHA256 "${TEST_DIR}/points-mixed.nvr" original)
file(SHA256 "${TEST_DIR}/points-mixed-round-trip.nvr" rebuilt)
if(NOT original STREQUAL rebuilt)
    message(FATAL_ERROR "linked anonymous classes from two modules changed in the round trip")
endif()

# A source file compiled into two artifacts declares the classes its bodies
# write in the same way in both, whichever file of an artifact wrote them first.
file(WRITE "${source}/shape-user.nra" [=[
import Points as points;
let ShapeUser = module (
    let mine: class (export let x: int = 4; export let label: string = "user";) = new;
    export let go = func() -> string => points.show(mine);
);
]=])
file(WRITE "${source}/shape-other.nra" [=[
import Points as points;
let ShapeOther = module (
    export let go = func() -> string => "other";
);
]=])
neura(emit-ir -I "${source}" "${source}/shape-user.nra" -o "${artifacts}/shape-user.nir")
neura(emit-ir -I "${source}" "${source}/shape-other.nra" -o "${artifacts}/shape-other.nir")
file(WRITE "${artifacts}/shape-app.nra" [=[
import "shape-user.nir".ShapeUser as user;
import "shape-other.nir".ShapeOther as other;
import Std.Io.Console as console;
import Std.Program as program;
let ShapeApp = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        console.print_line(user.go() + " " + other.go());
        return program.ExitCode.Ok;
    };
);
]=])
neura(build "${artifacts}/shape-app.nra" -o "${TEST_DIR}/shape-app.nvr")
neura(run "${TEST_DIR}/shape-app.nvr")
if(NOT output STREQUAL "user:4 other\n")
    message(FATAL_ERROR "a shared source in two artifacts produced:\n${output}")
endif()

# Tags travel with a prebuilt module (docs/lang/Tags.md): a program that
# imports the .nir still gets the use-site checks of #Deprecated, #Experimental,
# and #Internal, and the library itself may use its internal members.
file(WRITE "${source}/tagged.nra" [=[
let Tagged = module (
    .Deprecated(as_of: "0.2.0", use_instead: fresh)
    export let stale = func() -> int => 1;
    export let fresh = func() -> int => 2;
    .Experimental(feature: "preview")
    export let preview = func() -> int => 3;
    .Internal
    export let secret = func() -> int => 4;
    export let open = func() -> int => secret();
    export const Sealed = class ();
    export let Locked = class (
        export last x: int;
        .Internal
        export let init = func(x: int) {
            instance.x = x;
        };
    );
    export let locked = func() -> Locked => new Locked(5);
);
]=])
neura(emit-ir "${source}/tagged.nra" -o "${artifacts}/tagged.nir")
file(WRITE "${artifacts}/tag-app.nra" [=[
import "tagged.nir" as tagged;
let a: int = tagged.stale();
let b: int = tagged.preview();
let c: int = tagged.open();
]=])
execute_process(COMMAND "${NEURA}" check --error-format=short "${artifacts}/tag-app.nra"
    RESULT_VARIABLE status ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT error MATCHES "tag-app[.]nra:2:14: warning\\[W0001\\]: function 'stale' is deprecated since 0[.]2[.]0"
   OR NOT error MATCHES "tag-app[.]nra:3:14: warning\\[W0002\\]")
    message(FATAL_ERROR "expected W0001 and W0002 from uses of a prebuilt module (${status})\n${error}")
endif()
file(APPEND "${artifacts}/tag-app.nra" "let d: int = tagged.secret();\n")
reject("tag-app[.]nra:5:14: error\\[E0911\\]: function 'secret' is internal to its library" check "${artifacts}/tag-app.nra")
file(WRITE "${artifacts}/tag-subclass.nra" [=[
import "tagged.nir" as tagged;
let Mine = class:tagged.Sealed ();
]=])
reject("tag-subclass[.]nra:2:18: error\\[E0912\\]" check "${artifacts}/tag-subclass.nra")
# A constructor's #Internal travels too: the library's function makes the
# object, and `new` from the program is refused.
file(WRITE "${artifacts}/tag-new.nra" [=[
import "tagged.nir" as tagged;
let made = tagged.locked();
let own = new tagged.Locked(1);
]=])
reject("tag-new[.]nra:3:11: error\\[E0911\\]: the constructor of 'Locked' is internal to its library" check "${artifacts}/tag-new.nra")
# Convertible conformances travel in a library's IR: a class with several,
# a class that inherits them, and a program class that overrides a
# library class's alternative, reached by `as`, by `convert`, through the
# interface and through a bounded type parameter.
file(WRITE "${source}/conversions.nra" [=[
import { Convertible } from Std.Core.Convertible;

export let Conversions = module (
    export let Meters = class implements Convertible<int64>, Convertible<string> (
        let value: int64 = 0;

        export let init = func(value: int64) {
            instance.value = value;
        };

        export let convert = func() -> int64 => value
            or func() -> string => "m" + value.to_string();
    );

    export let Sub = class:Meters (
        export let init = func(value: int64) {
            super.init(value);
        };
    );

    export let Single = class implements Convertible<int64> (
        export let init = func() {};

        export let convert = func() -> int64 => 41;
    );
);
]=])
neura(emit-ir "${source}/conversions.nra" -o "${artifacts}/conversions.nir")
file(WRITE "${artifacts}/conversions-app.nra" [=[
import { Convertible } from Std.Core.Convertible;
import Std.Io.Console as console;
import Std.Program as program;
import "conversions.nir" as lib;

let LocalSub = class:lib.Single (
    export let init = func() {
        super.init();
    };

    export override let convert = func() -> int64 => 42;
);

const total = func<T: Convertible<int64>>(x: T) -> int64 => x as int64;

let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let m = new lib.Meters(5);
        let s: string = m.convert();
        let c: Convertible<string> = new lib.Sub(6);
        let b: lib.Single = new LocalSub();
        console.print_line((m as int64).to_string() + " " + (m as string) + " " + s + " " + c.convert() + " " +
                           total<lib.Meters>(m).to_string() + " " + (b as int64).to_string());
        return program.ExitCode.Ok;
    };
);
]=])
neura(build "${artifacts}/conversions-app.nra" -o "${TEST_DIR}/conversions.nvr")
neura(run "${TEST_DIR}/conversions.nvr")
if(NOT output STREQUAL "5 m5 m5 m6 5 42\n")
    message(FATAL_ERROR "conversions from a prebuilt module produced:\n${output}")
endif()
