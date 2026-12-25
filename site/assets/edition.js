// Navigation and code stay usable without scripting. Search is provided by docs.js.
(() => {
  const menu = document.querySelector(".compact");
  const search = document.querySelector("[data-search]");
  const lookup = search.querySelector("input");
  function dismiss(event) {
    if (menu.open && (!menu.contains(event.target) || (event.type === "click" && event.target.closest("a")))) menu.open = false;
  }
  document.addEventListener("click", dismiss);
  document.addEventListener("focusin", event => {
    dismiss(event);
    if (!search.contains(event.target) && lookup.getAttribute("aria-expanded") === "true") {
      lookup.dispatchEvent(new KeyboardEvent("keydown", {key: "Escape"}));
    }
  });
  document.addEventListener("keydown", event => {
    if (event.key === "Escape" && menu.open) {
      menu.open = false;
      menu.querySelector("summary").focus();
    }
  });

  // For Boolean inputs the ReLU below has exactly the truth table of AND.
  const circuit = document.querySelector(".circuit");
  const inputs = [...circuit.querySelectorAll("[data-bit]")];
  const paths = circuit.querySelectorAll(".wire");
  circuit.querySelector(".toggle-help").hidden = false;
  inputs.forEach(button => {
    button.disabled = false;
    button.addEventListener("click", () => {
      button.setAttribute("aria-pressed", String(button.getAttribute("aria-pressed") !== "true"));
      const [a, b] = inputs.map((input, index) => {
        const bit = Number(input.getAttribute("aria-pressed") === "true");
        input.textContent = input.dataset.bit + " = " + bit;
        paths[index].classList.toggle("zero", !bit);
        return bit;
      });
      const result = Math.max(0, a + b - 1);
      paths[2].classList.toggle("zero", !result);
      const value = circuit.querySelector(".value");
      value.textContent = result;
      value.classList.toggle("zero", !result);
      circuit.querySelector("output").value = "max(0, " + a + " + " + b + " − 1) = " + result;
    });
  });

  if (!navigator.clipboard?.writeText) return;
  for (const button of document.querySelectorAll("[data-copy]")) {
    const label = button.querySelector("span");
    const pane = button.closest(".pane");
    const status = pane.querySelector("[role=status]");
    const code = pane.querySelector("code");
    let timer;
    button.hidden = false;
    button.addEventListener("click", async () => {
      if (button.getAttribute("aria-busy") === "true") return;
      clearTimeout(timer);
      button.setAttribute("aria-busy", "true");
      label.textContent = "Copying…";
      try {
        await navigator.clipboard.writeText(code.textContent);
        label.textContent = status.textContent = "Copied";
      } catch {
        const range = document.createRange();
        range.selectNodeContents(code);
        const selection = window.getSelection();
        selection.removeAllRanges();
        selection.addRange(range);
        label.textContent = "Selected";
        status.textContent = "Text selected. Copy it manually.";
      } finally {
        button.removeAttribute("aria-busy");
        timer = setTimeout(() => {
          label.textContent = "Copy";
          status.textContent = "";
        }, 2400);
      }
    });
  }
})();
