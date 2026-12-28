import { DomRoot, InvalidBatch, RootFault } from "/dom.mjs";
import { HistoryHost, UiHost } from "/ui.mjs";
import { decodeEvents, encodeCommit } from "/ui-wire.mjs";
import { expandCases } from "/attribute-cases.mjs";

function equal(actual, expected, label) {
    if (JSON.stringify(actual) !== JSON.stringify(expected)) {
        throw new Error(label + "\nexpected " + JSON.stringify(expected) + "\nreceived " + JSON.stringify(actual));
    }
}

function assert(condition, label) {
    if (!condition) throw new Error(label);
}

function throws(callback, type, label) {
    try {
        callback();
    } catch (error) {
        if (!(error instanceof type)) throw new Error(label, { cause: error });
        return;
    }
    throw new Error(label + ": expected rejection");
}

function fixture(callback, onEvent = () => {}) {
    const parent = document.createElement("div");
    const root = document.createElement("main");
    parent.append(root);
    document.body.append(parent);
    const adapter = new DomRoot(root, onEvent);
    try {
        return callback(root, adapter, parent);
    } finally {
        adapter.close();
        parent.remove();
    }
}

function element(id, name, parent = 0, before = null) {
    return { op: "element", id, name, svg: false, parent, before };
}

function text(id, value, parent = 0) {
    return { op: "text", id, value, parent, before: null };
}

function attr(id, name, value) {
    return { op: "attribute", id, name, value };
}

function property(id, name, value) {
    return { op: "property", id, name, value };
}

function handler(id, event, target, preventDefault = false, stopPropagation = false) {
    return { op: "handler", id, event, handler: target, preventDefault, stopPropagation };
}

// A node as the corpus writes it. The style attribute is the browser's serialization of the custom properties,
// which are compared one by one under `vars`; `props` lists the DOM properties the expected node names.
function canonical(node, expected) {
    if (node.nodeType === Node.TEXT_NODE) return node.data;
    const result = { tag: node.localName };
    if (node.namespaceURI === "http://www.w3.org/2000/svg") result.svg = true;
    const names = node.getAttributeNames().filter(name => name !== "style").sort();
    if (names.length) result.attrs = Object.fromEntries(names.map(name => [name, node.getAttribute(name)]));
    const variables = Array.from(node.style ?? [], name => name).filter(name => name.startsWith("--")).sort();
    if (variables.length) {
        result.vars = Object.fromEntries(variables.map(name => [name, node.style.getPropertyValue(name).trim()]));
    }
    const props = Object.keys(expected?.props ?? {}).sort();
    if (props.length) result.props = Object.fromEntries(props.map(name => [name, node[name]]));
    if (node.childNodes.length) {
        result.children = Array.from(node.childNodes, (child, i) => canonical(child, expected?.children?.[i]));
    }
    return result;
}

function at(root, path) {
    return path.reduce((node, index) => node.childNodes[index], root);
}

function deliveryEvent(type) {
    const init = { bubbles: true, cancelable: true };
    if (type === "click" || type === "dblclick") return new MouseEvent(type, init);
    if (type === "input") return new InputEvent(type, init);
    return new Event(type, init);
}

async function batches() {
    const cases = await fetch("/batches.json").then(response => response.json());
    for (const sample of cases) {
        const delivered = [];
        fixture((root, adapter, parent) => {
            const nodes = new Map();
            let bubbled = 0;
            parent.addEventListener("click", () => bubbled += 1);
            parent.addEventListener("input", () => bubbled += 1);
            sample.commits.forEach(({ operations, tree, ids = [], events = [] }, commit) => {
                const label = sample.name + ", commit " + (commit + 1);
                adapter.apply(operations);
                equal(Array.from(root.childNodes, (child, i) => canonical(child, tree[i])), tree, label);
                // A node keeps its DOM identity for as long as the reconciler keeps its id.
                for (const [id, path] of ids) {
                    const node = at(root, path);
                    if (nodes.has(id)) assert(nodes.get(id) === node, label + ": node " + id + " was replaced");
                    nodes.set(id, node);
                }
                for (const expected of events) {
                    const event = deliveryEvent(expected.event);
                    const before = bubbled;
                    delivered.length = 0;
                    at(root, expected.path).dispatchEvent(event);
                    equal(delivered.map(item => [item.node, item.handler, item.event]),
                          [[expected.node, expected.handler, expected.event]], label + ": delivery");
                    equal([event.defaultPrevented, bubbled - before],
                          [expected.preventDefault, expected.stopPropagation ? 0 : 1], label + ": modifiers");
                }
            });
        }, event => delivered.push(event));
    }
    fixture((root, adapter) => {
        const [first, second] = cases[0].commits;
        adapter.apply(first.operations);
        const original = root.firstElementChild.children[1];
        const moved = root.firstElementChild.children[2];
        const originalText = original.firstChild;
        adapter.apply(second.operations);
        assert(moved === root.firstElementChild.firstChild, "a move must keep the original element");
        assert(original === root.firstElementChild.lastChild, "reordering siblings preserves existing elements");
        assert(originalText === original.firstChild, "a text update must keep the original text node");
    });
}

function validation() {
    fixture((root, adapter, parent) => {
        adapter.apply([element(1, "div"), element(2, "span", 1), text(3, "Unchanged", 2)]);
        const observer = new MutationObserver(() => {});
        observer.observe(root, { subtree: true, attributes: true, childList: true, characterData: true });
        const inputs = [
            [{ op: "setText", id: 3, value: "Changed" }, property(2, "value", "wrong element")],
            [{ op: "move", id: 1, parent: 2, before: null }],
            [element(4, "script")],
            [attr(2, "onclick", "alert(1)")],
            [attr(2, "href", "ja\nvascript:alert(1)")],
            [attr(2, "title", "🙂".repeat(262145))],
            [{ op: "variable", id: 2, name: "--color", value: { number: 1, unit: "url(x)" } }],
            [{ op: "setText", id: 3, value: "Changed" }, element(4, "div")],
            [{ op: "move", id: 2, parent: 0, before: 3 }],
            [{ op: "remove", id: 1 }, { op: "remove", id: 2 }],
        ];
        for (const input of inputs) {
            throws(() => adapter.apply(input), InvalidBatch, "reject an invalid batch");
            equal(root.textContent, "Unchanged", "rejected batch keeps the old text");
            equal(observer.takeRecords().length, 0, "rejected batch did not mutate the DOM");
        }
        throws(() => new DomRoot(root.firstElementChild, () => {}), RootFault, "reject a nested root");
        throws(() => new DomRoot(parent, () => {}), RootFault, "reject an enclosing root");
        adapter.apply([{ op: "setText", id: 3, value: "Still usable" }]);
        equal(root.textContent, "Still usable", "invalid batch leaves the root live");
        observer.disconnect();

        const moved = root.querySelector("span");
        parent.append(moved);
        throws(() => adapter.apply([attr(2, "title", "outside")]), InvalidBatch, "reject a node moved outside the root");
        assert(!moved.hasAttribute("title"), "ownership failure does not mutate external DOM");
    });
}

// The cases of attribute-cases.json, which attribute-cases.py also runs through the template checker. A srcset
// entry marks its candidate URLs with [[ and ]]: the value is accepted as written (unless "accept" is false) and
// refused with any one of them replaced by data:x.
async function sharedCases() {
    const cases = expandCases(await fetch("/attribute-cases.json").then(response => response.json()));
    fixture((root, adapter) => {
        const operations = [{ op: "element", id: 1, name: "svg", svg: true, parent: 0, before: null }];
        cases.forEach((item, i) => operations.push(
            { op: "element", id: 10 + i, name: item.element, svg: item.svg, parent: item.svg ? 1 : 0, before: null }));
        adapter.apply(operations);
        const html = Array.from(root.children).slice(1);
        const svg = Array.from(root.firstElementChild.children);
        const nodes = cases.map(item => (item.svg ? svg : html).shift());
        cases.forEach((item, i) => {
            const label = JSON.stringify(item);
            const value = item.bare ? "" : item.value;
            if (!item.accept) {
                throws(() => adapter.apply([attr(10 + i, item.name, value)]), InvalidBatch, "refuse " + label);
                return;
            }
            adapter.apply([attr(10 + i, item.name, value)]);
            equal(nodes[i].getAttribute(item.name), value, "accept " + label);
        });
    });
    return cases.length;
}

// The host does not run a root that has a form ancestor, the root itself included: such a root does not open, and a
// root the page moves into a form refuses every batch from then on. The page's form is neither submitted nor reset.
function formAncestor() {
    const form = document.createElement("form");
    form.action = "/never";
    const secret = document.createElement("input");
    secret.name = "secret";
    secret.value = "typed";
    const inner = document.createElement("main");
    inner.id = "form-root";
    form.append(secret, inner);
    const outside = document.createElement("main");
    outside.id = "moved-root";
    document.body.append(form, outside);
    let submits = 0, resets = 0;
    form.addEventListener("submit", event => { ++submits; event.preventDefault(); });
    form.addEventListener("reset", () => ++resets);
    const ui = new UiHost({ document });
    try {
        throws(() => new DomRoot(form, () => {}), RootFault, "a form is not a root");
        throws(() => new DomRoot(inner, () => {}), RootFault, "an element inside a form is not a root");
        equal(ui.openRoot("#form-root"), { error: 3 }, "openRoot refuses an element inside a form");
        form.id = "form-itself";
        equal(ui.openRoot("#form-itself"), { error: 3 }, "openRoot refuses a form");
        equal(inner.childNodes.length, 0, "nothing is mounted inside the form");

        const root = ui.openRoot("#moved-root");
        equal(typeof root, "bigint", "a root outside a form opens");
        equal(ui.commit(root, encodeCommit([element(1, "p"), text(2, "kept", 1)])), undefined, "a commit outside a form");
        form.append(outside);
        // The template would add a field, a submit button and a reset button to the page's form.
        equal(ui.commit(root, encodeCommit([element(3, "input"), element(4, "button"), element(5, "button"),
                                            attr(3, "name", "injected"), attr(5, "type", "reset")])),
              { error: 4 }, "a root moved into a form refuses the next batch");
        equal(ui.commit(root, encodeCommit([text(6, "x", 1)])), { error: 4 }, "and every batch after it");
        equal(outside.textContent, "kept", "what was applied before the move stays, and nothing is added");
        for (const button of outside.querySelectorAll("button")) button.click();
        equal([submits, resets, secret.value], [0, 0, "typed"], "the page's form is neither submitted nor reset");
        document.body.append(outside);
        equal(ui.commit(root, encodeCommit([text(6, "!", 1)])), undefined, "a root moved out of the form applies again");
        ui.closeRoot(root);

        fixture((root, adapter) => {
            adapter.apply([element(1, "button"), attr(1, "formaction", "/next")]);
            equal(root.querySelector("button").getAttribute("formaction"), "/next", "formaction outside a form");
        });
    } finally {
        form.remove();
        outside.remove();
    }
}

// An id is document-wide: a template label whose for names an id the page also has, ahead of the root, labels the
// page's control. Such a label is inert, its children included, and so it is when the template has a control with
// that id of its own. A label of a control inside the root works.
function labelClicks() {
    const page = document.createElement("input");
    page.type = "checkbox";
    page.id = "label-probe";
    document.body.prepend(page);
    try {
        fixture((root, adapter) => {
            adapter.apply([element(1, "input"), element(2, "label"), text(5, "text", 2), element(6, "span", 2),
                           text(7, "child", 6), element(3, "input"), element(4, "label"), element(8, "label"),
                           element(9, "input", 8),
                           attr(1, "type", "checkbox"), attr(1, "id", "label-probe"), attr(2, "for", "label-probe"),
                           attr(3, "type", "checkbox"), attr(3, "id", "label-inner"), attr(4, "for", "label-inner"),
                           attr(8, "for", "label-probe"), attr(9, "type", "checkbox")]);
            const [outer, inner, wrapping] = root.querySelectorAll("label");
            const own = root.querySelector("#label-probe");
            equal(outer.control, page, "the template label names the page's control");
            outer.click();
            equal([page.checked, own.checked], [false, false],
                  "a click on the label changes neither the page's control nor the template's own");
            outer.querySelector("span").click();
            equal([page.checked, own.checked], [false, false], "nor does a click on the label's child");
            const wrapped = wrapping.querySelector("input");
            equal(wrapping.control, page, "a for naming a page id wins over the wrapped control");
            wrapped.click();
            equal([page.checked, wrapped.checked], [false, false], "the control inside such a label is inert too");
            inner.click();
            equal(root.querySelector("#label-inner").checked, true, "a label of a control inside the root works");
        });
    } finally {
        page.remove();
    }
}

// Why a presentation value takes no backslash and no var(): written to the DOM directly, a CSS escape that spells
// url( or image-set(, and var() of a custom property that holds url(), make the browser fetch. The host refuses them.
async function presentationFetches() {
    const NS = "http://www.w3.org/2000/svg";
    const values = ["\\75 rl(/probe-escape-1.png)", "u\\72 l(/probe-escape-2.png)", "\\55RL(/probe-escape-3.png)",
                    "\\69mage-set(url(/probe-escape-4.png) 1x)", "var(--probe)"];
    const expected = ["probe-escape-1.png", "probe-escape-2.png", "probe-escape-3.png", "probe-escape-4.png", "probe-var.png"];
    const svg = document.createElementNS(NS, "svg");
    svg.style.setProperty("--probe", "url(/probe-var.png)");
    document.body.append(svg);
    for (const value of values) {
        const rect = document.createElementNS(NS, "rect");
        rect.setAttribute("width", "10");
        rect.setAttribute("height", "10");
        rect.setAttribute("mask", value);
        svg.append(rect);
        getComputedStyle(rect).maskImage;
    }
    const fetched = () => new Set(performance.getEntriesByType("resource").map(entry => new URL(entry.name).pathname.slice(1)));
    for (let waited = 0; waited < 5000 && !expected.every(name => fetched().has(name)); waited += 100)
        await new Promise(resolve => setTimeout(resolve, 100));
    const seen = fetched();
    equal(expected.filter(name => !seen.has(name)).join(" "), "", "the browser fetches for each probe value");
    svg.remove();
    fixture((root, adapter) => {
        adapter.apply([{ op: "element", id: 1, name: "svg", svg: true, parent: 0, before: null },
                       { op: "element", id: 2, name: "rect", svg: true, parent: 1, before: null }]);
        for (const value of values)
            throws(() => adapter.apply([attr(2, "mask", value)]), InvalidBatch, "refuse mask " + value);
    });
}

// The host refuses the attribute names and URL values the template checker refuses, whatever sent them.
function attributes() {
    const svg = (id, name, parent) => ({ op: "element", id, name, svg: true, parent, before: null });
    fixture((root, adapter) => {
        adapter.apply([
            element(1, "div"), element(2, "a", 1), element(3, "img", 1), element(4, "video", 1),
            element(5, "blockquote", 1), element(6, "form", 1), element(7, "button", 6), element(8, "input", 6),
            element(9, "source", 4), svg(10, "svg", 1), svg(11, "path", 10), svg(12, "use", 10), svg(13, "g", 10),
            svg(14, "symbol", 10), element(15, "input", 1),
        ]);
        const div = root.firstElementChild;
        const selectors = [":scope > a", "img", "video", "blockquote", "form", "button", "form > input", "source",
                           "svg", "path", "use", "g", "symbol", ":scope > input"];
        const node = id => id === 1 ? div : div.querySelector(selectors[id - 2]);
        const observer = new MutationObserver(() => {});
        observer.observe(root, { subtree: true, attributes: true, childList: true, characterData: true });
        const refuse = (operations, label) => {
            throws(() => adapter.apply(operations), InvalidBatch, label);
            equal(observer.takeRecords().length, 0, label + ": the refused batch did not mutate the DOM");
        };
        const names = [
            [1, "onclick"], [1, "ONCLICK"], [1, "onfocus"], [1, "style"], [1, "Style"], [1, "srcdoc"], [1, "is"],
            [2, "ping"], [2, "HREF"], [2, "Href"], [1, "data-FOO"], [1, "data-"], [1, "aria-"], [1, "aria"],
            [12, "xlink:href"], [10, "xmlns"], [1, "pathLength"], [11, "pathlength"], [11, "PathLength"],
            [1, "viewBox"], [1, "viewbox"], [11, "viewBox"],
            [1, "href"], [1, "src"], [1, "formaction"], [4, "srcset"], [1, "fill"], [1, "id.x"], [1, "background"],
            [3, "longdesc"], [1, "dataset"], [1, " title"], [1, "title "], [1, "1d"], [1, ""], [1, 7],
        ];
        for (const [id, name] of names) {
            refuse([attr(id, name, "x")], "refuse the attribute name " + JSON.stringify(name));
            refuse([attr(id, name, null)], "refuse removing the attribute name " + JSON.stringify(name));
        }
        // Refused in the batch that creates the element, too.
        refuse([element(20, "div", 1), attr(20, "onclick", "x")], "refuse a name on a new element");
        refuse([attr(2, "ping", "/a https://example.org/b /c")], "refuse ping with several URLs");

        const urls = [[2, "href"], [3, "src"], [4, "poster"], [5, "cite"], [6, "action"], [7, "formaction"],
                      [8, "formaction"], [8, "src"], [9, "src"], [12, "href"]];
        const refusedUrls = [
            "javascript:alert(1)", "JaVaScRiPt:alert(1)", "data:text/html,x", "vbscript:x", "blob:x", "file:///x",
            " https://example.org/", "\thttps://example.org/", "\u0001javascript:x", "java\nscript:x",
            "java\u0000script:x", "https://example.org/a b", "https:\\\\example.org", "\u007fhttps://example.org/",
        ];
        const allowedUrls = ["https://example.org/", "HTTPS://example.org/", "Http://example.org/", "mailto:a@b.c",
                             "MAILTO:a@b.c", "tel:+15550100", "/relative", "relative/javascript:x", "?q=1", "#part",
                             "", "\u00e9t\u00e9.png"];
        for (const [id, name] of urls) {
            for (const value of refusedUrls)
                refuse([attr(id, name, value)], "refuse " + name + "=" + JSON.stringify(value));
            for (const value of allowedUrls) {
                adapter.apply([attr(id, name, value)]);
                observer.takeRecords();
                equal(node(id).getAttribute(name), value, "accept " + name + "=" + JSON.stringify(value));
            }
        }

        const srcsets = [
            ["/a.png 1x, javascript:alert(1) 2x, /c.png 3x", false],
            ["/a.png 1x, MAILTO:a@b.c 2x", false],
            ["/a.png 1x,tel:1 2x", false],
            ["/a.png 1x, data:image/png;base64,AAAA 2x", false],
            ["/a.png 100w, JAVASCRIPT:x 200w", false],
            ["/a.png 1x,\u0001x.png 2x", false],
            ["/a.png 1x, https://example.org/b.png 2x, /c.png 3x", true],
            ["/a.png 1x,HTTPS://example.org/b.png 2x", true],
            ["/a.png 1x,, b.png 2x,", true],
            ["/a.png (calc(1, 2)), b.png 2x", true],
        ];
        for (const id of [3, 9]) {
            for (const [value, allowed] of srcsets) {
                if (!allowed) {
                    refuse([attr(id, "srcset", value)], "refuse srcset " + JSON.stringify(value));
                    continue;
                }
                adapter.apply([attr(id, "srcset", value)]);
                observer.takeRecords();
                equal(node(id).getAttribute("srcset"), value, "accept srcset " + JSON.stringify(value));
            }
        }

        // Names a valid template sets.
        adapter.apply([
            attr(1, "data-a.b", "x"), attr(1, "aria-c.d", "y"), attr(1, "data-on", "z"), attr(1, "aria-label", "l"),
            attr(1, "hidden", ""), attr(6, "accept-charset", "utf-8"), attr(10, "viewBox", "0 0 1 1"),
            attr(14, "viewBox", "0 0 2 2"), attr(11, "d", "M0 0"), attr(11, "pathLength", "3"),
            attr(11, "stroke-width", "2"),
            attr(13, "fill", "red"), attr(13, "data-k", "1"), attr(10, "class", "icon"), attr(15, "type", "file"),
            attr(15, "accept", "image/*"),
        ]);
        observer.takeRecords();
        equal([div.getAttribute("data-a.b"), div.getAttribute("aria-c.d"), div.getAttribute("data-on"),
               node(10).getAttribute("viewBox"), node(14).getAttribute("viewBox"), node(13).getAttribute("fill"),
               node(11).getAttribute("pathLength")],
              ["x", "y", "z", "0 0 1 1", "0 0 2 2", "red", "3"], "accept the names a template sets");
        adapter.apply([attr(1, "data-a.b", null), attr(10, "viewBox", null)]);
        observer.takeRecords();
        assert(!div.hasAttribute("data-a.b") && !node(10).hasAttribute("viewBox"),
               "remove an accepted attribute");

        for (const name of ["innerHTML", "outerHTML", "srcdoc", "href", "textContent", "Value"])
            refuse([property(15, name, "x")], "refuse the DOM property " + name);
        observer.disconnect();
        adapter.apply([attr(1, "title", "still usable")]);
        equal(div.getAttribute("title"), "still usable", "a refused batch leaves the root live");
    });
}

function siblingMoves() {
    const move = (id, parent, before) => ({ op: "move", id, parent, before });
    fixture((root, adapter, page) => {
        adapter.apply([element(1, "div"), element(2, "div"), text(3, "a", 1), text(4, "b", 1),
                       text(5, "c", 1), text(6, "d", 2)]);
        const [left, right] = root.children;
        const [a, b, c] = left.childNodes;
        const d = right.firstChild;
        adapter.apply([move(6, 1, 3), move(5, 1, 3), move(4, 1, 3)]);
        equal(left.textContent, "dcba", "a move from another parent can start a run");
        assert(left.firstChild === d && left.lastChild === a, "sibling moves retain the nodes");
        const observer = new MutationObserver(() => {});
        observer.observe(root, { subtree: true, childList: true });
        for (const last of [move(3, 1, 3), move(99, 1, 3), move(4, 2, 3), move(4, 1, 2), move(1, 1, 3)]) {
            throws(() => adapter.apply([move(6, 1, 3), last]), InvalidBatch, "check the next move in full");
            equal(observer.takeRecords().length, 0, "a bad last move prevents every earlier move");
        }
        observer.disconnect();
        page.append(b);
        throws(() => adapter.apply([move(6, 1, 3), move(4, 1, 3)]), InvalidBatch, "check each moving node");
        let reads = 0;
        const later = { op: "move", id: 5, parent: 1, get before() { ++reads; page.append(a); return 3; } };
        throws(() => adapter.apply([move(6, 1, 3), later]), InvalidBatch, "a getter detached the shared anchor");
        assert(reads === 1 && left.firstChild === d && left.lastChild === c, "getters finish before validation");
    });
}

// Each field is read once: a value that changes between reads cannot pass validation and then be applied.
function snapshots() {
    fixture((root, adapter) => {
        adapter.apply([element(1, "a"), element(2, "div"), text(3, "t", 2)]);
        let reads = 0;
        const flip = { op: "attribute", id: 1, name: "href", get value() { return reads++ < 1 ? "/ok" : "javascript:x"; } };
        adapter.apply([flip]);
        equal([reads, root.querySelector("a").getAttribute("href")], [1, "/ok"], "the value read once is the one applied");
        let kinds = 0;
        const shifty = { get op() { return kinds++ ? "remove" : "attribute"; }, id: 1, name: "title", value: "t" };
        adapter.apply([shifty]);
        equal([kinds, root.querySelector("a").getAttribute("title")], [1, "t"], "the operation kind is read once");
        let units = 0;
        const unit = { number: 1, get unit() { return units++ ? "url(x)" : "px"; } };
        adapter.apply([{ op: "variable", id: 2, name: "--gap", value: unit }]);
        equal([units, root.children[1].style.getPropertyValue("--gap")], [1, "1px"], "a custom property is read once");
        const listed = new Proxy([attr(1, "title", "p")], {});
        adapter.apply(listed);
        equal(root.querySelector("a").getAttribute("title"), "p", "a proxied list applies");

        const observer = new MutationObserver(() => {});
        observer.observe(root, { subtree: true, attributes: true, childList: true, characterData: true });
        const wrong = [
            [{ op: "element", id: "4", name: "div", svg: false, parent: 0, before: null }],
            [{ op: "element", id: 4, name: new String("div"), svg: false, parent: 0, before: null }],
            [{ op: "element", id: 4, name: "div", svg: 0, parent: 0, before: null }],
            [{ op: "element", id: 4, name: "div", svg: false, parent: "0", before: null }],
            [{ op: "element", id: 4, name: "div", svg: false, parent: 0, before: "2" }],
            [{ op: "element", id: 4.5, name: "div", svg: false, parent: 0, before: null }],
            [{ op: "text", id: 4, value: ["t"], parent: 0, before: null }],
            [{ op: "setText", id: 3, value: 5 }],
            [{ op: "attribute", id: 1, name: "title", value: 5 }],
            [{ op: "attribute", id: 1, name: "title", value: { toString: () => "t" } }],
            [{ op: "attribute", id: 1, name: new String("title"), value: "t" }],
            [{ op: "attribute", id: 1n, name: "title", value: "t" }],
            [{ op: "variable", id: 2, name: "--gap", value: { number: "1", unit: "px" } }],
            [{ op: "variable", id: 2, name: "--gap", value: 1 }],
            [{ op: "handler", id: 1, event: "click", handler: "1", preventDefault: false, stopPropagation: false }],
            [{ op: "handler", id: 1, event: "click", handler: 1, preventDefault: "true", stopPropagation: false }],
            [{ op: "property", id: 1, name: "value", value: 1 }],
            [{ op: new String("remove"), id: 1 }],
            [{ op: "__proto__", id: 1 }],
            [{ op: "constructor", id: 1 }],
            [null], ["attribute"],
        ];
        for (const input of wrong) {
            throws(() => adapter.apply(input), InvalidBatch, "refuse " + JSON.stringify(input, (_, v) =>
                typeof v === "bigint" ? v + "n" : v));
            equal(observer.takeRecords().length, 0, "a refused batch did not mutate the DOM");
        }
        observer.disconnect();
    });
}

function handlers() {
    const events = [];
    fixture((root, adapter, parent) => {
        adapter.apply([element(1, "button")]);
        const button = root.firstElementChild;
        let bubbled = 0;
        parent.addEventListener("click", () => bubbled += 1);
        adapter.apply([handler(1, "click", 7, true, true)]);
        adapter.apply([handler(1, "click", 8, true, true)]);
        equal(adapter.stats().listeners, 1, "new handler reuses the listener");
        const event = new MouseEvent("click", { bubbles: true, cancelable: true, detail: 2, shiftKey: true });
        button.dispatchEvent(event);
        assert(event.defaultPrevented, "prevent_default is applied before delivery");
        equal(bubbled, 0, "stop_propagation keeps the event from ancestors");
        equal(events.length, 1, "one click is delivered");
        equal([events[0].node, events[0].handler, events[0].event, events[0].fields.detail,
               events[0].fields.modifiers.shift], [1, 8, "click", 2, true], "listener uses the new handler");
        assert(Object.isFrozen(events[0].fields) && Object.isFrozen(events[0].fields.modifiers),
               "event records contain immutable snapshots");
        adapter.apply([handler(1, "click", null)]);
        button.dispatchEvent(new MouseEvent("click", { bubbles: true }));
        equal([events.length, bubbled, adapter.stats().listeners], [1, 1, 0], "removing a handler removes its behavior");
    }, event => events.push(event));

    const order = [];
    fixture((root, adapter) => {
        adapter.apply([element(1, "div"), element(2, "button", 1),
                       { ...handler(1, "click", 10), capture: true, passive: true, once: true },
                       handler(2, "click", 11)]);
        const button = root.querySelector("button");
        button.dispatchEvent(deliveryEvent("click"));
        button.dispatchEvent(deliveryEvent("click"));
        equal(order, [10, 11, 11], "capture runs before target and once consumes the first listener");
        equal(adapter.stats().listeners, 1, "a consumed listener is no longer installed");
        adapter.apply([{ ...handler(1, "click", 12), capture: true }]);
        adapter.apply([handler(1, "click", 13)]);
        button.dispatchEvent(deliveryEvent("click"));
        equal(order, [10, 11, 11, 11, 13], "capture is removed before replacing a listener");
    }, event => order.push(event.handler));
}

function controls() {
    fixture((root, adapter) => {
        adapter.apply([
            element(1, "div"), element(2, "input", 1), element(3, "input", 1),
            property(2, "value", "one two"),
        ]);
        const parent = root.firstElementChild;
        const input = parent.firstElementChild;
        const descriptor = Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, "value");
        let writes = 0;
        Object.defineProperty(input, "value", {
            get: () => descriptor.get.call(input),
            set: value => {
                writes += 1;
                descriptor.set.call(input, value);
            },
        });
        input.focus();
        input.setSelectionRange(3, 7, "backward");
        adapter.apply([property(2, "value", "one two")]);
        equal(writes, 0, "equal property write is skipped");
        adapter.apply([property(2, "value", "four")]);
        equal([input.selectionStart, input.selectionEnd, input.selectionDirection], [3, 4, "backward"],
              "a shorter value clamps the focused selection");
        adapter.apply([{ op: "move", id: 2, parent: 1, before: null }]);
        assert(document.activeElement === input && parent.lastChild === input, "moving a focused input keeps its identity and focus");
        equal([input.selectionStart, input.selectionEnd], [3, 4], "moving the input preserves its selection");
        Object.defineProperty(parent, "moveBefore", { value: undefined });
        adapter.apply([{ op: "move", id: 2, parent: 1, before: 3 }]);
        assert(document.activeElement === input && parent.firstChild === input, "fallback retains focus and node identity");
        equal([input.selectionStart, input.selectionEnd], [3, 4], "fallback restores the selection");

        input.dispatchEvent(new CompositionEvent("compositionstart", { bubbles: true }));
        descriptor.set.call(input, "draft");
        adapter.apply([property(2, "value", "old")]);
        adapter.apply([property(2, "value", "new")]);
        equal(input.value, "draft", "an injected composition defers property writes");
        input.dispatchEvent(new CompositionEvent("compositionend", { bubbles: true }));
        equal(input.value, "new", "composition ends with the latest requested value");

        input.dispatchEvent(new CompositionEvent("compositionstart", { bubbles: true }));
        descriptor.set.call(input, "local");
        adapter.apply([property(2, "value", "discard")]);
        adapter.apply([property(2, "value", "local")]);
        const before = writes;
        input.dispatchEvent(new CompositionEvent("compositionend", { bubbles: true }));
        equal([input.value, writes], ["local", before], "the latest equal value supersedes a queued older write");

        adapter.apply([{ op: "variable", id: 2, name: "--gap", value: { number: 2, unit: "rem" } }]);
        equal(input.style.getPropertyValue("--gap"), "2rem", "typed numeric custom property");
        equal(getComputedStyle(input).getPropertyValue("--gap").trim(), "2rem", "custom property applies under CSP");
        adapter.apply([{ op: "variable", id: 2, name: "--gap", value: null }]);
        equal(input.style.getPropertyValue("--gap"), "", "remove a custom property");
    });
}

function hostFailure() {
    const events = [];
    fixture((root, adapter) => {
        adapter.apply([
            element(1, "p"), text(2, "Before", 1), element(3, "input"),
            attr(3, "type", "file"), handler(3, "input", 7),
        ]);
        const old = root.lastElementChild;
        throws(() => adapter.apply([{ op: "setText", id: 2, value: "After" }, property(3, "value", "file")]),
               RootFault, "a real property setter failure faults the root");
        equal(root.textContent, "After", "host failure does not roll back earlier mutations");
        throws(() => adapter.apply([]), RootFault, "a faulted root rejects commits");
        old.dispatchEvent(new InputEvent("input", { bubbles: true }));
        equal(events.length, 0, "fault suppresses old callbacks");
        adapter.reset();
        equal(root.childNodes.length, 0, "reset empties the root");
        adapter.apply([element(1, "button"), handler(1, "click", 9)]);
        root.firstElementChild.dispatchEvent(new MouseEvent("click", { bubbles: true }));
        equal(events[0].handler, 9, "a fresh commit after reset can deliver events");
        old.dispatchEvent(new InputEvent("input", { bubbles: true }));
        equal(events.length, 1, "reset detaches old listeners");
    }, event => events.push(event));
}

async function postCommit() {
    const parent = document.createElement("div");
    document.body.append(parent);
    const events = [];
    const adapter = new DomRoot(parent, event => events.push([event.fields.value, parent.firstChild.data]));
    try {
        adapter.apply([text(1, "Before"), element(2, "input"), handler(2, "input", 5)]);
        const input = parent.lastElementChild;
        const value = Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, "value");
        Object.defineProperty(input, "value", {
            get: () => value.get.call(input),
            set: text => {
                value.set.call(input, text);
                input.dispatchEvent(new InputEvent("input", { bubbles: true }));
            },
        });
        adapter.apply([{ op: "setText", id: 1, value: "After" }, property(2, "value", "input")]);
        equal(events, [], "callbacks raised during DOM mutations are queued");
        await Promise.resolve();
        equal(events, [["input", "After"]], "callback runs after the whole batch");
        adapter.apply([property(2, "value", "unused after reset")]);
        adapter.reset();
        await Promise.resolve();
        equal(events.length, 1, "reset invalidates pending callbacks");
    } finally {
        adapter.close();
        parent.remove();
    }
}

// Names are document-wide, as in HTML: a named form shadows the document's members and a form's controls the
// form's own. The adapter keeps working whatever a template names its forms, controls and elements.
const SHADOWED = [
    "createElement", "createElementNS", "createTextNode", "querySelector", "getElementById", "body",
    "documentElement", "children", "parentNode", "attributes", "nodeName", "activeElement", "ownerDocument",
    "insertBefore", "removeChild", "contains", "getRootNode", "nextSibling", "nodeType", "namespaceURI",
    "setAttribute", "removeAttribute", "replaceChildren", "getBoundingClientRect", "scrollTop", "scrollLeft",
    "moveBefore", "style", "focus", "addEventListener", "removeEventListener", "remove", "elements", "action",
];

function namedAccess() {
    const churn = (adapter, root, label) => {
        // Create, move, write and remove nodes, inside the named form too.
        adapter.apply([
            element(90, "div"), element(91, "span", 90), text(92, "x", 91), element(93, "input", 2),
            attr(90, "title", "t"), { op: "variable", id: 2, name: "--gap", value: { number: 1, unit: "px" } },
            handler(2, "click", 5), handler(2, "scroll", 6),
        ]);
        adapter.apply([{ op: "move", id: 91, parent: 2, before: null }, { op: "move", id: 93, parent: 90, before: null },
                       attr(2, "title", "form")]);
        root.querySelector("form").dispatchEvent(new MouseEvent("click", { bubbles: true }));
        root.querySelector("form").dispatchEvent(new Event("scroll"));
        adapter.apply([{ op: "remove", id: 90 }, { op: "remove", id: 91 },
                       { op: "variable", id: 2, name: "--gap", value: null }, handler(2, "click", null)]);
        equal([root.querySelector("form").getAttribute("title"), root.querySelectorAll("span, input").length],
              ["form", 1], label);
    };
    for (const name of SHADOWED) {
        const events = [];
        fixture((root, adapter) => {
            adapter.apply([
                element(1, "div"), element(2, "form", 1), element(3, "input", 2), element(4, "img", 1),
                element(5, "button", 2),
                attr(2, "name", name), attr(2, "id", "f-" + name), attr(3, "name", name), attr(4, "id", name),
                attr(4, "alt", ""), attr(5, "name", name), attr(5, "id", name + "-b"),
            ]);
            churn(adapter, root, "commits after a form and controls named " + name);
            assert(events.length === 2 && events.every(event => event.node === 2), "events on a form with a control named " + name);
            adapter.reset();
            adapter.apply([element(1, "p"), text(2, "fresh", 1)]);
            equal(root.textContent, "fresh", "reset after a form named " + name);
        }, event => events.push(event));
    }

    // A template form whose controls shadow every member the adapter calls on the form: each operation on it works.
    const formEvents = [];
    fixture((root, adapter) => {
        adapter.apply([element(1, "div"), element(2, "form", 1),
                       ...SHADOWED.map((_, i) => element(10 + i, "input", 2)),
                       ...SHADOWED.map((name, i) => attr(10 + i, "name", name)),
                       attr(2, "title", "named"), { op: "variable", id: 2, name: "--gap", value: { number: 1, unit: "px" } },
                       handler(2, "click", 7)]);
        const form = root.querySelector("form");
        adapter.apply([element(200, "input", 2), { op: "move", id: 200, parent: 2, before: 10 }]);
        const input = form.firstElementChild;
        equal(input.name, "", "a move inside a form with shadowing controls");
        input.focus();
        // The control named moveBefore shadows the form's, so this move takes the fallback.
        adapter.apply([{ op: "move", id: 200, parent: 2, before: null }]);
        assert(document.activeElement === input, "the fallback move keeps focus inside a form with shadowing controls");
        equal(form.lastElementChild, input, "the fallback move places the control last");
        form.dispatchEvent(new MouseEvent("click", { bubbles: true }));
        equal(formEvents.length, 1, "an event on a form with shadowing controls");
        adapter.apply([{ op: "remove", id: 200 }, { op: "remove", id: 10 }, attr(2, "title", null),
                       { op: "variable", id: 2, name: "--gap", value: null }, handler(2, "click", null)]);
        const style = Object.getOwnPropertyDescriptor(HTMLElement.prototype, "style").get.call(form);
        equal([root.querySelectorAll("form input").length, form.hasAttribute("title"), style.getPropertyValue("--gap")],
              [SHADOWED.length - 1, false, ""], "removals and writes on a form with shadowing controls");
        adapter.apply([{ op: "remove", id: 2 }]);
        equal(root.querySelector("form"), null, "removing a form with shadowing controls");
        adapter.apply([element(3, "form", 1), ...SHADOWED.map((_, i) => element(100 + i, "input", 3)),
                       ...SHADOWED.map((name, i) => attr(100 + i, "name", name))]);
        adapter.reset();
        equal(root.childNodes.length, 0, "reset empties a root holding a form with shadowing controls");
    }, event => formEvents.push(event));
}

function clickPositions() {
    const app = document.createElement("main");
    app.id = "position-test";
    document.body.append(app);
    const ui = new UiHost();
    try {
        for (const positions of [true, false, true]) {
            const root = ui.openRoot("#position-test", positions ? {} : { clickPositions: false });
            equal(ui.commit(root, encodeCommit([element(1, "button"), handler(1, "click", 1),
                                                handler(1, "dblclick", 2), handler(1, "pointerdown", 3)])),
                  undefined, "install position listeners");
            const button = app.firstElementChild;
            const { left, top } = button.getBoundingClientRect();
            const init = { clientX: 83, clientY: 47, ctrlKey: true, button: 1, detail: 2 };
            button.dispatchEvent(new MouseEvent("click", init));
            button.dispatchEvent(new MouseEvent("dblclick", init));
            button.dispatchEvent(new PointerEvent("pointerdown", { ...init, pointerType: "pen" }));
            const controller = new AbortController();
            const bytes = ui.nextEvents(root, 3, { signal: controller.signal });
            controller.abort();
            equal([...ui.nextEvents(root, 3)], [...bytes], "a cancelled batch keeps its positions");
            const [single, double, pointer] = decodeEvents(bytes);
            const x = init.clientX - left;
            const y = init.clientY - top;
            for (const { fields } of [single, double]) {
                equal([fields.x, fields.y, fields.button, fields.detail, fields.modifiers.ctrl],
                      [positions ? x : 0, positions ? y : 0, 1, 2, true], "only the requested click fields change");
            }
            equal([pointer.fields.x, pointer.fields.y, pointer.fields.kind], [x, y, "pen"], "pointer positions remain");
            ui.closeRoot(root);
        }
    } finally {
        app.remove();
    }
}

// A root mounted in a shadow tree: the UI host opens it, applies a batch, delivers an event and moves the focus,
// and a template label does not reach a page element with the same id.
async function shadowTree() {
    const page = document.createElement("input");
    page.type = "checkbox";
    page.id = "shadow-probe";
    document.body.prepend(page);
    const container = document.createElement("div");
    document.body.append(container);
    const shadow = container.attachShadow({ mode: "open" });
    const app = document.createElement("main");
    app.id = "app";
    shadow.append(app);
    const ui = new UiHost({ document: shadow });
    const root = ui.openRoot("#app");
    try {
        equal(typeof root, "bigint", "openRoot finds an element of a shadow root");
        equal(ui.commit(root, encodeCommit([element(1, "label"), element(2, "button"), attr(1, "for", "shadow-probe"),
                                            attr(2, "id", "shadow-button"), handler(2, "click", 1)])),
              undefined, "a commit into a shadow root");
        equal(ui.focus(root, "shadow-button"), undefined, "focus finds an element of the shadow root");
        const button = app.querySelector("button");
        assert(shadow.activeElement === button, "focus moved inside the shadow root");
        button.click();
        const events = ui.nextEvents(root, 8);
        assert(events instanceof Uint8Array && events.length > 0, "an event is delivered from a shadow root");
        const label = app.querySelector("label");
        equal(label.control, null, "a label in a shadow tree does not name a page element");
        label.click();
        equal(page.checked, false, "a click on that label leaves the page's control unchanged");
    } finally {
        ui.closeRoot(root);
        container.remove();
        page.remove();
    }
}

// UiHost and HistoryHost keep working when the page's named elements shadow the document's and the window's members.
async function namedAccessServices() {
    const container = document.createElement("div");
    container.id = "services";
    document.body.append(container);
    const history = new HistoryHost();
    const ui = new UiHost({ limits: { queuedEvents: 1 } });
    const root = ui.openRoot("#services");
    try {
        const operations = [element(1, "div"), ...SHADOWED.map((_, i) => element(10 + i, "form", 1)),
                            element(2, "input", 1), element(3, "button", 1)];
        SHADOWED.forEach((name, i) => operations.push(attr(10 + i, "name", name), attr(10 + i, "id", "w-" + name)));
        operations.push(attr(2, "id", "removeEventListener"), attr(2, "name", "setAttribute"), attr(3, "id", "target"),
                        handler(3, "click", 1), handler(3, "dblclick", 2));
        equal(ui.commit(root, encodeCommit(operations)), undefined, "commit forms named after document members");
        equal(ui.openRoot("#elsewhere"), { error: 1 }, "openRoot queries a document with named forms");
        equal(ui.focus(root, "target"), undefined, "focus finds an element of a document with named forms");
        const active = Object.getOwnPropertyDescriptor(Document.prototype, "activeElement").get.call(document);
        assert(active === container.querySelector("#target"), "focus moved");
        const button = container.querySelector("#target");
        button.dispatchEvent(new MouseEvent("click", { bubbles: true }));
        button.dispatchEvent(new MouseEvent("dblclick", { bubbles: true }));
        assert(container.hasAttribute("data-neura-overloaded"), "an overloaded root is marked");
        ui.nextEvents(root, 8);
        assert(!container.hasAttribute("data-neura-overloaded"), "the mark is removed");
        equal(ui.commit(root, encodeCommit([{ op: "remove", id: 1 }, element(4, "p")])), undefined, "a later commit");
    } finally {
        ui.closeRoot(root);
        history.close();
        container.remove();
    }
}

function adoptServerPage() {
    const events = [];
    fixture((root, adapter) => {
        root.setAttribute("data-neura-ssr", "");
        root.innerHTML = '<button id="add">Part <!--n-->7</button>';
        const button = root.firstChild;
        const count = button.lastChild;
        const first = [element(1, "button"), text(2, "Part ", 1), text(3, "7", 1),
                       attr(1, "id", "add"), handler(1, "click", 4)];
        throws(() => adapter.apply([...first, attr(1, "onclick", "bad")]), InvalidBatch, "validate before adopting");
        assert(root.firstChild === button && root.hasAttribute("data-neura-ssr"), "refused adoption leaves markup");
        adapter.apply(first);
        assert(root.firstChild === button && button.lastChild === count, "the browser adopts the original DOM nodes");
        equal(adapter.stats(), { nodes: 3, listeners: 1 }, "server nodes have ordinary ids and handlers");
        button.click();
        equal(events.map(event => event.handler), [4], "adopted buttons dispatch once");
        adapter.apply([{ op: "setText", id: 3, value: "8" }]);
        assert(root.firstChild === button && count.data === "8", "a later commit updates the adopted text");
    }, event => events.push(event));
    for (const stale of ['<p>Old</p>', '<p class="extra">New</p>', '<div>New</div>', '<p>New</p>extra']) {
        fixture((root, adapter) => {
            root.setAttribute("data-neura-ssr", "");
            root.innerHTML = stale;
            const old = root.firstChild;
            adapter.apply([element(1, "p"), text(2, "New", 1)]);
            equal(root.innerHTML, "<p>New</p>", "a divergent page is replaced exactly once");
            assert(root.firstChild !== old, "no stale nodes are reused");
        });
    }
}

// Typed page routes encode their fields before handing the URL to the host.
function pageRoutes() {
    const original = location.href;
    for (const mode of ["hash", "history"]) {
        const host = new HistoryHost({ mode, base: "/catalog/", encoded: true });
        try {
            for (const route of ["/search/a%2Fb?tab=%E2%9C%93%3F%20%25", "/search/!.", "/search/!..", "/search/%21"]) {
                const url = mode === "hash" ? "#" + route : "/catalog" + route;
                equal(host.link(route), url, mode + " preserves a typed href");
                equal(host.push(route), route, mode + " push preserves percent-encoded fields");
                equal(mode === "hash" ? location.hash : location.pathname + location.search, url,
                      mode + " writes a canonical URL");
                history.replaceState(null, "", original);
                history.replaceState(null, "", url);
                equal(host.current(), route, mode + " reads a typed deep link");
                equal(host.replace("/"), "/", mode + " replaces a route");
            }
        } finally {
            history.replaceState(null, "", original);
            host.close();
        }
    }
    const plain = new HistoryHost();
    try {
        equal(plain.replace("/café"), "/café", "plain text paths still round-trip");
    } finally {
        history.replaceState(null, "", original);
        plain.close();
    }
}

function assets() {
    const base = new URL("/bundle/", location.href).href;
    const operations = [
        element(1, "div"), element(2, "img", 1), element(3, "video", 1), element(4, "a", 1),
        { op: "element", id: 5, name: "svg", svg: true, parent: 1, before: null },
        { op: "element", id: 6, name: "use", svg: true, parent: 5, before: null },
        attr(2, "src", "assets/0a.png"), attr(2, "alt", "assets/0a.png"),
        attr(2, "srcset", "assets/1b.png 1x,assets/2c,d.png 2x, https://example.org/e.png 3x"),
        attr(3, "poster", "assets/3f.png"), attr(4, "href", "assets/route"), attr(6, "href", "assets/4g.svg#tick"),
    ];
    const read = root => {
        const [img, video, a] = root.firstElementChild.children;
        const use = root.querySelector("use");
        return [img.getAttribute("src"), img.getAttribute("alt"), img.getAttribute("srcset"),
                video.getAttribute("poster"), a.getAttribute("href"), use.getAttribute("href")];
    };
    const parent = document.createElement("div");
    document.body.append(parent);
    const adapter = new DomRoot(parent, () => {}, { assetBase: base });
    try {
        adapter.apply(operations);
        equal(read(parent), [
            base + "assets/0a.png", "assets/0a.png",
            base + "assets/1b.png 1x," + base + "assets/2c,d.png 2x, https://example.org/e.png 3x",
            base + "assets/3f.png", "assets/route", base + "assets/4g.svg#tick",
        ], "bundled media files resolve against the bundle; links and text do not");
    } finally {
        adapter.close();
        parent.remove();
    }
    fixture((root, plain) => {
        plain.apply(operations);
        equal(read(root)[0], "assets/0a.png", "without a bundle base the value is written as committed");
    });
}

const tests = [batches, validation, snapshots, siblingMoves, sharedCases, presentationFetches, formAncestor,
               labelClicks, attributes, namedAccess, namedAccessServices, pageRoutes, adoptServerPage, shadowTree,
               handlers, controls, hostFailure, postCommit, assets, clickPositions];
let report;
try {
    for (const test of tests) await test();
    report = { passed: tests.map(test => test.name), preservingMove: typeof Element.prototype.moveBefore === "function" };
} catch (error) {
    // A long tree comparison is cut, not lost.
    report = { error: (error.stack + (error.cause ? "\n" + error.cause.stack : "")).slice(0, 16000) };
}
await fetch("/result" + location.search, {
    method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify(report),
});
