(() => {
  const canvas = document.getElementById("wave");
  const pen = canvas?.getContext("2d");
  if (!pen) return;

  const samples = [
    [0.065, 0.79], [0.201, 0.11], [0.32, 0.99], [0.435, 0.92],
    [0.62, 0.126], [0.702, 0.81], [0.94, 0.51],
  ];

  function plot() {
    const w = canvas.clientWidth;
    const h = canvas.clientHeight;
    if (!w || !h) return;
    const dpi = Math.min(devicePixelRatio, 3);
    canvas.width = Math.round(w * dpi);
    canvas.height = Math.round(h * dpi);
    pen.scale(canvas.width / w, canvas.height / h);
    pen.strokeStyle = "#1f29c9";

    // Fine reference grid.
    const step = h / 4;
    pen.lineWidth = 0.65;
    pen.globalAlpha = 0.09;
    pen.beginPath();
    for (let i = 0; i <= w; i += step) {
      pen.moveTo(i, 0);
      pen.lineTo(i, h);
    }
    for (let j = 1; j < 4; j++) {
      pen.moveTo(0, step * j);
      pen.lineTo(w, step * j);
    }
    pen.stroke();

    // Small ticks on the horizontal axis.
    pen.globalAlpha = 0.4;
    pen.lineWidth = 0.9;
    pen.beginPath();
    for (let n = 0; n * step / 5 <= w; n++) {
      const x = n * step / 5;
      const tick = n % 5 === 0 ? 4 : 1.5;
      pen.moveTo(x, step * 2 - tick);
      pen.lineTo(x, step * 2 + tick);
    }
    pen.stroke();

    // A continuous sheet of contour lines, sampled from back to front.
    const bell = x => Math.exp(-x * x);
    const count = Math.min(80, Math.ceil(h / 4));
    const point = (x, z) => {
      const y = 0.53 + (z - 0.5) * 0.35
        + 0.25 * bell((x - 0.02 - 0.14 * z) / 0.092)
        - 0.39 * bell((x - 0.14 - 0.23 * z) / 0.095)
        + 0.36 * bell((x - 0.45 + 0.13 * z) / 0.12)
        + 0.178 * Math.sin(z * 5 + x * 30) * bell((x - 0.49 - 0.22 * z) / 0.16)
        - 0.438 * bell((x - 0.64 - 0.14 * z) / 0.072)
        + 0.31 * bell((x - 0.85 - 0.15 * z) / 0.09)
        - 0.35 * bell((x - 1.0 - 0.16 * z) / 0.09);
      return (0.088 + y * 0.81) * h;
    };
    pen.lineWidth = 0.86;
    for (let i = 0; i <= count; i++) {
      const z = i / count;
      pen.globalAlpha = 0.6 + 0.4 * z;
      pen.beginPath();
      for (let k = 0; k <= w + 2; k += 2) {
        pen.lineTo(k, point(k / w, z));
      }
      pen.stroke();
    }

    // Trace the cross sections more lightly to keep the folds open.
    pen.globalAlpha = 0.28;
    pen.lineWidth = 0.6;
    for (let k = -w * 0.12; k < w; k += 9) {
      pen.beginPath();
      for (let i = 0; i <= count; i++) {
        const z = i / count;
        const x = k / w + z * 0.12;
        pen.lineTo(x * w, point(x, z));
      }
      pen.stroke();
    }

    pen.globalAlpha = 0.4;
    pen.lineWidth = 0.65;
    pen.setLineDash([2, 4]);
    pen.beginPath();
    for (const [x] of samples) {
      pen.moveTo(x * w, 0);
      pen.lineTo(x * w, h);
    }
    pen.stroke();

    pen.setLineDash([]);
    pen.globalAlpha = 1;
    pen.fillStyle = pen.strokeStyle;
    pen.lineWidth = 1.35;
    pen.strokeStyle = "#f6f5ef";
    for (const [x, z] of samples) {
      pen.beginPath();
      pen.arc(x * w, point(x, z), Math.max(3.3, h / 64), 0, Math.PI * 2);
      pen.fill();
      pen.stroke();
    }
  }

  canvas.hidden = false;
  new ResizeObserver(plot).observe(canvas);
})();
