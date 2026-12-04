// Retrom OpenShiina self-drawn DOM dialogs (GPL-3.0-or-later).
// Mounted strictly inside the player container (canvas.parentElement) with role="dialog" aria-modal="true".
// Never calls browser native dialog APIs. Immediately torn down when AbortSignal fires on close().

function mountContainer(canvas) {
  const host = canvas?.parentElement;
  if (!host) {
    throw new Error("OPENSHIINA_DIALOG_HOST_MISSING");
  }
  const doc = host.ownerDocument || document;
  const win = doc.defaultView || window;
  if (win && typeof win.getComputedStyle === "function") {
    const pos = win.getComputedStyle(host).position;
    if (!pos || pos === "static") {
      host.style.position = "relative";
    }
  }
  return {host, doc};
}

function createBackdrop(doc) {
  const overlay = doc.createElement("div");
  overlay.setAttribute("role", "dialog");
  overlay.setAttribute("aria-modal", "true");
  overlay.dataset.openshiinaDialog = "true";
  overlay.style.cssText =
    "position:absolute;inset:0;z-index:50;display:flex;align-items:center;justify-content:center;" +
    "padding:16px;box-sizing:border-box;background:rgba(10,12,18,0.74);" +
    "font-family:system-ui,-apple-system,'Noto Sans SC',sans-serif;";
  const box = doc.createElement("div");
  box.style.cssText =
    "width:min(92%,420px);max-height:90%;overflow:auto;background:#1a1e2a;color:#f3f5fa;" +
    "border:1px solid #4c5a7a;border-radius:10px;padding:18px 20px;" +
    "box-shadow:0 16px 40px rgba(0,0,0,0.58);box-sizing:border-box;";
  overlay.append(box);
  return {overlay, box};
}

function makeButton(doc, label, primary) {
  const btn = doc.createElement("button");
  btn.type = "button";
  btn.textContent = label;
  btn.style.cssText = primary
    ? "padding:8px 18px;border-radius:6px;border:none;background:#4478e3;color:#fff;font-size:14px;cursor:pointer;"
    : "padding:8px 16px;border-radius:6px;border:1px solid #59698f;background:transparent;color:#d6def0;font-size:14px;cursor:pointer;";
  return btn;
}

/**
 * Displays a self-drawn modal for Win32 MessageBoxA.
 * Returns Win32 button code: 1 (OK), 2 (Cancel), 6 (Yes), 7 (No).
 */
export function showMessageBox(canvas, spec, signal) {
  const type = ((spec.flags ?? spec.type) | 0) & 0x0f;
  const fallback = type === 3 || type === 4 ? 7 : type === 1 ? 2 : 1;
  if (signal?.aborted) {
    return Promise.resolve(fallback);
  }
  const {host, doc} = mountContainer(canvas);
  const {overlay, box} = createBackdrop(doc);

  if (spec.caption) {
    const title = doc.createElement("div");
    title.textContent = spec.caption;
    title.style.cssText = "font-size:16px;font-weight:600;margin-bottom:10px;line-height:1.35;";
    box.append(title);
  }

  const body = doc.createElement("div");
  body.textContent = spec.text || "";
  body.style.cssText = "font-size:14px;color:#dce3f4;white-space:pre-wrap;line-height:1.5;margin-bottom:16px;";
  box.append(body);

  const actions = doc.createElement("div");
  actions.style.cssText = "display:flex;justify-content:flex-end;gap:10px;flex-wrap:wrap;";

  let buttons;
  if (type === 4) {
    buttons = [
      {label: "否", value: 7, primary: false, isCancel: true},
      {label: "是", value: 6, primary: true, isAccept: true},
    ];
  } else if (type === 3) {
    buttons = [
      {label: "取消", value: 2, primary: false, isCancel: true},
      {label: "否", value: 7, primary: false},
      {label: "是", value: 6, primary: true, isAccept: true},
    ];
  } else if (type === 1) {
    buttons = [
      {label: "取消", value: 2, primary: false, isCancel: true},
      {label: "确定", value: 1, primary: true, isAccept: true},
    ];
  } else {
    buttons = [{label: "确定", value: 1, primary: true, isAccept: true, isCancel: true}];
  }

  return new Promise(resolve => {
    let settled = false;
    const finish = value => {
      if (settled) return;
      settled = true;
      signal?.removeEventListener("abort", onAbort);
      overlay.remove();
      try {
        canvas.focus();
      } catch {}
      resolve(value);
    };
    const onAbort = () => finish(fallback);
    signal?.addEventListener("abort", onAbort, {once: true});

    let focusBtn = null;
    for (const def of buttons) {
      const btn = makeButton(doc, def.label, def.primary);
      btn.addEventListener("click", () => finish(def.value));
      actions.append(btn);
      if (def.primary) focusBtn = btn;
    }

    overlay.addEventListener("keydown", event => {
      if (event.key === "Enter") {
        event.preventDefault();
        event.stopPropagation();
        const accept = buttons.find(b => b.isAccept) || buttons[buttons.length - 1];
        finish(accept.value);
      } else if (event.key === "Escape") {
        event.preventDefault();
        event.stopPropagation();
        const cancel = buttons.find(b => b.isCancel) || buttons[0];
        finish(cancel.value);
      }
    });

    box.append(actions);
    host.append(overlay);
    focusBtn?.focus();
  });
}

/**
 * Displays a self-drawn modal for op_0960 EditBox text input.
 * Returns accepted UTF-8 string, or null if cancelled/aborted.
 */
export function showEditBox(canvas, spec, signal) {
  if (signal?.aborted) {
    return Promise.resolve(null);
  }
  const {host, doc} = mountContainer(canvas);
  const {overlay, box} = createBackdrop(doc);

  const title = doc.createElement("div");
  title.textContent = spec.title || "输入文本";
  title.style.cssText = "font-size:16px;font-weight:600;margin-bottom:10px;";
  box.append(title);

  const input = doc.createElement("input");
  input.type = "text";
  input.value = spec.initialText || "";
  input.maxLength = 256;
  input.style.cssText =
    "width:100%;box-sizing:border-box;padding:8px 10px;border-radius:6px;border:1px solid #59698f;" +
    "background:#0f121a;color:#fff;font-size:15px;outline:none;margin-bottom:14px;";
  box.append(input);

  const actions = doc.createElement("div");
  actions.style.cssText = "display:flex;justify-content:flex-end;gap:10px;";
  const cancelBtn = makeButton(doc, "取消", false);
  const okBtn = makeButton(doc, "确定", true);
  actions.append(cancelBtn, okBtn);
  box.append(actions);

  return new Promise(resolve => {
    let settled = false;
    const finish = value => {
      if (settled) return;
      settled = true;
      signal?.removeEventListener("abort", onAbort);
      overlay.remove();
      try {
        canvas.focus();
      } catch {}
      resolve(value);
    };
    const onAbort = () => finish(null);
    signal?.addEventListener("abort", onAbort, {once: true});

    okBtn.addEventListener("click", () => finish(input.value));
    cancelBtn.addEventListener("click", () => finish(null));
    overlay.addEventListener("keydown", event => {
      if (event.isComposing) return;
      if (event.key === "Enter") {
        event.preventDefault();
        event.stopPropagation();
        finish(input.value);
      } else if (event.key === "Escape") {
        event.preventDefault();
        event.stopPropagation();
        finish(null);
      }
    });

    host.append(overlay);
    input.focus();
    input.select();
  });
}
