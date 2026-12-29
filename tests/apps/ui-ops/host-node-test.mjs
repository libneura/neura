// The browser DOM host's batch validation in Node, without a DOM: the shared attribute cases (attribute-cases.json),
// which the template checker also runs, and the host's own checks of values and operations. Each case goes through
// validateBatch, the checks DomRoot.apply makes before it changes the DOM. What needs a DOM (applying a batch,
// events) is tested in browsers by dom-test.mjs.
//
// Usage: node host-node-test.mjs

import { readFileSync } from "node:fs";
import { Session } from "node:inspector";
import { expandCases } from "./attribute-cases.mjs";

// V8's precise block coverage counts how many times each function and block of the host runs. It is switched on
// before the host is loaded, so that every function of the host is compiled with its counters.
const coverage = new Session();
coverage.connect();
const post = (method, parameters = {}) => new Promise((resolve, reject) =>
    coverage.post(method, parameters, (error, result) => error ? reject(error) : resolve(result)));
await post("Profiler.enable");
await post("Profiler.startPreciseCoverage", { callCount: true, detailed: true });
const HOST = new URL("../../../hosts/web/dom.mjs", import.meta.url).href;
const { InvalidBatch, validateBatch } = await import(HOST);

const failures = [];
let count = 0;

function expect(condition, label) {
    count += 1;
    if (!condition) failures.push(label);
}

// Whether validation refuses the batch with InvalidBatch. Any other exception is a failure of its own.
function refused(operations, options) {
    try {
        validateBatch(operations, options);
        return false;
    } catch (error) {
        if (error instanceof InvalidBatch) return true;
        failures.push("threw " + error + " for " + JSON.stringify(operations, (_, value) =>
            typeof value === "string" && value.length > 80 ? value.slice(0, 80) + "..." : value));
        return true;
    }
}

const element = (id, name, parent = 0, svg = false) => ({ op: "element", id, name, svg, parent, before: null });
const attribute = (id, name, value) => ({ op: "attribute", id, name, value });

// The shared cases: an accepted one validates to the attribute it names, and a refused one throws InvalidBatch.
const document = JSON.parse(readFileSync(new URL("./attribute-cases.json", import.meta.url), "utf8"));
for (const item of expandCases(document)) {
    const value = item.bare ? "" : item.value;
    const operations = item.svg && item.element !== "svg"
        ? [element(1, "svg", 0, true), element(2, item.element, 1, true)]
        : [element(2, item.element, 0, item.svg)];
    operations.push(attribute(2, item.name, value));
    const label = JSON.stringify(item);
    if (item.accept) {
        let records = null;
        try {
            records = validateBatch(operations);
        } catch (error) {
            expect(false, "refused, expected to validate: " + label + " (" + error.message + ")");
            continue;
        }
        const written = records.at(-1);
        expect(written.op === "attribute" && written.name === item.name && written.value === value,
               "validated to another write: " + label);
    } else {
        expect(refused(operations), "validated, expected a refusal: " + label);
    }
}

// Values the template checker never produces: whatever sends them, the host refuses them.
const button = [element(1, "button")];
const click = { op: "handler", id: 1, event: "click", handler: 10, preventDefault: false,
                stopPropagation: false, capture: true, once: true, passive: true };
expect(!refused([...button, click]), "refused valid capture, once, passive");
expect(refused([...button, { ...click, preventDefault: true }]), "passive listener prevented default");
for (const name of ["capture", "passive", "once"]) {
    expect(refused([...button, { ...click, [name]: 1 }]), "accepted non-boolean " + name);
}
const rect = [element(1, "svg", 0, true), element(2, "rect", 1, true)];
const long = "x".repeat(1024 * 1024 + 1);
for (const [operations, label] of [
    [[...button, attribute(1, "title", 7)], "a number as a value"],
    [[...button, attribute(1, "title", { toString: () => "url(#a)" })], "an object as a value"],
    [[...rect, attribute(2, "fill", { toString: () => "url(#a)" })], "an object that prints as url(#a)"],
    [[...rect, attribute(2, "fill", "url(#a) " + long)], "a value over the text limit that starts with url("],
    [[...button, attribute(1, "title", long)], "a value over the text limit"],
    [[...button, attribute(1, 7, "x")], "a number as a name"],
    [[...button, attribute(1, "Title", "x")], "a name with a capital"],
    [[...button, { op: "text", id: 2, value: { toString: () => "x" }, parent: 1, before: null }], "an object as text"],
]) expect(refused(operations), "validated, expected a refusal: " + label);
expect(!refused([...rect, attribute(2, "fill", "url(#a) " + "x".repeat(100))]), "refused a short url(#a) value");

// Validation takes time in proportion to a value's length: no check may be quadratic. Each case is validated once
// at SMALL, twice SMALL and four times SMALL characters, and its steps are counted: the number of times the host's
// functions and blocks ran, from the coverage counters, which give the same count on every run however loaded the
// machine is. A linear check's steps are a + b * n for these inputs, which repeat one pattern, so the second increase
// in size, twice the first, adds exactly twice the steps of the first; SLACK allows a few steps more where a size
// crosses a fixed threshold of the host. Any growth faster than linear adds more, by a term that grows with the
// size: n log n by thousands of steps here, a quadratic check four times the steps of the first increase. A regular
// expression or a string method the host calls counts as one step, so the count sees no work inside one: the
// host's expressions are single passes.
const SMALL = 16 * 1024, SLACK = 64;
const scaling = [
    [n => [...rect, attribute(2, "fill", "x".repeat(n))], "a presentation value of name characters"],
    [n => [...rect, attribute(2, "fill", "url(#a)".repeat(n / 8))], "a presentation value of url(#name)"],
    [n => [element(1, "img"), attribute(1, "srcset", "/a.png 1x,".repeat(n / 16))], "a srcset of many candidates"],
    [n => [element(1, "img"), attribute(1, "srcset", "/a.png " + "(".repeat(n - 8))], "a srcset of open parens"],
    [n => [element(1, "a"), attribute(1, "href", "/" + "a".repeat(n - 1))], "a long URL"],
];
// The steps of the host's code that validating `operations` runs. Taking the coverage resets its counters.
const steps = async operations => {
    await post("Profiler.takePreciseCoverage");
    refused(operations);
    const { result } = await post("Profiler.takePreciseCoverage");
    let total = 0;
    for (const script of result.filter(script => script.url === HOST))
        for (const range of script.functions.flatMap(item => item.ranges)) total += range.count;
    return total;
};
expect((await steps(scaling[2][0](SMALL))) > 0, "the coverage counters do not count the host's code");
for (const [make, label] of scaling) {
    const counts = [];
    for (const size of [SMALL, 2 * SMALL, 4 * SMALL]) counts.push(await steps(make(size)));
    const first = counts[1] - counts[0], second = counts[2] - counts[1];
    console.log(`${label}: ${counts.join(", ")} steps at ${SMALL}, ${2 * SMALL} and ${4 * SMALL} characters`);
    expect(second <= 2 * first + SLACK, `validating ${label}: from ${2 * SMALL} to ${4 * SMALL} characters adds ` +
                                        `${second} steps, more than twice the ${first} from ${SMALL} to ${2 * SMALL}`);
}
await post("Profiler.stopPreciseCoverage");
coverage.disconnect();

// A root with a form ancestor: every batch is refused, the empty one and one of plain text included.
for (const [operations, label] of [
    [[], "an empty batch"], [[{ op: "text", id: 1, value: "x", parent: 0, before: null }], "a text node"],
    [[...button, attribute(1, "name", "go")], "a button"], [[...button, attribute(1, "formaction", "/a")], "formaction"],
]) {
    expect(refused(operations, { insideForm: true }), label + " validated inside a page's form");
    expect(!refused(operations), label + " refused outside a form");
}

// Moves of siblings that name the same anchor form a run, and only its first move checks the anchor in full. A move
// from another parent does not belong to the run: it is checked on its own, and it joins the new parent.
const move = (id, parent, before) => ({ op: "move", id, parent, before });
const text = (id, parent) => ({ op: "text", id, value: "t" + id, parent, before: null });
const lists = [element(1, "div"), element(2, "div"), text(3, 1), text(4, 1), text(5, 1), text(6, 2), text(7, 2)];
for (const [moves, accept, label] of [
    [[move(5, 1, 3), move(4, 1, 3)], true, "a run of siblings"],
    [[move(4, 1, 3), move(6, 1, 3), move(5, 1, 3)], true, "a move from another parent within a run"],
    [[move(6, 1, 3), move(7, 1, 6)], true, "an anchor that an earlier move brought"],
    [[move(4, 1, 3), move(6, 2, 3)], false, "the anchor of a run after a move in another parent"],
    [[move(4, 1, 3), move(5, 1, 6)], false, "another anchor, from another parent, after a run"],
    [[move(4, 1, 3), move(5, 2, 3)], false, "a move to a parent that does not hold the anchor"],
    [[move(3, 2, null), move(4, 1, 3)], false, "an anchor that an earlier move took away"],
    [[move(4, 1, 3), move(3, 1, 3)], false, "a node before itself at the end of a run"],
    [[move(4, 1, 3), move(99, 1, 3)], false, "an unknown node at the end of a run"],
    [[move(2, 1, null), move(1, 2, null)], false, "a node in its own subtree"],
]) {
    expect(refused([...lists, ...moves]) !== accept, (accept ? "refused " : "validated ") + label);
}

// Validation reads each field of an operation once and returns frozen copies, which the host applies: an operation
// whose getter answers differently on a second read cannot pass validation with one value and apply another.
let reads = 0;
const shifty = { op: "attribute", id: 1, name: "href", get value() { return reads++ === 0 ? "/safe" : "javascript:x"; } };
let records = [];
try {
    records = validateBatch([element(1, "a"), shifty]);
} catch (error) {
    failures.push("validating an operation with a getter threw " + error);
}
const copy = records.at(-1);
expect(copy !== undefined && copy !== shifty && Object.isFrozen(copy), "the validated operation is not a frozen copy");
expect(copy?.value === "/safe" && reads === 1, "the validated operation's value was read more than once");
expect(records.every(Object.isFrozen), "a validated operation is not frozen");

for (const failure of failures) console.error(failure);
console.log(`${count} checks, ${failures.length} failures`);
process.exitCode = failures.length ? 1 : 0;
