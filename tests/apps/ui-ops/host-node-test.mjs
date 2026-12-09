// The browser DOM host's batch validation in Node, without a DOM: the shared attribute cases (attribute-cases.json),
// which the template checker also runs, and the host's own checks of values and operations. Each case goes through
// validateBatch, the checks DomRoot.apply makes before it changes the DOM. What needs a DOM (applying a batch,
// events) is tested in browsers by dom-test.mjs.
//
// Usage: node host-node-test.mjs

import { readFileSync } from "node:fs";
import { InvalidBatch, validateBatch } from "../../../hosts/web/dom.mjs";
import { expandCases } from "./attribute-cases.mjs";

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

// Validation takes time in proportion to a value's length: no check may be quadratic. Each case is timed at SMALL
// and at four times SMALL characters, repeated enough times that the smaller takes at least 20 ms, and the larger
// must take less than RATIO times as long: a linear check takes about four times as long, a quadratic one about
// sixteen. Each size runs three times and its fastest run counts. A ratio compares two runs on the same machine, so
// the check holds however fast the machine is.
const SMALL = 16 * 1024, RATIO = 8;
const scaling = [
    [n => [...rect, attribute(2, "fill", "x".repeat(n))], "a presentation value of name characters"],
    [n => [...rect, attribute(2, "fill", "url(#a)".repeat(n / 8))], "a presentation value of url(#name)"],
    [n => [element(1, "img"), attribute(1, "srcset", "/a.png 1x,".repeat(n / 16))], "a srcset of many candidates"],
    [n => [element(1, "img"), attribute(1, "srcset", "/a.png " + "(".repeat(n - 8))], "a srcset of open parens"],
    [n => [element(1, "a"), attribute(1, "href", "/" + "a".repeat(n - 1))], "a long URL"],
];
const timed = (operations, times) => {
    let best = Infinity;
    for (let run = 0; run < 3; ++run) {
        const start = performance.now();
        for (let time = 0; time < times; ++time) refused(operations);
        best = Math.min(best, performance.now() - start);
    }
    return best;
};
for (const [make, label] of scaling) {
    const small = make(SMALL), large = make(4 * SMALL);
    let times = 1;
    while (timed(small, times) < 20) times *= 2;
    const smallMs = timed(small, times), largeMs = timed(large, times);
    const ratio = largeMs / smallMs;
    console.log(`${label}: ${SMALL} characters ${smallMs.toFixed(1)} ms, ${4 * SMALL} characters ` +
                `${largeMs.toFixed(1)} ms (${times} run${times === 1 ? "" : "s"} each), ratio ${ratio.toFixed(1)}`);
    expect(ratio < RATIO, `validating ${label}: ${4 * SMALL} characters take ${ratio.toFixed(1)} times as long as ` +
                          `${SMALL}, not about four`);
}

// A root with a form ancestor: every batch is refused, the empty one and one of plain text included.
for (const [operations, label] of [
    [[], "an empty batch"], [[{ op: "text", id: 1, value: "x", parent: 0, before: null }], "a text node"],
    [[...button, attribute(1, "name", "go")], "a button"], [[...button, attribute(1, "formaction", "/a")], "formaction"],
]) {
    expect(refused(operations, { insideForm: true }), label + " validated inside a page's form");
    expect(!refused(operations), label + " refused outside a form");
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
