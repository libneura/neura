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

// Values at the text limit take time in proportion to their length: no check may be quadratic.
const limit = 1024 * 1024;
for (const [operations, label] of [
    [[...rect, attribute(2, "fill", "x".repeat(limit))], "a presentation value of name characters"],
    [[...rect, attribute(2, "fill", "url(#a)".repeat(limit / 8))], "a presentation value of url(#name)"],
    [[element(1, "img"), attribute(1, "srcset", "/a.png 1x,".repeat(limit / 16))], "a srcset of many candidates"],
    [[element(1, "img"), attribute(1, "srcset", "/a.png " + "(".repeat(limit - 8))], "a srcset of open parens"],
    [[element(1, "a"), attribute(1, "href", "/" + "a".repeat(limit - 1))], "a long URL"],
]) {
    const start = performance.now();
    refused(operations);
    const elapsed = performance.now() - start;
    expect(elapsed < 2000, `validating ${label} took ${Math.round(elapsed)} ms`);
}

// A root inside a page's form: its controls join that form, so the form submission attributes are refused there.
for (const name of ["formaction", "formenctype", "formmethod", "formnovalidate", "formtarget"]) {
    const operations = [...button, attribute(1, name, name === "formnovalidate" ? "" : "/a")];
    expect(!refused(operations), name + " refused outside a form");
    expect(refused(operations, { insideForm: true }), name + " validated inside a page's form");
}
expect(!refused([...button, attribute(1, "name", "go")], { insideForm: true }), "name refused inside a form");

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
