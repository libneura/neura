// Applies decoded UI commit operations to one browser root.
const SVG = "http://www.w3.org/2000/svg";
const MAX_NODES = 100_000;
const MAX_TEXT_BYTES = 1024 * 1024;
const ROOT = 0;

const HTML_ELEMENTS = new Set((
    "main section article aside header footer nav address search hgroup h1 h2 h3 h4 h5 h6 " +
    "div p hr pre blockquote ol ul menu li dl dt dd figure figcaption " +
    "a em strong small s cite q dfn abbr data time code var samp kbd sub sup i b u mark bdi bdo " +
    "span br wbr ruby rt rp ins del img picture source audio video track " +
    "table caption colgroup col thead tbody tfoot tr th td " +
    "form label input button select optgroup option textarea output progress meter fieldset legend datalist " +
    "details summary dialog"
).split(" "));
const SVG_ELEMENTS = new Set((
    "svg g path circle ellipse line polyline polygon rect text tspan title desc defs use symbol " +
    "linearGradient radialGradient stop clipPath mask"
).split(" "));
// The attributes a template may set, as the template checker allows them (src/neura-ir/html_bindings.inc,
// src/neura-ir/lowering_ui.inc and src/parser/html_template.cpp). tests/apps/ui-ops/host-rules.py fails when
// these tables and the checker's differ.
const words = text => new Set(text.split(" "));
const GLOBAL_ATTRIBUTES = words(
    "id class title lang dir hidden tabindex role inert autofocus enterkeyhint inputmode spellcheck translate");
const SVG_PRESENTATION = words(
    "fill fill-opacity fill-rule stroke stroke-width stroke-opacity stroke-linecap stroke-linejoin " +
    "stroke-miterlimit stroke-dasharray stroke-dashoffset opacity transform clip-path mask color " +
    "font-size font-family text-anchor dominant-baseline visibility display");
const HTML_ATTRIBUTES = new Map([
    ["a", "href target rel download hreflang type referrerpolicy"],
    ["audio", "src controls loop muted preload crossorigin"],
    ["blockquote", "cite"],
    ["button", "type name value disabled formaction formenctype formmethod formnovalidate formtarget"],
    ["col", "span"], ["colgroup", "span"], ["data", "value"], ["del", "cite datetime"], ["details", "open name"],
    ["dialog", "open"], ["fieldset", "disabled name"],
    ["form", "accept-charset action autocomplete enctype method name novalidate rel target"],
    ["img", "src srcset sizes alt width height loading decoding crossorigin referrerpolicy fetchpriority"],
    ["input", "type name value placeholder disabled checked readonly required multiple accept alt autocomplete " +
              "capture dirname formaction formenctype formmethod formnovalidate formtarget height width " +
              "list max maxlength min minlength pattern size src step"],
    ["ins", "cite datetime"], ["label", "for"], ["li", "value"], ["meter", "value min max low high optimum"],
    ["ol", "reversed start type"], ["optgroup", "label disabled"], ["option", "value label disabled selected"],
    ["output", "for name"], ["progress", "max value"], ["q", "cite"],
    ["select", "name autocomplete disabled multiple required size"],
    ["source", "src srcset sizes media type width height"],
    ["td", "colspan rowspan headers"],
    ["textarea", "name value placeholder disabled readonly required maxlength minlength rows cols wrap " +
                 "autocomplete dirname"],
    ["th", "colspan rowspan headers scope abbr"], ["time", "datetime"],
    ["track", "src kind srclang label default"],
    ["video", "src poster controls loop muted playsinline preload width height crossorigin"],
].map(([tag, names]) => [tag, words(names)]));
const SVG_ATTRIBUTES = new Map([
    ["svg", "viewBox width height x y"],
    ["path", "d pathLength"], ["rect", "x y width height rx ry pathLength"],
    ["circle", "cx cy r pathLength"], ["ellipse", "cx cy rx ry pathLength"],
    ["line", "x1 y1 x2 y2 pathLength"], ["polygon", "points pathLength"], ["polyline", "points pathLength"],
    ["text", "x y dx dy rotate"], ["tspan", "x y dx dy rotate"], ["use", "href x y width height"],
    ["symbol", "viewBox x y width height"],
    ["linearGradient", "x1 y1 x2 y2 href"], ["radialGradient", "cx cy r fx fy fr href"],
    ["stop", "offset stop-color stop-opacity"], ["mask", "x y width height"],
].map(([tag, names]) => [tag, words(names)]));
// Any name longer than one of these prefixes; such a name may also hold dots.
const ATTRIBUTE_PREFIXES = ["aria-", "data-"];
// The names with a capital letter, on an SVG element. Every other name is lowercase.
const SVG_CASED_ATTRIBUTES = words("viewBox pathLength");
const URL_ATTRIBUTES = words("href src poster cite action formaction");
// The functions an SVG presentation value may call, in ASCII lowercase; url only as url(#name).
const PRESENTATION_FUNCTIONS = words(
    "url rgb rgba hsl hsla hwb lab lch oklab oklch color color-mix matrix translate translatex translatey scale " +
    "scalex scaley rotate skew skewx skewy blur brightness contrast drop-shadow grayscale hue-rotate invert opacity " +
    "saturate sepia calc min max clamp");
const URL_SCHEMES = words("http https mailto tel");
// Schemes a srcset candidate may not use, of those URL_SCHEMES allows.
const SRCSET_REFUSED_SCHEMES = words("mailto tel");
const CSS_UNITS = new Set(["", "%", "px", "em", "rem", "ch", "vw", "vh", "cm", "mm", "in", "pt", "pc"]);
const PROPERTIES = new Map([
    ["value", { type: "string", tags: ["input", "textarea", "select"] }],
    ["checked", { type: "boolean", tags: ["input"] }],
    ["indeterminate", { type: "boolean", tags: ["input"] }],
    ["selected", { type: "boolean", tags: ["option"] }],
    ["open", { type: "boolean", tags: ["details", "dialog"] }],
]);
const EVENTS = new Map([
    ["click", [true, true]], ["dblclick", [true, true]], ["input", [false, true]],
    ["change", [false, true]], ["submit", [true, true]], ["keydown", [true, true]],
    ["keyup", [true, true]], ["focus", [false, false]], ["blur", [false, false]],
    ["pointerdown", [true, true]], ["pointerup", [false, true]], ["pointermove", [false, true]],
    ["scroll", [false, false]], ["toggle", [false, false]], ["close", [false, false]],
]);
const EVENT_ELEMENTS = new Map([
    ["input", ["input", "select", "textarea"]], ["change", ["input", "select", "textarea"]],
    ["submit", ["form"]], ["toggle", ["details", "dialog"]], ["close", ["dialog"]],
]);
const PHASE = new Map([
    ["remove", 0],
    ["element", 1], ["text", 1], ["move", 1],
    ["setText", 2], ["attribute", 2], ["variable", 2],
    ["handler", 3],
    ["property", 4],
]);
// Media attributes whose bundled files the compiler names "assets/<digest>.<extension>", relative to the bundle.
const ASSET_ATTRIBUTES = new Map([
    ["src", ["img", "source", "video", "audio", "track"]], ["poster", ["video"]], ["srcset", ["img", "source"]],
]);
const ASSET_PREFIX = "assets/";
const ACTIVE_ROOTS = new Set();
const encoder = new TextEncoder();

// A template names forms and controls freely, as HTML pages do, and in HTML a name is document-wide: a form's
// controls shadow the form's own members (a control named "insertBefore" hides form.insertBefore), and named forms
// and images shadow the document's (a <form name="createElement"> hides document.createElement). The adapter
// therefore reads and calls every DOM member it uses through the interface that defines it, as the interface was
// when this module loaded. Outside a browser (Node loads this module for the encodings' tests) the interfaces
// are absent and these functions are never called.
const apply = Reflect.apply;
const prototypeOf = name => globalThis[name]?.prototype;
const method = (name, member) => {
    const fn = prototypeOf(name)?.[member];
    return (self, ...args) => apply(fn, self, args);
};
const getter = (name, member) => {
    const prototype = prototypeOf(name);
    const get = prototype && Object.getOwnPropertyDescriptor(prototype, member)?.get;
    return self => apply(get, self, []);
};
const DocumentFragmentType = globalThis.DocumentFragment;
// A member of Document or of DocumentFragment, called as the receiver's own interface defines it.
const byReceiver = (onDocument, onFragment) => (self, ...args) =>
    DocumentFragmentType && self instanceof DocumentFragmentType ? onFragment(self, ...args) : onDocument(self, ...args);
const dom = Object.freeze({
    nodeType: getter("Node", "nodeType"),
    nodeValue: getter("Node", "nodeValue"),
    firstChild: getter("Node", "firstChild"),
    localName: getter("Element", "localName"),
    optionValue: getter("HTMLOptionElement", "value"),
    getAttribute: method("Element", "getAttribute"),
    getAttributeNames: method("Element", "getAttributeNames"),
    parentNode: getter("Node", "parentNode"),
    nextSibling: getter("Node", "nextSibling"),
    ownerDocument: getter("Node", "ownerDocument"),
    contains: method("Node", "contains"),
    insertBefore: method("Node", "insertBefore"),
    removeChild: method("Node", "removeChild"),
    getRootNode: method("Node", "getRootNode"),
    closest: method("Element", "closest"),
    labelControl: getter("HTMLLabelElement", "control"),
    eventTarget: getter("Event", "target"),
    preventDefault: method("Event", "preventDefault"),
    namespaceURI: getter("Element", "namespaceURI"),
    setAttribute: method("Element", "setAttribute"),
    removeAttribute: method("Element", "removeAttribute"),
    replaceChildren: method("Element", "replaceChildren"),
    getBoundingClientRect: method("Element", "getBoundingClientRect"),
    scrollTop: getter("Element", "scrollTop"),
    scrollLeft: getter("Element", "scrollLeft"),
    moveBefore: prototypeOf("Element")?.moveBefore === undefined ? null : method("Element", "moveBefore"),
    htmlStyle: getter("HTMLElement", "style"),
    svgStyle: getter("SVGElement", "style"),
    htmlFocus: method("HTMLElement", "focus"),
    svgFocus: method("SVGElement", "focus"),
    addEventListener: method("EventTarget", "addEventListener"),
    removeEventListener: method("EventTarget", "removeEventListener"),
    createElement: method("Document", "createElement"),
    createElementNS: method("Document", "createElementNS"),
    createTextNode: method("Document", "createTextNode"),
    // A UI host's document may be a shadow root, a DocumentFragment: these take either receiver.
    querySelector: byReceiver(method("Document", "querySelector"), method("DocumentFragment", "querySelector")),
    getElementById: byReceiver(method("Document", "getElementById"), method("DocumentFragment", "getElementById")),
    documentElement: getter("Document", "documentElement"),
    documentActiveElement: getter("Document", "activeElement"),
    shadowActiveElement: getter("ShadowRoot", "activeElement"),
});
const DocumentType = globalThis.Document;
const ShadowRootType = globalThis.ShadowRoot;
const SVGElementType = globalThis.SVGElement;

// The focused element of the document or shadow root that holds `node`, or null.
function activeElement(node) {
    const root = dom.getRootNode(node);
    if (DocumentType && root instanceof DocumentType) return dom.documentActiveElement(root);
    if (ShadowRootType && root instanceof ShadowRootType) return dom.shadowActiveElement(root);
    return null;
}

function focus(element, options) {
    if (SVGElementType && element instanceof SVGElementType) dom.svgFocus(element, options);
    else dom.htmlFocus(element, options);
}

function styleOf(record) {
    return record.svg ? dom.svgStyle(record.node) : dom.htmlStyle(record.node);
}

function removeNode(node) {
    const parent = dom.parentNode(node);
    if (parent) dom.removeChild(parent, node);
}

// ui.mjs and boot.mjs call the DOM through the same members.
export { dom as domMembers, focus as focusElement };

export class InvalidBatch extends Error {}

// The checks DomRoot.apply makes before it changes the DOM, on a batch for an empty root, without a DOM: the frozen
// operations it would apply, or an InvalidBatch. `svg` is the root's namespace; `insideForm` stands for a root
// with a form ancestor, whose every batch is refused. The tests run it in Node.
export function validateBatch(operations, { svg = false, insideForm = false } = {}) {
    const records = new Map([[ROOT, { node: null, kind: "element", svg, children: new Set() }]]);
    return new BatchValidation(records, insideForm).validate(operations);
}
export class RootFault extends Error {}

function check(condition, message) {
    if (!condition) throw new InvalidBatch(message);
}

function nodeId(value) {
    return Number.isSafeInteger(value) && value >= 0;
}

function text(value) {
    return typeof value === "string" && value.length <= MAX_TEXT_BYTES &&
        (value.length <= MAX_TEXT_BYTES / 3 || encoder.encode(value).length <= MAX_TEXT_BYTES);
}

// A relative reference, or an absolute URL whose scheme, in ASCII lowercase, is allowed and not refused.
function allowedUrl(value, refused = null) {
    if (/[\u0000-\u0020\u007f\\]/u.test(value)) return false;
    const match = /^([^/?#:]*):/u.exec(value);
    if (match === null) return true;
    const scheme = match[1].replace(/[A-Z]/gu, letter => letter.toLowerCase());
    return URL_SCHEMES.has(scheme) && !refused?.has(scheme);
}

function allowedAttribute(record, name) {
    if (typeof name !== "string" || !/^[A-Za-z][A-Za-z0-9_.-]*$/u.test(name)) return false;
    if (/[A-Z]/u.test(name) && !(record.svg && SVG_CASED_ATTRIBUTES.has(name))) return false;
    if (ATTRIBUTE_PREFIXES.some(prefix => name.length > prefix.length && name.startsWith(prefix))) return true;
    return GLOBAL_ATTRIBUTES.has(name) || (record.svg && SVG_PRESENTATION.has(name)) ||
        ((record.svg ? SVG_ATTRIBUTES : HTML_ATTRIBUTES).get(record.tag)?.has(name) ?? false);
}

// An SVG presentation value with no quote or backslash, whose every function, named by the run of name characters
// before its '(', PRESENTATION_FUNCTIONS lists in ASCII lowercase, url only as url(#name) with the name matching
// [A-Za-z][A-Za-z0-9_-]*.
function allowedPresentation(value) {
    if (/[\u0022\u0027\\]/u.test(value)) return false;
    const nameChar = c => /[A-Za-z0-9_-]/u.test(c) || c.codePointAt(0) >= 0x80;
    for (let open = value.indexOf("("); open >= 0; open = value.indexOf("(", open + 1)) {
        let begin = open;
        while (begin > 0 && nameChar(value[begin - 1])) --begin;
        if (begin === open) continue;
        const name = value.slice(begin, open).replace(/[A-Z]/gu, letter => letter.toLowerCase());
        if (!PRESENTATION_FUNCTIONS.has(name)) return false;
        if (name === "url" && !/^\(#[A-Za-z][A-Za-z0-9_-]*\)/u.test(value.slice(open))) return false;
    }
    return true;
}

function allowedAttributeValue(record, name, value) {
    if (record.svg && SVG_PRESENTATION.has(name) && !allowedPresentation(value)) return false;
    if (URL_ATTRIBUTES.has(name)) return allowedUrl(value);
    if (name === "srcset")
        return srcsetUrls(value).every(([begin, end]) => allowedUrl(value.slice(begin, end), SRCSET_REFUSED_SCHEMES));
    return true;
}

function variable(value) {
    return value === null || (value && Number.isFinite(value.number) &&
        (CSS_UNITS.has(value.unit) ||
         (value.unit === "rgb" && Number.isInteger(value.number) && value.number >= 0 && value.number <= 0xffffff)));
}

function variableText(value) {
    return value.unit === "rgb" ? "#" + value.number.toString(16).padStart(6, "0") : value.number + value.unit;
}

// The fields of each operation.
const FIELDS = new Map([
    ["remove", ["id"]], ["element", ["id", "name", "svg", "parent", "before"]],
    ["text", ["id", "value", "parent", "before"]], ["setText", ["id", "value"]],
    ["attribute", ["id", "name", "value"]], ["variable", ["id", "name", "value"]],
    ["handler", ["id", "event", "handler", "preventDefault", "stopPropagation", "capture", "passive", "once"]], ["property", ["id", "name", "value"]],
]);

// A frozen copy of an operation, with each field read once: a getter or a proxy cannot answer validation and
// application differently. Validation then checks each field's type and value on the copy.
function snapshot(op) {
    check(op !== null && typeof op === "object", "expected one decoded operation");
    const kind = op.op;
    if (kind === "move") return Object.freeze({ op: kind, id: op.id, parent: op.parent, before: op.before });
    const fields = typeof kind === "string" ? FIELDS.get(kind) : undefined;
    check(fields !== undefined, "unknown decoded operation");
    const record = { op: kind };
    for (const field of fields) record[field] = op[field];
    if (kind === "variable" && record.value !== null) {
        const value = record.value;
        check(value !== null && typeof value === "object", "invalid custom property");
        record.value = Object.freeze({ number: value.number, unit: value.unit });
    }
    return Object.freeze(record);
}

// Simulate ownership and topology using only changed records. Validating
// every operation first keeps a rejected batch from touching the live tree.
class BatchValidation {
    // `insideForm`: the root has a form ancestor (or is a form). Its controls would belong to that form, so the batch
    // is refused.
    constructor(records, insideForm) {
        this.records = records;
        this.insideForm = insideForm;
        this.changed = new Map();
        this.count = records.size - 1;
        this.phase = -1;
    }

    lookup(id) {
        return this.changed.has(id) ? this.changed.get(id) : this.records.get(id);
    }

    require(id, rootAllowed = false) {
        check(nodeId(id) && (rootAllowed || id !== ROOT), "invalid node handle");
        const record = this.lookup(id);
        check(record, "unknown node handle");
        const live = this.records.get(id);
        if (id !== ROOT && record.node && live) {
            check(dom.parentNode(live.node) === this.records.get(live.parent).node &&
                  dom.contains(this.records.get(ROOT).node, live.node), "managed node has left its assigned subtree");
        }
        return record;
    }

    editable(id) {
        if (!this.changed.has(id)) {
            const record = this.records.get(id);
            this.changed.set(id, { ...record, children: new Set(record.children) });
        }
        return this.changed.get(id);
    }

    parentFor(op, record) {
        const parent = this.require(op.parent, true);
        check(parent.kind === "element", "the parent must be an element");
        if (op.before !== null) {
            const before = this.require(op.before);
            check(op.before !== op.id && before.parent === op.parent, "the insertion anchor must be a sibling");
        }
        // Entering SVG requires an svg element at its boundary.
        if (record.kind === "element") {
            check(record.svg === (parent.svg || record.tag === "svg"), "element namespace does not match its parent");
        }
        return parent;
    }

    remove(id) {
        const record = this.require(id);
        this.editable(record.parent).children.delete(id);
        const pending = [id];
        while (pending.length) {
            const child = pending.pop();
            for (const descendant of this.lookup(child).children) pending.push(descendant);
            this.changed.set(child, null);
            this.count -= 1;
        }
    }

    create(op) {
        check(nodeId(op.id) && op.id !== ROOT && !this.lookup(op.id), "the new node handle must be unused");
        const record = { kind: op.op, tag: op.name, svg: op.svg, parent: op.parent, children: new Set() };
        if (op.op === "element") {
            check(typeof op.svg === "boolean" && (op.svg ? SVG_ELEMENTS : HTML_ELEMENTS).has(op.name),
                  "unknown element in decoded operation");
        } else {
            check(text(op.value), "invalid text value");
        }
        this.parentFor(op, record);
        this.changed.set(op.id, record);
        this.editable(op.parent).children.add(op.id);
        this.count += 1;
        check(this.count <= MAX_NODES, "root node limit exceeded");
    }

    move(op, previous) {
        const record = this.require(op.id);
        // A run of sibling moves leaves the anchor in the same parent.
        // Check ownership of each node, including the last one in a run.
        if (record.parent === op.parent) {
            if (previous?.op === "move" && previous.parent === op.parent && previous.before === op.before) {
                check(op.before !== op.id, "the insertion anchor must be a sibling");
            } else {
                this.parentFor(op, record);
            }
            return;
        }
        this.parentFor(op, record);
        for (let ancestor = op.parent; ancestor !== ROOT; ancestor = this.lookup(ancestor).parent) {
            check(ancestor !== op.id, "a node cannot move into its own subtree");
        }
        this.editable(record.parent).children.delete(op.id);
        this.editable(op.parent).children.add(op.id);
        this.editable(op.id).parent = op.parent;
    }

    write(op) {
        const record = this.require(op.id);
        if (op.op === "setText") {
            check(record.kind === "text" && text(op.value), "invalid text write");
            return;
        }
        check(record.kind === "element", "the write needs an element");
        if (op.op === "attribute") {
            check(allowedAttribute(record, op.name), "attribute name is unavailable");
            check(op.value === null || text(op.value), "invalid attribute value");
            if (op.value !== null) check(allowedAttributeValue(record, op.name, op.value), "URL is unavailable");
        } else if (op.op === "variable") {
            check(typeof op.name === "string" && /^--[A-Za-z0-9_-]+$/u.test(op.name) && variable(op.value),
                  "invalid custom property");
        } else if (op.op === "handler") {
            const allowed = EVENTS.get(op.event);
            const elements = EVENT_ELEMENTS.get(op.event);
            check(!record.svg && allowed && (!elements || elements.includes(record.tag)), "event is unavailable");
            check(op.handler === null || (nodeId(op.handler) && op.handler !== 0) ||
                  (typeof op.handler === "bigint" && op.handler > 0n && op.handler <= 0xffff_ffff_ffff_ffffn),
                  "invalid handler handle");
            check(typeof op.preventDefault === "boolean" && typeof op.stopPropagation === "boolean" &&
                  [op.capture, op.passive, op.once].every(value => value === undefined || typeof value === "boolean") &&
                  (!op.preventDefault || (allowed[0] && !op.passive)) && (!op.stopPropagation || allowed[1]),
                  "unsupported event modifier");
        } else {
            const property = PROPERTIES.get(op.name);
            check(!record.svg && property && property.tags.includes(record.tag) &&
                  typeof op.value === property.type && (property.type !== "string" || text(op.value)),
                  "invalid DOM property write");
        }
    }

    // Returns the operations as frozen records, which the caller applies in their place.
    validate(operations) {
        check(!this.insideForm, "the UI root is inside a form");
        check(Array.isArray(operations), "expected decoded UI operations");
        const records = [];
        const count = operations.length;
        // Finish reading getters before checking any live DOM relationships.
        // A later getter can detach an earlier move's insertion anchor.
        for (let index = 0; index < count; ++index) records.push(snapshot(operations[index]));
        let previous;
        for (const op of records) {
            const phase = PHASE.get(op.op);
            check(phase >= this.phase, "invalid operation order");
            this.phase = phase;
            if (op.op === "remove") this.remove(op.id);
            else if (op.op === "element" || op.op === "text") this.create(op);
            else if (op.op === "move") this.move(op, previous);
            else this.write(op);
            previous = op;
        }
        return records;
    }
}

function modifiers(event) {
    return Object.freeze({ alt: event.altKey, ctrl: event.ctrlKey, meta: event.metaKey, shift: event.shiftKey });
}

function buttonPosition(element, event) {
    const bounds = dom.getBoundingClientRect(element);
    return { x: event.clientX - bounds.left, y: event.clientY - bounds.top, button: event.button,
             modifiers: modifiers(event) };
}

// These are ordinary JavaScript data records. Conversion to the provider's
// wire records, queuing and event coalescing belong to the service adapter.
function eventFields(element, event, clickPositions = true) {
    switch (event.type) {
    case "click":
    case "dblclick":
        // A root that opted out of click positions can avoid a synchronous
        // layout after a commit. Pointer events always keep their position.
        if (!clickPositions)
            return { x: 0, y: 0, button: event.button, modifiers: modifiers(event), detail: event.detail };
        return { ...buttonPosition(element, event), detail: event.detail };
    case "input":
        return { value: element.value ?? "", checked: element.checked ?? false, composing: event.isComposing ?? false };
    case "change":
        return { value: element.value ?? "", checked: element.checked ?? false };
    case "submit":
        return { submitter: event.submitter?.id ?? "" };
    case "keydown":
    case "keyup":
        return { key: event.key, code: event.code, repeat: event.repeat, modifiers: modifiers(event) };
    case "pointerdown":
    case "pointerup":
    case "pointermove":
        return { ...buttonPosition(element, event), kind: event.pointerType };
    case "scroll":
        return { top: dom.scrollTop(element), left: dom.scrollLeft(element) };
    case "toggle":
        return { open: element.open };
    case "close":
        return { return_value: element.returnValue };
    default:
        return {};
    }
}

// A bundled file is named relative to the bundle, not to the page: a deep-linked route such as /parts/7 would
// otherwise resolve assets/<digest>.png to /parts/assets/<digest>.png.
function bundledValue(record, name, value, base) {
    if (base === null) return value;
    const media = record.svg ? record.tag === "use" && name === "href" : ASSET_ATTRIBUTES.get(name)?.includes(record.tag);
    if (!media) return value;
    const resolve = url => url.startsWith(ASSET_PREFIX) ? new URL(url, base).href : url;
    if (name !== "srcset") return resolve(value);
    let result = "";
    let copied = 0;
    for (const [begin, end] of srcsetUrls(value)) {
        result += value.slice(copied, begin) + resolve(value.slice(begin, end));
        copied = end;
    }
    return result + value.slice(copied);
}

// The URL of each candidate of a srcset value, found as HTML's "parse a srcset attribute" finds them and as the
// compiler does (src/parser/html_template.cpp, srcset_urls). A candidate whose descriptors a browser would refuse
// is listed too, so that every URL a browser might load is checked.
function srcsetUrls(value) {
    const whitespace = c => c === " " || c === "\t" || c === "\n" || c === "\f" || c === "\r";
    const urls = [];
    let position = 0;
    for (;;) {
        // Splitting loop: skip whitespace and commas; the end of the value ends the list.
        while (position < value.length && (whitespace(value[position]) || value[position] === ",")) position += 1;
        if (position === value.length) return urls;
        // The URL is the run of characters up to whitespace, without the commas it ends with. A URL that ended
        // with a comma has no descriptors.
        const begin = position;
        while (position < value.length && !whitespace(value[position])) position += 1;
        let end = position;
        const separated = value[end - 1] === ",";
        while (end > begin && value[end - 1] === ",") end -= 1;
        urls.push([begin, end]);
        if (separated) continue;
        // Descriptor tokenizer: it ends the candidate at a comma outside parentheses or at the end of the value.
        while (position < value.length && whitespace(value[position])) position += 1;
        let state = "in descriptor";
        let ended = false;
        while (!ended && position < value.length) {
            const c = value[position];
            if (state === "in descriptor") {
                if (whitespace(c)) state = "after descriptor";
                else if (c === ",") ended = true;
                else if (c === "(") state = "in parens";
            } else if (state === "in parens") {
                // One level only: the first ")" ends it, however many "(" came before.
                if (c === ")") state = "in descriptor";
            } else if (!whitespace(c)) {
                // After a descriptor: reconsume the character in the descriptor state.
                state = "in descriptor";
                continue;
            }
            position += 1;
        }
    }
}

function writeProperty(record, name, value) {
    const element = record.node;
    if (name === "value" && record.composing) {
        record.pendingValue = value;
        return;
    }
    if (element[name] === value) return;
    const focused = activeElement(element) === element;
    const selection = name === "value" && focused && typeof element.selectionStart === "number"
        ? [element.selectionStart, element.selectionEnd, element.selectionDirection] : null;
    element[name] = value;
    if (selection) {
        const length = element.value.length;
        element.setSelectionRange(Math.min(selection[0], length), Math.min(selection[1], length), selection[2]);
    }
}

function moveNode(parent, node, before) {
    if (dom.parentNode(node) === parent && dom.nextSibling(node) === before) return;
    // A page may remove moveBefore from an element to make the adapter use the fallback below. A control that
    // shadows it is an element, not a function, and also selects the fallback.
    if (dom.moveBefore && typeof parent.moveBefore === "function") {
        dom.moveBefore(parent, node, before);
        return;
    }
    const active = activeElement(parent);
    const focused = active && dom.contains(node, active);
    // Only a text input or textarea has a numeric selectionStart; a control that shadows it is an element.
    const selection = focused && typeof active.selectionStart === "number"
        ? [active.selectionStart, active.selectionEnd, active.selectionDirection] : null;
    dom.insertBefore(parent, node, before);
    if (focused && activeElement(parent) !== active) {
        focus(active, { preventScroll: true });
        if (selection) active.setSelectionRange(...selection);
    }
}

// early.js runs before the parser reaches #app. Replay through Neura
// bindings only, so native actions and other listeners never fire twice.
const earlyEvents = new WeakMap();
export function captureInitial(root) {
    const finish = globalThis[Symbol.for("neura.capture")];
    if (!root || dom.getAttribute(root, "data-neura-ssr") === null) {
        finish?.();
        return;
    }
    earlyEvents.set(root, clickPositions => {
        earlyEvents.delete(root);
        return (finish?.() ?? []).map(({ target, type, event, value, checked }) => {
            const fields = eventFields(target, event, clickPositions);
            if (value !== undefined) fields.value = value;
            if (checked !== undefined) fields.checked = checked;
            return { target, type, fields, event };
        });
    });
}

// Compare the complete tree against the validated commit before installing
// listeners. No node or binding identifiers come from the document.
function initialNodes(root, operations) {
    const nodes = new Map();
    const next = new Map([[ROOT, dom.firstChild(root)]]);
    const attributes = new Map();
    const separators = [];
    const empty = [];
    for (const op of operations) {
        if (op.op === "handler") {
            if (op.preventDefault) {
                const expected = attributes.get(op.id);
                if (!expected) return null;
                const prior = expected.get("neura-prevent");
                expected.set("neura-prevent", prior ? prior + " " + op.event : op.event);
            }
            continue;
        }
        if (op.op === "attribute" || op.op === "property") {
            const expected = attributes.get(op.id);
            if (!expected) return null;
            if (op.name === "value" && dom.localName(nodes.get(op.id)) === "textarea") {
                const node = nodes.get(op.id);
                if (node.defaultValue !== op.value) return null;
                next.set(op.id, null);
                continue;
            }
            if (op.value === null || op.value === false) expected.delete(op.name);
            else expected.set(op.name, op.value === true ? "" : op.value);
            continue;
        }
        if ((op.op !== "element" && op.op !== "text") || op.svg || op.before !== null) return null;
        let node = next.get(op.parent);
        if (node && dom.nodeType(node) === 8 && dom.nodeValue(node) === "n") {
            separators.push(node);
            node = dom.nextSibling(node);
        }
        if (!node) return null;
        if (op.op === "element") {
            if (dom.nodeType(node) !== 1 || dom.localName(node) !== op.name ||
                dom.namespaceURI(node) !== "http://www.w3.org/1999/xhtml") return null;
            attributes.set(op.id, new Map());
            next.set(op.id, dom.firstChild(node));
        } else if (op.value === "" && dom.nodeType(node) === 8 && dom.nodeValue(node) === "empty") {
            empty.push([op.id, node]);
        } else if (dom.nodeType(node) !== 3 || dom.nodeValue(node) !== op.value) return null;
        next.set(op.parent, dom.nextSibling(node));
        nodes.set(op.id, node);
    }
    for (const rest of next.values()) if (rest !== null) return null;
    // HTML needs a selected attribute to represent a select's initial
    // property. Derive it independently from the commit and option values.
    const selections = new Map();
    const defaults = [];
    for (const [id, expected] of attributes) {
        const node = nodes.get(id);
        const tag = dom.localName(node);
        if (tag === "select" && expected.has("value")) selections.set(node, expected.get("value"));
        if (tag !== "option" || !selections.size) continue;
        const select = dom.closest(node, "select");
        if (selections.get(select) === dom.optionValue(node)) {
            expected.set("selected", "");
            defaults.push(node);
            selections.delete(select);
        }
    }
    for (const [id, expected] of attributes) {
        const node = nodes.get(id);
        if (dom.getAttributeNames(node).length !== expected.size) return null;
        for (const [name, value] of expected) if (dom.getAttribute(node, name) !== value) return null;
    }
    for (const [id, expected] of attributes) {
        if (expected.has("neura-prevent")) dom.removeAttribute(nodes.get(id), "neura-prevent");
    }
    for (const option of defaults) {
        // Decouple the current selection (including edits) from its HTML default.
        const selected = option.selected;
        dom.removeAttribute(option, "selected");
        if (option.selected !== selected) option.selected = selected;
    }
    for (const node of separators) removeNode(node);
    for (const [id, node] of empty) {
        const text = dom.createTextNode(dom.ownerDocument(root), "");
        dom.insertBefore(dom.parentNode(node), text, node);
        removeNode(node);
        nodes.set(id, text);
    }
    return nodes;
}

export class DomRoot {
    #root;
    #records = new Map();
    #byNode = new WeakMap();
    #emit;
    #closed = false;
    #faulted = false;
    #applying = false;
    #moving = false;
    #events = [];
    #generation = 0;
    #assetBase = null;
    #clickPositions = true;

    // `options.assetBase` is the URL of the bundle's directory; with it, bundled media files resolve against the
    // bundle whatever the page's path. Without it, they resolve against the page, which suits hash routing.
    constructor(element, onEvent, options = {}) {
        let type;
        try {
            type = dom.nodeType(element);
        } catch {
            type = undefined;
        }
        if (type !== 1 || typeof onEvent !== "function")
            throw new TypeError("a DOM root needs an element and an event sink");
        if (dom.closest(element, "form") !== null) throw new RootFault("a UI root inside a form");
        for (const root of ACTIVE_ROOTS) {
            if (dom.contains(root, element) || dom.contains(element, root)) throw new RootFault("overlapping UI roots");
        }
        this.#root = element;
        this.#emit = onEvent;
        if (Object.hasOwn(options, "clickPositions") && options.clickPositions === false) this.#clickPositions = false;
        if (options.assetBase !== undefined) this.#assetBase = new URL(options.assetBase).href;
        this.#records.set(ROOT, { node: element, kind: "element", svg: dom.namespaceURI(element) === SVG,
                                  children: new Set() });
        dom.addEventListener(element, "compositionstart", this.#compositionStart, { capture: true });
        dom.addEventListener(element, "compositionend", this.#compositionEnd, { capture: true });
        dom.addEventListener(element, "click", this.#labelClick, { capture: true });
        ACTIVE_ROOTS.add(element);
    }

    // An id is document-wide, so a template label's `for` can name a control of the page. A click on such a label
    // would activate that control; it is cancelled. A label whose control is inside the root works as usual.
    #labelClick = event => {
        const target = dom.eventTarget(event);
        if (dom.nodeType(target) !== 1) return;
        const label = dom.closest(target, "label");
        if (label === null || !dom.contains(this.#root, label)) return;
        const control = dom.labelControl(label);
        if (control !== null && !dom.contains(this.#root, control)) dom.preventDefault(event);
    };

    #compositionStart = event => {
        if (this.#faulted || this.#closed) return;
        const record = this.#byNode.get(event.target);
        if (record) record.composing = true;
    };

    #compositionEnd = event => {
        if (this.#faulted || this.#closed) return;
        const record = this.#byNode.get(event.target);
        if (!record) return;
        record.composing = false;
        const pending = record.pendingValue;
        record.pendingValue = undefined;
        if (pending === undefined) return;
        try {
            writeProperty(record, "value", pending);
        } catch {
            this.#fault();
        }
    };

    #fault() {
        this.#faulted = true;
        this.#events.length = 0;
    }

    #replay({ target, type, fields, event }) {
        const path = [];
        for (let node = target; node && node !== this.#root; node = dom.parentNode(node)) {
            const record = this.#byNode.get(node);
            if (!record) return;
            if (record.handlers.has(type)) path.push(record);
        }
        for (const capture of [true, false]) {
            for (const record of capture ? path.slice().reverse() : path) {
                const binding = record.handlers.get(type);
                if (!binding || binding.capture !== capture) continue;
                if (binding.once) {
                    dom.removeEventListener(record.node, type, binding.listener, capture);
                    record.handlers.delete(type);
                }
                this.#events.push(Object.freeze({
                    node: record.id, handler: binding.handler, event: type,
                    fields: Object.freeze(record.node === target ? fields :
                        eventFields(record.node, event ?? { type }, this.#clickPositions)),
                }));
                if (binding.stopPropagation) return;
            }
        }
    }

    #dispatch(binding, record, event) {
        if (this.#closed || this.#faulted) return;
        if (this.#moving && (event.type === "focus" || event.type === "blur")) return;
        if (binding.preventDefault) event.preventDefault();
        if (binding.stopPropagation) event.stopPropagation();
        try {
            const message = Object.freeze({
                node: record.id, handler: binding.handler, event: event.type,
                fields: Object.freeze(eventFields(record.node, event, this.#clickPositions)),
            });
            if (this.#applying) this.#events.push(message);
            else this.#emit(message);
        } catch {
            this.#fault();
        }
    }

    #handler(record, op) {
        const existing = record.handlers.get(op.event);
        const capture = op.capture === true;
        const passive = op.passive === true;
        const once = op.once === true;
        if (existing && (op.handler === null || existing.capture !== capture ||
                         existing.passive !== passive || existing.once !== once)) {
            dom.removeEventListener(record.node, op.event, existing.listener, existing.capture);
            record.handlers.delete(op.event);
        } else if (existing) {
            existing.handler = op.handler;
            existing.preventDefault = op.preventDefault;
            existing.stopPropagation = op.stopPropagation;
            return;
        }
        if (op.handler === null) return;
        const binding = { handler: op.handler, preventDefault: op.preventDefault, stopPropagation: op.stopPropagation,
                          capture, passive, once };
        binding.listener = event => {
            if (once) record.handlers.delete(op.event);
            this.#dispatch(binding, record, event);
        };
        dom.addEventListener(record.node, op.event, binding.listener, { capture, passive, once });
        record.handlers.set(op.event, binding);
    }

    #detach(record) {
        for (const [event, binding] of record.handlers) dom.removeEventListener(record.node, event, binding.listener, binding.capture);
        record.handlers.clear();
        this.#byNode.delete(record.node);
    }

    #remove(id, record) {
        this.#records.get(record.parent).children.delete(id);
        const pending = [id];
        while (pending.length) {
            const child = pending.pop();
            const current = this.#records.get(child);
            for (const descendant of current.children) pending.push(descendant);
            this.#detach(current);
            this.#records.delete(child);
        }
        removeNode(record.node);
    }

    #apply(op, initial) {
        const record = this.#records.get(op.id);
        switch (op.op) {
        case "remove":
            this.#remove(op.id, record);
            break;
        case "element":
        case "text": {
            const parent = this.#records.get(op.parent);
            const before = op.before === null ? null : this.#records.get(op.before).node;
            const document = dom.ownerDocument(this.#root);
            const node = initial ? initial.get(op.id) : op.op === "text" ? dom.createTextNode(document, op.value) :
                op.svg ? dom.createElementNS(document, SVG, op.name) : dom.createElement(document, op.name);
            if (!initial) dom.insertBefore(parent.node, node, before);
            const created = {
                id: op.id, node, parent: op.parent, kind: op.op, tag: op.name, svg: op.svg,
                children: new Set(), handlers: new Map(), composing: false, pendingValue: undefined,
            };
            parent.children.add(op.id);
            this.#records.set(op.id, created);
            this.#byNode.set(node, created);
            break;
        }
        case "move": {
            const parent = this.#records.get(op.parent);
            const before = op.before === null ? null : this.#records.get(op.before).node;
            this.#moving = true;
            try {
                moveNode(parent.node, record.node, before);
            } finally {
                this.#moving = false;
            }
            // The set tracks membership only. A sibling move doesn't
            // change membership or the parent used for later validation.
            if (record.parent !== op.parent) {
                this.#records.get(record.parent).children.delete(op.id);
                parent.children.add(op.id);
                record.parent = op.parent;
            }
            break;
        }
        case "setText":
            record.node.data = op.value;
            break;
        case "attribute":
            if (initial) break;
            if (op.value === null) dom.removeAttribute(record.node, op.name);
            else dom.setAttribute(record.node, op.name, bundledValue(record, op.name, op.value, this.#assetBase));
            break;
        case "variable":
            if (op.value === null) styleOf(record).removeProperty(op.name);
            else styleOf(record).setProperty(op.name, variableText(op.value));
            break;
        case "handler":
            this.#handler(record, op);
            break;
        case "property":
            // Preserve edits and autofill already made on adopted controls.
            if (initial && ((op.name === "value" && "defaultValue" in record.node &&
                             record.node.value !== record.node.defaultValue) ||
                            (op.name === "checked" && record.node.checked !== record.node.defaultChecked))) break;
            writeProperty(record, op.name, op.value);
            break;
        }
    }

    apply(operations) {
        if (this.#closed || this.#faulted || this.#applying) throw new RootFault("UI root cannot apply operations");
        const insideForm = dom.closest(this.#root, "form") !== null;
        const records = new BatchValidation(this.#records, insideForm).validate(operations);
        this.#applying = true;
        try {
            let initial = null;
            const finish = earlyEvents.get(this.#root);
            const events = finish?.(this.#clickPositions);
            const selected = events && new Set(events.filter(e => (e.type === "change" || e.type === "input") &&
                dom.localName(e.target) === "select").map(e => e.target));
            if (this.#records.size === 1 && dom.getAttribute(this.#root, "data-neura-ssr") !== null) {
                initial = initialNodes(this.#root, records);
                dom.removeAttribute(this.#root, "data-neura-ssr");
                if (!initial) dom.replaceChildren(this.#root);
            }
            for (const op of records) {
                if (initial && selected?.size && op.op === "property") {
                    const node = initial.get(op.id);
                    if ((op.name === "value" && selected.has(node)) ||
                        (op.name === "selected" && selected.has(dom.closest(node, "select")))) continue;
                }
                this.#apply(op, initial);
                if (this.#faulted) throw new RootFault("UI root faulted while applying operations");
            }
            if (finish) {
                if (initial) {
                    for (const event of events) this.#replay(event);
                    // Autofill or edits before the module started have no queued event.
                    for (const node of initial.values()) {
                        if (dom.nodeType(node) !== 1 || !["input", "textarea"].includes(dom.localName(node)) ||
                            events.some(event => event.target === node && ["input", "change"].includes(event.type))) continue;
                        const type = node.checked !== node.defaultChecked ? "change" :
                            node.value !== node.defaultValue ? "input" : null;
                        if (type) this.#replay({ type, target: node, fields: eventFields(node, { type }) });
                    }
                }
            }
            // Flush after all mutations. A synchronous browser event never
            // observes a half-applied commit through Neura's event sink.
            if (this.#events.length) {
                const events = this.#events;
                const generation = this.#generation;
                this.#events = [];
                queueMicrotask(() => {
                    try {
                        for (const event of events) {
                            if (this.#closed || this.#faulted || generation !== this.#generation) break;
                            this.#emit(event);
                        }
                    } catch {
                        this.#fault();
                    }
                });
            }
        } catch (error) {
            this.#fault();
            throw new RootFault("DOM commit failed", { cause: error });
        } finally {
            this.#applying = false;
        }
    }

    // Managed nodes (the container excluded) and installed listeners.
    stats() {
        let listeners = 0;
        for (const record of this.#records.values()) listeners += record.handlers?.size ?? 0;
        return { nodes: this.#records.size - 1, listeners };
    }

    get faulted() {
        return this.#faulted;
    }

    reset() {
        if (this.#closed || this.#applying) throw new RootFault("UI root cannot reset");
        const root = this.#records.get(ROOT);
        for (const [id, record] of this.#records) {
            if (id !== ROOT) this.#detach(record);
        }
        dom.replaceChildren(this.#root);
        root.children.clear();
        this.#records = new Map([[ROOT, root]]);
        this.#events.length = 0;
        this.#generation += 1;
        this.#faulted = false;
    }

    close() {
        if (this.#closed) return;
        this.reset();
        dom.removeEventListener(this.#root, "compositionstart", this.#compositionStart, { capture: true });
        dom.removeEventListener(this.#root, "compositionend", this.#compositionEnd, { capture: true });
        dom.removeEventListener(this.#root, "click", this.#labelClick, { capture: true });
        ACTIVE_ROOTS.delete(this.#root);
        this.#closed = true;
    }
}
