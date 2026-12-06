// Eased scrolling for the front page only. A turn of the mouse wheel moves a target, and the page glides toward it,
// closing a share of the distance that depends on the time since the last frame (a lerp with exponential damping),
// so the glide is equally smooth at any frame rate. Everything else stays native: touch, the keyboard, the scroll
// bar, links to a section, zooming with Ctrl, sideways scrolling, and any box on the page that scrolls by itself.
// A reader who asks for reduced motion gets the browser's own scrolling. The script requests nothing.
(() => {
  if (matchMedia("(prefers-reduced-motion: reduce)").matches) return;

  // How quickly the page closes on its target, per second: lower glides longer.
  const SPEED = 7;
  const root = document.documentElement;
  let target = scrollY;
  let current = scrollY;
  let frame = 0;
  let last = 0;

  const limit = () => root.scrollHeight - innerHeight;

  // Whether a box between the pointer and the page can still scroll this way, so the wheel belongs to it.
  const scrollsInside = (node, delta) => {
    for (let box = node; box && box !== document.body && box !== root; box = box.parentElement) {
      if (!/(auto|scroll)/.test(getComputedStyle(box).overflowY) || box.scrollHeight <= box.clientHeight) continue;
      if (delta < 0 ? box.scrollTop > 0 : box.scrollTop + box.clientHeight < box.scrollHeight) return true;
    }
    return false;
  };

  const step = (now) => {
    // A long gap between frames (a hidden tab, a stall) counts as 50 ms at most, so the page never leaps.
    const elapsed = last ? Math.min(now - last, 50) / 1000 : 1 / 60;
    last = now;
    current += (target - current) * (1 - Math.exp(-SPEED * elapsed));
    if (Math.abs(target - current) < 0.25) current = target;
    // Land on whole device pixels, so the page does not shimmer between two of them.
    const pixel = devicePixelRatio || 1;
    window.scrollTo({ top: Math.round(current * pixel) / pixel, behavior: "instant" });
    if (current === target) {
      frame = 0;
      last = 0;
    } else {
      frame = requestAnimationFrame(step);
    }
  };

  addEventListener("wheel", (event) => {
    if (event.ctrlKey || event.defaultPrevented || Math.abs(event.deltaX) > Math.abs(event.deltaY)) return;
    if (event.target instanceof Element && scrollsInside(event.target, event.deltaY)) return;
    event.preventDefault();
    // Wheels report pixels, lines, or pages.
    const unit = event.deltaMode === 1 ? 40 : event.deltaMode === 2 ? innerHeight : 1;
    if (!frame) target = current = scrollY;
    target = Math.max(0, Math.min(limit(), target + event.deltaY * unit));
    if (!frame) frame = requestAnimationFrame(step);
  }, { passive: false });

  // Scrolling by any other means moves the page itself; start the next glide from wherever it is.
  addEventListener("scroll", () => {
    if (!frame) target = current = scrollY;
  }, { passive: true });
})();
