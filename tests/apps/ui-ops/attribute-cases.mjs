// The attribute cases of attribute-cases.json as a list, shared by the browser test (dom-test.mjs) and the Node test
// (host-node-test.mjs): the "cases", then each "srcset" value as written and with each marked URL replaced by
// data:x, which is refused.
export function expandCases(document) {
    const cases = [...(document.cases ?? [])];
    for (const entry of document.srcset ?? []) {
        const spans = [];
        let plain = "";
        let last = 0;
        for (const match of entry.value.matchAll(/\[\[(.*?)\]\]/gsu)) {
            plain += entry.value.slice(last, match.index);
            spans.push([plain.length, plain.length + match[1].length]);
            plain += match[1];
            last = match.index + match[0].length;
        }
        plain += entry.value.slice(last);
        cases.push({ element: "img", svg: false, name: "srcset", value: plain, accept: entry.accept ?? true });
        for (const [begin, end] of spans) {
            cases.push({ element: "img", svg: false, name: "srcset", accept: false,
                         value: plain.slice(0, begin) + "data:x" + plain.slice(end) });
        }
    }
    return cases;
}
