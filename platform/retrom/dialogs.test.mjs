import test from "node:test";
import assert from "node:assert/strict";
import {showEditBox, showMessageBox} from "./dialogs.mjs";

function makeFakeDom() {
  const createEl = tag => {
    const el = {
      tagName: tag.toUpperCase(),
      style: {},
      dataset: {},
      attributes: new Map(),
      children: [],
      listeners: new Map(),
      parentElement: null,
      textContent: "",
      value: "",
      focused: false,
      selected: false,
      setAttribute(k, v) {
        this.attributes.set(k, String(v));
      },
      getAttribute(k) {
        return this.attributes.get(k) ?? null;
      },
      append(...nodes) {
        for (const n of nodes) {
          n.parentElement = this;
          this.children.push(n);
        }
      },
      remove() {
        if (!this.parentElement) return;
        const idx = this.parentElement.children.indexOf(this);
        if (idx >= 0) this.parentElement.children.splice(idx, 1);
        this.parentElement = null;
      },
      addEventListener(name, fn) {
        const list = this.listeners.get(name) || [];
        list.push(fn);
        this.listeners.set(name, list);
      },
      dispatch(name, event = {}) {
        for (const fn of this.listeners.get(name) || []) fn(event);
      },
      focus() {
        this.focused = true;
      },
      select() {
        this.selected = true;
      },
    };
    return el;
  };

  const doc = {
    defaultView: {
      getComputedStyle: el => ({position: el.style.position || "static"}),
    },
    createElement: createEl,
  };
  const host = createEl("div");
  host.ownerDocument = doc;
  const canvas = createEl("canvas");
  canvas.ownerDocument = doc;
  host.append(canvas);
  return {host, canvas};
}

test("showMessageBox mounts strictly inside canvas.parentElement and aborts cleanly on close", async () => {
  const {host, canvas} = makeFakeDom();
  const ac = new AbortController();
  const promise = showMessageBox(canvas, {text: "确认存档？", caption: "确认", type: 4}, ac.signal);

  assert.equal(host.children.length, 2);
  const overlay = host.children[1];
  assert.equal(overlay.getAttribute("role"), "dialog");
  assert.equal(overlay.getAttribute("aria-modal"), "true");
  assert.match(overlay.style.cssText, /position:absolute;inset:0/);

  ac.abort();
  const answer = await promise;
  assert.equal(answer, 7); // No fallback on MB_YESNO abort
  assert.equal(host.children.length, 1); // Cleaned up immediately!
});

test("showEditBox accepts user input and removes overlay on Enter", async () => {
  const {host, canvas} = makeFakeDom();
  const ac = new AbortController();
  const promise = showEditBox(canvas, {initialText: "默认名"}, ac.signal);

  assert.equal(host.children.length, 2);
  const overlay = host.children[1];
  const box = overlay.children[0];
  const input = box.children[1];
  assert.equal(input.value, "默认名");
  input.value = "玩家名称";
  overlay.dispatch("keydown", {key: "Enter", isComposing: false, preventDefault() {}, stopPropagation() {}});

  const result = await promise;
  assert.equal(result, "玩家名称");
  assert.equal(host.children.length, 1);
});
