// Retrom OpenShiina pointer, wheel, and keyboard input attachment (GPL-3.0-or-later).
export function attachInput(canvas, send, gesture) {
  const bindings = [];
  const doc = canvas.ownerDocument || document;
  const win = doc.defaultView || window;
  const listen = (target, name, handler, options) => {
    target.addEventListener(name, handler, options);
    bindings.push(() => target.removeEventListener(name, handler, options));
  };

  let logicalWidth = canvas.width || 800;
  let logicalHeight = canvas.height || 600;

  const clamp = (v, lo, hi) => (v < lo ? lo : v > hi ? hi : v);
  const point = event => {
    const r = canvas.getBoundingClientRect();
    const x = Math.round(((event.clientX - r.left) * logicalWidth) / Math.max(r.width, 1));
    const y = Math.round(((event.clientY - r.top) * logicalHeight) / Math.max(r.height, 1));
    return [clamp(x, 0, Math.max(0, logicalWidth - 1)), clamp(y, 0, Math.max(0, logicalHeight - 1))];
  };

  for (const type of ["pointermove", "pointerdown", "pointerup"]) {
    listen(canvas, type, event => {
      const [x, y] = point(event);
      if (type === "pointerdown") {
        canvas.focus?.({preventScroll: true});
        if (event.isTrusted && typeof canvas.setPointerCapture === "function") {
          try {
            canvas.setPointerCapture(event.pointerId);
          } catch {}
        }
        gesture();
      }
      send({kind: "cursor", x, y});
      if (type !== "pointermove") {
        send({kind: "pointer", button: event.button, pressed: type === "pointerdown", x, y});
      }
      event.preventDefault();
    });
  }

  const release = () => send({kind: "release"});
  listen(canvas, "pointercancel", release);
  listen(win, "blur", release);
  listen(canvas, "contextmenu", event => event.preventDefault());

  listen(
    canvas,
    "wheel",
    event => {
      const [x, y] = point(event);
      send({kind: "cursor", x, y});
      send({kind: "wheel", deltaY: event.deltaY, x, y});
      event.preventDefault();
    },
    {passive: false},
  );

  for (const type of ["keydown", "keyup"]) {
    listen(win, type, event => {
      // Do not steal keystrokes while a self-drawn modal dialog or host form input is active.
      const active = doc.activeElement;
      if (
        active &&
        (active.tagName === "INPUT" ||
          active.tagName === "TEXTAREA" ||
          active.tagName === "SELECT" ||
          active.isContentEditable ||
          active.closest?.("[data-openshiina-dialog],[role='dialog']"))
      ) {
        return;
      }
      if (event.isComposing || event.metaKey || !event.code) return;
      const pressed = type === "keydown";
      if (pressed) gesture();
      send({
        kind: "key",
        code: event.code,
        key: event.key,
        pressed,
        repeat: Boolean(event.repeat),
        altKey: Boolean(event.altKey),
      });
      event.preventDefault();
    });
  }

  const dispose = () => {
    release();
    for (const remove of bindings) remove();
  };
  dispose.release = release;
  dispose.setSize = (width, height) => {
    if (Number.isFinite(width) && width > 0) logicalWidth = width;
    if (Number.isFinite(height) && height > 0) logicalHeight = height;
  };
  return dispose;
}
