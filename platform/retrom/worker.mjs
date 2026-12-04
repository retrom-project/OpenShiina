// Retrom OpenShiina Web Worker running Emscripten WASM core + 64 KiB LRU VFS + SaveStore (GPL-3.0-or-later).
import createOpenShiinaModule from "../../build/wasm/openshiina_wasm.mjs";
import {SaveStore} from "./save-store.mjs";

const CHUNK_SIZE = 65536;
const MAX_CACHE_CHUNKS = 128; // 8 MiB bounded LRU cache
const FRAME_INTERVAL_MS = 1000 / 60;
const ENGINE_AUDIO_RATE = 44100;

// Win32 message constants matching openshiina.h / ScnMessage
const WM_ACTIVATEAPP = 0x001c;
const WM_KEYDOWN = 0x0100;
const WM_KEYUP = 0x0101;
const WM_SYSKEYDOWN = 0x0104;
const WM_SYSKEYUP = 0x0105;
const WM_MOUSEMOVE = 0x0200;
const WM_LBUTTONDOWN = 0x0201;
const WM_LBUTTONUP = 0x0202;
const WM_RBUTTONDOWN = 0x0204;
const WM_RBUTTONUP = 0x0205;
const WM_MBUTTONDOWN = 0x0207;
const WM_MBUTTONUP = 0x0208;
const WM_MOUSEWHEEL = 0x020a;

const CODE_TO_VK = {
  Backspace: [0x08, 0x0e],
  Tab: [0x09, 0x0f],
  Enter: [0x0d, 0x1c],
  NumpadEnter: [0x0d, 0x1c],
  ShiftLeft: [0x10, 0x2a],
  ShiftRight: [0x10, 0x36],
  ControlLeft: [0x11, 0x1d],
  ControlRight: [0x11, 0x1d],
  AltLeft: [0x12, 0x38],
  AltRight: [0x12, 0x38],
  Pause: [0x13, 0x45],
  Escape: [0x1b, 0x01],
  Space: [0x20, 0x39],
  PageUp: [0x21, 0x49],
  PageDown: [0x22, 0x51],
  End: [0x23, 0x4f],
  Home: [0x24, 0x47],
  ArrowLeft: [0x25, 0x4b],
  ArrowUp: [0x26, 0x48],
  ArrowRight: [0x27, 0x4d],
  ArrowDown: [0x28, 0x50],
  Insert: [0x2d, 0x52],
  Delete: [0x2e, 0x53],
  F1: [0x70, 0x3b],
  F2: [0x71, 0x3c],
  F3: [0x72, 0x3d],
  F4: [0x73, 0x3e],
  F5: [0x74, 0x3f],
  F6: [0x75, 0x40],
  F7: [0x76, 0x41],
  F8: [0x77, 0x42],
  F9: [0x78, 0x43],
  F10: [0x79, 0x44],
  F11: [0x7a, 0x57],
  F12: [0x7b, 0x58],
};

function mapKeyCode(code) {
  if (CODE_TO_VK[code]) return CODE_TO_VK[code];
  if (code.startsWith("Key") && code.length === 4) {
    const ch = code.charCodeAt(3);
    if (ch >= 65 && ch <= 90) return [ch, 0x1e];
  }
  if (code.startsWith("Digit") && code.length === 6) {
    const ch = code.charCodeAt(5);
    if (ch >= 48 && ch <= 57) return [ch, 0x02];
  }
  if (code.startsWith("Numpad") && code.length === 7) {
    const d = code.charCodeAt(6) - 48;
    if (d >= 0 && d <= 9) return [0x60 + d, 0x52];
  }
  return null;
}

function makeKeyLParam(scan, down, repeat, alt) {
  let lp = 1 | ((scan & 0xff) << 16);
  if (alt) lp |= 1 << 29;
  if (repeat || !down) lp |= 1 << 30;
  if (!down) lp |= 1 << 31;
  return lp | 0;
}

function makePointLParam(x, y) {
  return (((y & 0xffff) << 16) | (x & 0xffff)) | 0;
}

class BoundedChunkCache {
  constructor(files, readState, readData) {
    this.files = files;
    this.readState = readState;
    this.readData = readData;
    this.cache = new Map();
    this.aborted = false;
  }

  fetchChunk(fileId, chunkIndex) {
    const file = this.files[fileId];
    if (!file) return null;
    const offset = chunkIndex * CHUNK_SIZE;
    if (offset >= file.sizeBytes) return null;
    const length = Math.min(CHUNK_SIZE, file.sizeBytes - offset);

    const key = `${fileId}:${chunkIndex}`;
    const hit = this.cache.get(key);
    if (hit) {
      this.cache.delete(key);
      this.cache.set(key, hit);
      return hit;
    }

    if (this.aborted) return null;
    Atomics.store(this.readState, 0, 1);
    self.postMessage({type: "read", file: fileId, offset, length});
    Atomics.wait(this.readState, 0, 1);
    const status = Atomics.load(this.readState, 0);
    if (status === -2) {
      this.aborted = true;
      return null;
    }
    if (status !== 2) {
      throw new Error("OPENSHIINA_READ_FAILED");
    }
    const got = Atomics.load(this.readState, 1);
    const copy = this.readData.slice(0, got);
    if (this.cache.size >= MAX_CACHE_CHUNKS) {
      const oldest = this.cache.keys().next().value;
      this.cache.delete(oldest);
    }
    this.cache.set(key, copy);
    return copy;
  }

  readRange(module, fileId, offset, dstPtr, count) {
    const file = this.files[fileId];
    if (!file || offset < 0 || offset >= file.sizeBytes || count <= 0) return 0;
    const avail = Math.min(count, file.sizeBytes - offset);
    let done = 0;
    while (done < avail) {
      const cur = offset + done;
      const chunkIndex = Math.floor(cur / CHUNK_SIZE);
      const inChunk = cur - chunkIndex * CHUNK_SIZE;
      const chunk = this.fetchChunk(fileId, chunkIndex);
      if (!chunk || inChunk >= chunk.length) break;
      const take = Math.min(avail - done, chunk.length - inChunk);
      module.HEAPU8.set(chunk.subarray(inChunk, inChunk + take), dstPtr + done);
      done += take;
    }
    return done;
  }
}

let wasm = null;
let canvas = null;
let ctx = null;
let saveStore = null;
let audioPort = null;
let audioSampleRate = ENGINE_AUDIO_RATE;
let dialogState = null;
let dialogText = null;
let textDecoder = new TextDecoder("utf-8");

let width = 0;
let height = 0;
let rectPtr = 0;
let audioBufPtr = 0;
let audioBufFrames = 0;
let imageData = null;

let running = false;
let paused = false;
let ended = false;
let timerId = null;
let frames = 0;
let engineClockMs = 0;
let lastTickAt = 0;
let lastStatusPushAt = 0;
let lastReportedStatus = {progress: false, revision: "0", changed: false};

// Held input tracking for clean release on blur/pause
const heldKeys = new Map();
let heldButtons = 0;
let cursorX = 0;
let cursorY = 0;

// Generic pre-menu gameplay screenshot tracker (zero game-specific logic):
// Captures crisp gameplay frame before sudden large menu transitions (e.g. Save Menu open)
// while using live gameplay frame directly on Quick Save!
let lastRenderedRgba = null;
let preMenuRgba = null;
let menuEnteredAt = 0;
let pendingSaveScreenshot = null; // { rgba: Uint8Array, width, height } | null
let lastNonBlackAt = 0;

function isFrameVisuallyNonBlank(rgba) {
  if (!rgba || rgba.length < 16) return false;
  let nonDark = 0;
  const step = Math.max(4, Math.floor(rgba.length / 4096) * 4);
  for (let i = 0; i < rgba.length; i += step) {
    if (rgba[i] > 10 || rgba[i + 1] > 10 || rgba[i + 2] > 10) {
      nonDark += 1;
      if (nonDark >= 16) return true;
    }
  }
  return false;
}

function frameChangeFraction(prev, next) {
  if (!prev || !next || prev.length !== next.length || prev.length === 0) return 1;
  let changed = 0;
  let samples = 0;
  const step = Math.max(4, Math.floor(prev.length / 2048) * 4);
  for (let i = 0; i < prev.length; i += step) {
    samples += 1;
    const dr = Math.abs(prev[i] - next[i]);
    const dg = Math.abs(prev[i + 1] - next[i + 1]);
    const db = Math.abs(prev[i + 2] - next[i + 2]);
    if (dr + dg + db > 36) changed += 1;
  }
  return samples > 0 ? changed / samples : 0;
}

function captureCurrentRgbaCopy() {
  if (!wasm || width <= 0 || height <= 0) return null;
  const ptr = wasm._osi_rgba_ptr();
  if (!ptr) return null;
  const byteLen = width * height * 4;
  return wasm.HEAPU8.slice(ptr, ptr + byteLen);
}

function latchScreenshotForSavePoint() {
  const now = performance.now();
  const usePreMenu = preMenuRgba && menuEnteredAt > 0 && now - menuEnteredAt <= 15000 && isFrameVisuallyNonBlank(preMenuRgba);
  if (usePreMenu) {
    pendingSaveScreenshot = {rgba: preMenuRgba.slice(), width, height};
    return;
  }
  const live = captureCurrentRgbaCopy();
  if (live && isFrameVisuallyNonBlank(live)) {
    pendingSaveScreenshot = {rgba: live, width, height};
  } else if (preMenuRgba && isFrameVisuallyNonBlank(preMenuRgba)) {
    pendingSaveScreenshot = {rgba: preMenuRgba.slice(), width, height};
  }
}

function pushStatus(type = "status", force = false) {
  if (!saveStore) return;
  const s = saveStore.status();
  const now = performance.now();
  if (
    !force &&
    type === "status" &&
    s.progress === lastReportedStatus.progress &&
    s.revision === lastReportedStatus.revision &&
    s.changed === lastReportedStatus.changed &&
    now - lastStatusPushAt < 200
  ) {
    return;
  }
  lastStatusPushAt = now;
  lastReportedStatus = s;
  self.postMessage({
    type,
    frames,
    progress: s.progress,
    revision: s.revision,
    changed: s.changed,
  });
}

function syncWasmSavesIntoStore(changedHintName = null) {
  if (!wasm || !saveStore) return;
  const count = wasm._osi_save_count();
  const present = new Set();
  let anySavePoint = false;
  for (let i = 0; i < count; i += 1) {
    const pathPtr = wasm._osi_save_path(i);
    const size = wasm._osi_save_size(i);
    const dataPtr = wasm._osi_save_data(i);
    const rel = wasm.UTF8ToString(pathPtr);
    if (!rel) continue;
    present.add(rel);
    const bytes = size > 0 && dataPtr ? wasm.HEAPU8.subarray(dataPtr, dataPtr + size) : new Uint8Array(0);
    const res = saveStore.write(rel, bytes);
    if (res.isSavePoint) anySavePoint = true;
  }
  // Remove any deleted save files no longer present in WASM VFS
  for (const item of saveStore.restoreFiles()) {
    if (!present.has(item.path)) {
      saveStore.remove(item.path);
    }
  }
  if (anySavePoint) {
    latchScreenshotForSavePoint();
    pushStatus("status", true);
  } else if (changedHintName) {
    pushStatus("status", false);
  }
}

function resizeCanvasIfNeeded() {
  if (!wasm || !canvas) return;
  const w = wasm._osi_width();
  const h = wasm._osi_height();
  if (w <= 0 || h <= 0 || (w === width && h === height && ctx)) return;
  width = w;
  height = h;
  canvas.width = w;
  canvas.height = h;
  ctx = canvas.getContext("2d", {alpha: false});
  imageData = ctx ? ctx.createImageData(w, h) : null;
  lastRenderedRgba = null;
  preMenuRgba = null;
  self.postMessage({type: "size", width: w, height: h});
}

function presentFrame(forceFull = false) {
  if (!wasm || !ctx || !rectPtr) return false;
  const changed = wasm._osi_picture_rgba(rectPtr, forceFull ? 1 : 0);
  if (!changed) return false;
  resizeCanvasIfNeeded();
  const l = wasm.HEAP32[rectPtr >> 2];
  const t = wasm.HEAP32[(rectPtr >> 2) + 1];
  const r = wasm.HEAP32[(rectPtr >> 2) + 2];
  const b = wasm.HEAP32[(rectPtr >> 2) + 3];
  if (r <= l || b <= t) return false;

  const ptr = wasm._osi_rgba_ptr();
  if (!ptr || !imageData) return false;
  const byteLen = width * height * 4;
  const view = wasm.HEAPU8.subarray(ptr, ptr + byteLen);

  // Track sudden full-screen menu transitions (e.g. entering Save Menu) vs steady gameplay.
  const now = performance.now();
  const dirtyAreaRatio = ((r - l) * (b - t)) / Math.max(1, width * height);
  if (dirtyAreaRatio >= 0.65 && lastRenderedRgba && isFrameVisuallyNonBlank(lastRenderedRgba)) {
    const frac = frameChangeFraction(lastRenderedRgba, view);
    if (frac >= 0.45 && saveStore?.hasUserInteraction) {
      if (!menuEnteredAt || now - menuEnteredAt > 15000) {
        preMenuRgba = lastRenderedRgba.slice();
      }
      menuEnteredAt = now;
    }
  }

  imageData.data.set(view);
  ctx.putImageData(imageData, 0, 0, l, t, r - l, b - t);

  if (isFrameVisuallyNonBlank(view)) {
    if (!lastRenderedRgba || lastRenderedRgba.length !== byteLen) {
      lastRenderedRgba = new Uint8Array(byteLen);
    }
    lastRenderedRgba.set(view);
    lastNonBlackAt = now;
  }
  return true;
}

function pumpAudio(requestedFrames) {
  if (!wasm || !audioPort || paused || ended || !running) {
    const silence = new Float32Array(requestedFrames * 2);
    audioPort?.postMessage(silence, [silence.buffer]);
    return;
  }
  const needEngineFrames =
    audioSampleRate === ENGINE_AUDIO_RATE
      ? requestedFrames
      : Math.max(1, Math.ceil((requestedFrames * ENGINE_AUDIO_RATE) / audioSampleRate) + 1);
  if (needEngineFrames > audioBufFrames) {
    if (audioBufPtr) wasm._free(audioBufPtr);
    audioBufPtr = wasm._malloc(needEngineFrames * 2 * 4);
    audioBufFrames = needEngineFrames;
  }
  wasm._osi_mix(audioBufPtr, needEngineFrames);
  const src = wasm.HEAPF32.subarray(audioBufPtr >> 2, (audioBufPtr >> 2) + needEngineFrames * 2);
  let out;
  if (audioSampleRate === ENGINE_AUDIO_RATE) {
    out = new Float32Array(requestedFrames * 2);
    out.set(src.subarray(0, requestedFrames * 2));
  } else {
    out = new Float32Array(requestedFrames * 2);
    const ratio = ENGINE_AUDIO_RATE / audioSampleRate;
    for (let i = 0; i < requestedFrames; i += 1) {
      const pos = i * ratio;
      const idx = Math.min(needEngineFrames - 2, Math.floor(pos));
      const frac = pos - idx;
      const s0 = idx * 2;
      const s1 = s0 + 2;
      out[i * 2] = src[s0] + (src[s1] - src[s0]) * frac;
      out[i * 2 + 1] = src[s0 + 1] + (src[s1 + 1] - src[s0 + 1]) * frac;
    }
  }
  audioPort.postMessage(out, [out.buffer]);
}

function releaseAllInputs() {
  if (!wasm) return;
  const pt = makePointLParam(cursorX, cursorY);
  if (heldButtons & 1) wasm._osi_message(WM_LBUTTONUP, 0, pt);
  if (heldButtons & 2) wasm._osi_message(WM_RBUTTONUP, 0, pt);
  if (heldButtons & 4) wasm._osi_message(WM_MBUTTONUP, 0, pt);
  heldButtons = 0;
  for (const [vk, scan] of heldKeys.entries()) {
    wasm._osi_message(WM_KEYUP, vk, makeKeyLParam(scan, false, false, false));
  }
  heldKeys.clear();
}

function handleInput(input) {
  if (!wasm || paused || ended) return;
  if (input.kind === "release") {
    releaseAllInputs();
    return;
  }
  if (input.kind === "cursor") {
    cursorX = input.x | 0;
    cursorY = input.y | 0;
    wasm._osi_message(WM_MOUSEMOVE, heldButtons, makePointLParam(cursorX, cursorY));
    return;
  }
  if (input.kind === "pointer") {
    cursorX = input.x | 0;
    cursorY = input.y | 0;
    const pt = makePointLParam(cursorX, cursorY);
    if (input.pressed) {
      saveStore?.markUserInteraction();
      // Right-click commonly opens in-game Save/Load/System menu: snapshot pre-menu gameplay frame!
      if (input.button === 2 && lastRenderedRgba && isFrameVisuallyNonBlank(lastRenderedRgba)) {
        preMenuRgba = lastRenderedRgba.slice();
        menuEnteredAt = performance.now();
      }
    }
    if (input.button === 0) {
      heldButtons = input.pressed ? heldButtons | 1 : heldButtons & ~1;
      wasm._osi_message(input.pressed ? WM_LBUTTONDOWN : WM_LBUTTONUP, heldButtons, pt);
    } else if (input.button === 2) {
      heldButtons = input.pressed ? heldButtons | 2 : heldButtons & ~2;
      wasm._osi_message(input.pressed ? WM_RBUTTONDOWN : WM_RBUTTONUP, heldButtons, pt);
    } else if (input.button === 1) {
      heldButtons = input.pressed ? heldButtons | 4 : heldButtons & ~4;
      wasm._osi_message(input.pressed ? WM_MBUTTONDOWN : WM_MBUTTONUP, heldButtons, pt);
    }
    return;
  }
  if (input.kind === "wheel") {
    saveStore?.markUserInteraction();
    const delta = input.deltaY < 0 ? 120 : -120;
    const wp = ((delta << 16) | (heldButtons & 0xffff)) | 0;
    wasm._osi_message(WM_MOUSEWHEEL, wp, makePointLParam(cursorX, cursorY));
    return;
  }
  if (input.kind === "key") {
    const mapped = mapKeyCode(input.code);
    if (!mapped) return;
    const [vk, scan] = mapped;
    if (input.pressed) {
      saveStore?.markUserInteraction();
      if (vk === 0x1b && lastRenderedRgba && isFrameVisuallyNonBlank(lastRenderedRgba)) {
        preMenuRgba = lastRenderedRgba.slice();
        menuEnteredAt = performance.now();
      }
      heldKeys.set(vk, scan);
    } else {
      heldKeys.delete(vk);
    }
    const msg = input.altKey ? (input.pressed ? WM_SYSKEYDOWN : WM_SYSKEYUP) : input.pressed ? WM_KEYDOWN : WM_KEYUP;
    wasm._osi_message(msg, vk, makeKeyLParam(scan, input.pressed, input.repeat, input.altKey));
  }
}

function scheduleNextTick() {
  if (!running || paused || ended) return;
  const elapsed = performance.now() - lastTickAt;
  const delay = Math.max(0, Math.round(FRAME_INTERVAL_MS - elapsed));
  timerId = setTimeout(tick, delay);
}

function tick() {
  timerId = null;
  if (!running || paused || ended || !wasm) return;
  const now = performance.now();
  const dt = Math.min(50, Math.max(1, Math.round(now - lastTickAt || FRAME_INTERVAL_MS)));
  lastTickAt = now;
  engineClockMs = (engineClockMs + dt) >>> 0;

  try {
    const rc = wasm._osi_frame(engineClockMs);
    if (rc < 0) {
      const errPtr = wasm._osi_last_error();
      const errMsg = errPtr ? wasm.UTF8ToString(errPtr) : "OPENSHIINA_ENGINE_ERROR";
      running = false;
      ended = true;
      self.postMessage({type: "failure", error: errMsg});
      return;
    }
    frames += 1;
    presentFrame(false);
    pushStatus("status", false);
    if (rc === 0) {
      running = false;
      ended = true;
      pushStatus("status", true);
      self.postMessage({type: "exit"});
      return;
    }
  } catch (error) {
    running = false;
    ended = true;
    self.postMessage({type: "failure", error: error instanceof Error ? error.message : String(error)});
    return;
  }
  scheduleNextTick();
}

async function encodePngOrRgba(rgba, w, h) {
  if (typeof OffscreenCanvas === "function") {
    try {
      const off = new OffscreenCanvas(w, h);
      const c = off.getContext("2d", {alpha: false});
      if (c) {
        c.putImageData(new ImageData(new Uint8ClampedArray(rgba.buffer, rgba.byteOffset, rgba.byteLength), w, h), 0, 0);
        const blob = await off.convertToBlob({type: "image/png"});
        if (blob?.size) return {blob};
      }
    } catch {}
  }
  const copy = rgba.slice();
  return {rgba: {kind: "rgba", buffer: copy.buffer, width: w, height: h}};
}

async function startEngine(msg) {
  const readState = new Int32Array(msg.readShared, 0, 4);
  const readData = new Uint8Array(msg.readShared, 16);
  dialogState = new Int32Array(msg.dialogShared, 0, 4);
  dialogText = new Uint8Array(msg.dialogShared, 16);

  canvas = msg.canvas;
  audioSampleRate = msg.sampleRate || ENGINE_AUDIO_RATE;
  audioPort = msg.audioPort;
  audioPort.onmessage = event => {
    pumpAudio(Math.max(128, Math.min(8192, event.data | 0)));
  };

  saveStore = new SaveStore(msg.identity, msg.restore || null);
  const chunkCache = new BoundedChunkCache(msg.files, readState, readData);

  wasm = await createOpenShiinaModule({
    locateFile: path => (path.endsWith(".wasm") ? msg.wasmURL : path),
  });

  globalThis.__openshiinaHost = {
    readRange: (fileId, offset, dstPtr, count) => chunkCache.readRange(wasm, fileId, offset, dstPtr, count),
    onTitle: () => {},
    onShowPointer: shown => {
      self.postMessage({type: "pointerVisible", shown: Boolean(shown)});
    },
    messageBox: (text, caption, mbType) => {
      Atomics.store(dialogState, 0, 1);
      self.postMessage({type: "messageBox", text, caption, flags: mbType});
      Atomics.wait(dialogState, 0, 1);
      const st = Atomics.load(dialogState, 0);
      if (st !== 2) return 2;
      return Atomics.load(dialogState, 1);
    },
    editBox: (initialText, x, y, w, h) => {
      Atomics.store(dialogState, 0, 1);
      self.postMessage({type: "editBox", initialText, x, y, w, h});
      Atomics.wait(dialogState, 0, 1);
      const st = Atomics.load(dialogState, 0);
      if (st !== 2 || Atomics.load(dialogState, 1) !== 1) return null;
      const len = Atomics.load(dialogState, 2);
      return textDecoder.decode(dialogText.slice(0, len));
    },
    onSaveEvent: name => {
      syncWasmSavesIntoStore(name);
    },
  };

  wasm._osi_vfs_reset();

  // Register game files into WASM VFS (metadata only — zero bytes eagerly loaded!)
  for (let i = 0; i < msg.files.length; i += 1) {
    const file = msg.files[i];
    const byteLen = wasm.lengthBytesUTF8(file.path) + 1;
    const ptr = wasm._malloc(byteLen);
    wasm.stringToUTF8(file.path, ptr, byteLen);
    wasm._osi_vfs_add_game_file(ptr, file.sizeBytes);
    wasm._free(ptr);
  }

  // Restore host-owned save files ONLY when restore snapshot was provided (empty dir on fresh launch!)
  for (const item of saveStore.restoreFiles()) {
    const pLen = wasm.lengthBytesUTF8(item.path) + 1;
    const pPtr = wasm._malloc(pLen);
    wasm.stringToUTF8(item.path, pPtr, pLen);
    const dPtr = item.bytes.length > 0 ? wasm._malloc(item.bytes.length) : 0;
    if (dPtr) wasm.HEAPU8.set(item.bytes, dPtr);
    wasm._osi_vfs_set_save_file(pPtr, dPtr, item.bytes.length);
    if (dPtr) wasm._free(dPtr);
    wasm._free(pPtr);
  }

  // Load bundled NotoSansSC OFL font into FreeType WebFonts
  const fontBytes = new Uint8Array(msg.font);
  const fPtr = wasm._malloc(fontBytes.length);
  wasm.HEAPU8.set(fontBytes, fPtr);
  const fontOk = wasm._osi_font_load(fPtr, fontBytes.length);
  wasm._free(fPtr);
  if (!fontOk) {
    throw new Error("OPENSHIINA_FONT_INIT_FAILED");
  }

  // Initialize OpenShiina engine
  const encStr = msg.textEncoding || "auto";
  const encLen = wasm.lengthBytesUTF8(encStr) + 1;
  const encPtr = wasm._malloc(encLen);
  wasm.stringToUTF8(encStr, encPtr, encLen);
  const created = wasm._osi_create(encPtr);
  wasm._free(encPtr);
  if (!created) {
    const errPtr = wasm._osi_last_error();
    throw new Error(errPtr ? wasm.UTF8ToString(errPtr) : "OPENSHIINA_INIT_FAILED");
  }

  rectPtr = wasm._malloc(16);
  resizeCanvasIfNeeded();
  wasm._osi_message(WM_ACTIVATEAPP, 1, 0);

  // Run one initial frame so canvas dimensions and first frame are ready immediately
  engineClockMs = 16;
  lastTickAt = performance.now();
  const firstRc = wasm._osi_frame(engineClockMs);
  if (firstRc < 0) {
    const errPtr = wasm._osi_last_error();
    throw new Error(errPtr ? wasm.UTF8ToString(errPtr) : "OPENSHIINA_FIRST_FRAME_FAILED");
  }
  frames = 1;
  presentFrame(true);

  running = firstRc !== 0;
  ended = firstRc === 0;
  pushStatus("started", true);
  if (running) {
    scheduleNextTick();
  } else {
    self.postMessage({type: "exit"});
  }
}

self.onmessage = async event => {
  const msg = event.data;
  try {
    if (msg.type === "start") {
      await startEngine(msg);
      return;
    }
    if (msg.type === "input") {
      handleInput(msg.input);
      return;
    }
    if (msg.type === "acknowledge") {
      saveStore?.acknowledge(msg.revision);
      pushStatus("status", true);
      return;
    }
    if (msg.type === "pause") {
      paused = true;
      if (timerId !== null) {
        clearTimeout(timerId);
        timerId = null;
      }
      releaseAllInputs();
      wasm?._osi_message(WM_ACTIVATEAPP, 0, 0);
      self.postMessage({type: "result", id: msg.id, value: true});
      return;
    }
    if (msg.type === "resume") {
      paused = false;
      lastTickAt = performance.now();
      wasm?._osi_message(WM_ACTIVATEAPP, 1, 0);
      if (running && !ended && timerId === null) scheduleNextTick();
      self.postMessage({type: "result", id: msg.id, value: true});
      return;
    }
    if (msg.type === "screenshot") {
      const rgba = captureCurrentRgbaCopy() || lastRenderedRgba;
      if (!rgba || width <= 0 || height <= 0) {
        throw new Error("OPENSHIINA_SCREENSHOT_UNAVAILABLE");
      }
      const encoded = await encodePngOrRgba(rgba, width, height);
      if (encoded.blob) {
        self.postMessage({type: "result", id: msg.id, value: encoded.blob});
      } else {
        self.postMessage({type: "result", id: msg.id, value: encoded.rgba}, [encoded.rgba.buffer]);
      }
      return;
    }
    if (msg.type === "export") {
      syncWasmSavesIntoStore();
      const needsShot = saveStore.hasUnexportedSavePoint();
      let shotBlob = null;
      let rgbaTransfer = null;
      if (needsShot) {
        const chosen = pendingSaveScreenshot || (lastRenderedRgba ? {rgba: lastRenderedRgba, width, height} : null);
        pendingSaveScreenshot = null;
        if (chosen && chosen.rgba && chosen.width > 0 && chosen.height > 0) {
          const encoded = await encodePngOrRgba(chosen.rgba, chosen.width, chosen.height);
          if (encoded.blob) shotBlob = encoded.blob;
          else if (encoded.rgba) rgbaTransfer = encoded.rgba;
        }
      }
      const exported = saveStore.export(shotBlob);
      if (rgbaTransfer) {
        self.postMessage(
          {type: "result", id: msg.id, value: {...exported, rgbaScreenshot: rgbaTransfer}},
          [rgbaTransfer.buffer],
        );
      } else {
        self.postMessage({type: "result", id: msg.id, value: exported});
      }
      return;
    }
  } catch (error) {
    const message = error instanceof Error ? error.message : String(error);
    if (typeof msg.id === "number") {
      self.postMessage({type: "result", id: msg.id, error: message});
    } else {
      self.postMessage({type: "failure", error: message});
    }
  }
};
