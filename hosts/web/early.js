// A parser-blocking, integrity-checked script on render-enabled pages.
// The browser can accept input as soon as the body starts to appear,
// before the module graph has loaded. No event or input leaves the page.
(() => {
    const saved = [];
    const types = ['input', 'change', 'click', 'dblclick', 'submit', 'keydown', 'keyup'];
    const get = (element, name) => Element.prototype.getAttribute.call(element, name);
    function capture(event) {
        const root = Document.prototype.getElementById.call(document, 'app');
        if (!root || get(root, 'data-neura-ssr') === null) return;
        const path = event.composedPath();
        const index = path.indexOf(root);
        if (index < 1) return;
        const target = event.target;
        const type = event.type;
        if (type === 'submit' || path.slice(0, index).some(node =>
            node instanceof Element && get(node, 'neura-prevent')?.split(' ').includes(type))) event.preventDefault();
        const value = type === 'input' || type === 'change' ? target.value : undefined;
        const checked = value === undefined ? undefined : target.checked;
        if (saved.length === 256) saved.shift();
        saved.push({ target, type, value, checked, event });
    }
    for (const type of types) document.addEventListener(type, capture, true);
    const key = Symbol.for('neura.capture');
    globalThis[key] = () => {
        delete globalThis[key];
        for (const type of types) EventTarget.prototype.removeEventListener.call(document, type, capture, true);
        return saved;
    };
})();
