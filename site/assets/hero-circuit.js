// Signals through the art around the title on the front page. Each blip lives for one journey: it starts at the
// outer end of a wire on the left, chosen at random, and runs along it into the word. It passes behind the word
// for as long as crossing it would take, comes out of the last letter, and runs through the circuit on the right,
// choosing its next node at random in each layer, until it leaves along an output wire. It lights each wire it
// runs along and each node it reaches. The wires and nodes are the SVGs' own: each wire of the circuit names the
// two nodes it joins (data-from, data-to, with "in" and "out" at its edges) and each node its place (data-node,
// "layer.index"). A reader who asks for reduced motion sees the art still. The script requests nothing.
(() => {
  if (matchMedia("(prefers-reduced-motion: reduce)").matches) return;
  const before = document.querySelector(".hero-art.in");
  const after = document.querySelector(".hero-art.out");
  if (!before || !after) return;

  const NS = "http://www.w3.org/2000/svg";
  const SPEED = 260; // drawing units per second; both drawings are at the same scale
  const MOST = 12; // blips alive at once

  // The corners of a wire, from its first end to its last.
  const corners = (wire) => {
    if (wire.tagName === "line") {
      const [x1, y1, x2, y2] = ["x1", "y1", "x2", "y2"].map((name) => Number(wire.getAttribute(name)));
      return [[x1, y1], [x2, y2]];
    }
    const points = [];
    let x = 0;
    let y = 0;
    for (const [, command, values] of wire.getAttribute("d").matchAll(/([MHV])\s*([-\d.\s]+)/g)) {
      const numbers = values.trim().split(/\s+/).map(Number);
      if (command === "M") [x, y] = numbers;
      if (command === "H") x = numbers[0];
      if (command === "V") y = numbers[0];
      points.push([x, y]);
    }
    return points;
  };

  const route = (element) => {
    const points = corners(element);
    const lengths = points.slice(1).map(([x, y], i) => Math.hypot(x - points[i][0], y - points[i][1]));
    return { element, from: element.dataset.from, to: element.dataset.to, points, lengths, length: lengths.reduce((a, b) => a + b, 0) };
  };

  const incoming = [...before.querySelectorAll(".wire")].map(route);
  const circuit = [...after.querySelectorAll(".wire[data-from]")].map(route);
  const nodes = new Map([...after.querySelectorAll(".node[data-node]")].map((node) => [node.dataset.node, node]));
  const leaving = (from) => circuit.filter((wire) => wire.from === from);
  const pick = (list) => list[Math.floor(Math.random() * list.length)];

  const layer = (svg) => {
    const group = document.createElementNS(NS, "g");
    group.setAttribute("class", "blips");
    svg.append(group);
    return group;
  };
  const left = layer(before);
  const right = layer(after);

  // Light an element for a moment; the stylesheet fades it back.
  const flash = (element) => {
    element.classList.remove("lit");
    void element.getBoundingClientRect();
    element.classList.add("lit");
    setTimeout(() => element.classList.remove("lit"), 90);
  };

  // How far a blip travels behind the word, in drawing units: the gap between the two drawings.
  const across = () => {
    const scale = before.getBoundingClientRect().width / before.viewBox.baseVal.width || 1;
    return Math.max(0, after.getBoundingClientRect().left - before.getBoundingClientRect().right) / scale;
  };

  const blips = new Set();
  const launch = () => {
    const dot = document.createElementNS(NS, "circle");
    dot.setAttribute("class", "blip");
    dot.setAttribute("r", "4");
    left.append(dot);
    const blip = { dot, wire: pick(incoming), travelled: 0 };
    flash(blip.wire.element);
    blips.add(blip);
  };

  // What comes after the wire a blip has just finished: the word, the circuit, or the end of its life.
  const next = (blip) => {
    const { wire } = blip;
    if (wire.word) {
      blip.dot.style.visibility = "";
      right.append(blip.dot);
      return pick(leaving("in"));
    }
    if (incoming.includes(wire)) {
      blip.dot.style.visibility = "hidden";
      return { word: true, length: across(), lengths: [], points: [] };
    }
    if (wire.to === "out") return null;
    flash(nodes.get(wire.to));
    return pick(leaving(wire.to));
  };

  const place = (blip) => {
    let rest = blip.travelled;
    const { points, lengths } = blip.wire;
    for (let i = 0; i < lengths.length; i++) {
      if (rest <= lengths[i] || i === lengths.length - 1) {
        const share = lengths[i] ? Math.min(rest / lengths[i], 1) : 1;
        blip.dot.setAttribute("cx", points[i][0] + (points[i + 1][0] - points[i][0]) * share);
        blip.dot.setAttribute("cy", points[i][1] + (points[i + 1][1] - points[i][1]) * share);
        return;
      }
      rest -= lengths[i];
    }
  };

  let frame = 0;
  let last = 0;
  let wait = 0;
  let seen = false;

  const step = (now) => {
    const elapsed = last ? Math.min(now - last, 50) / 1000 : 0;
    last = now;
    wait -= elapsed;
    if (wait <= 0 && blips.size < MOST) {
      launch();
      wait = 0.15 + Math.random() * 0.6;
    }
    for (const blip of blips) {
      blip.travelled += SPEED * elapsed;
      while (blip.travelled >= blip.wire.length) {
        blip.travelled -= blip.wire.length;
        const wire = next(blip);
        if (!wire) {
          blip.dot.remove();
          blips.delete(blip);
          break;
        }
        blip.wire = wire;
        if (wire.element) flash(wire.element);
      }
      if (blips.has(blip) && !blip.wire.word) place(blip);
    }
    frame = seen ? requestAnimationFrame(step) : 0;
  };

  // Run only while the art is on screen.
  new IntersectionObserver(([entry]) => {
    seen = entry.isIntersecting;
    if (seen && !frame) {
      last = 0;
      frame = requestAnimationFrame(step);
    }
  }).observe(after.closest(".hero-title") || after);
})();
