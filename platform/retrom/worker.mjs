// Retrom OpenShiina Web Worker running Emscripten WASM core + 256 KiB LRU VFS + SaveStore (GPL-3.0-or-later).
import createOpenShiinaModule from "../../build/wasm/openshiina_wasm.mjs";
import {SaveStore} from "./save-store.mjs";
import {errorMessage} from "./realm.mjs";
import {ScreenshotTracker} from "./screenshot-tracker.mjs";

const CHUNK_SIZE = 262144; // 256 KiB aligned with retrom-runtime networkWindowBytes
const MAX_CACHE_CHUNKS = 128; // 32 MiB bounded LRU cache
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
    this.maxBatchChunks = Math.max(1, Math.floor(readData.byteLength / CHUNK_SIZE));
    this.cache = new Map();
    this.aborted = false;
  }

  putCache(key, copy) {
    if (this.cache.has(key)) {
      this.cache.delete(key);
    } else if (this.cache.size >= MAX_CACHE_CHUNKS) {
      const oldest = this.cache.keys().next().value;
      this.cache.delete(oldest);
    }
    this.cache.set(key, copy);
  }

  fetchSpan(fileId, startChunk, chunkCount) {
    const file = this.files[fileId];
    if (!file || this.aborted) return 0;
    const offset = startChunk * CHUNK_SIZE;
    if (offset >= file.sizeBytes) return 0;
    const spanBytes = Math.min(chunkCount * CHUNK_SIZE, file.sizeBytes - offset, this.readData.byteLength);
    if (spanBytes <= 0) return 0;

    Atomics.store(this.readState, 0, 1);
    self.postMessage({type: "read", file: fileId, offset, length: spanBytes});
    Atomics.wait(this.readState, 0, 1);
    const status = Atomics.load(this.readState, 0);
    if (status === -2) {
      this.aborted = true;
      return 0;
    }
    if (status !== 2) {
      throw new Error("OPENSHIINA_READ_FAILED");
    }
    const got = Atomics.load(this.readState, 1);
    for (let pos = 0, c = startChunk; pos < got; pos += CHUNK_SIZE, c += 1) {
      const len = Math.min(CHUNK_SIZE, got - pos);
      const key = `${fileId}:${c}`;
      this.putCache(key, this.readData.slice(pos, pos + len));
    }
    return got;
  }

  readRange(module, fileId, offset, dstPtr, count) {
    const file = this.files[fileId];
    if (!file || offset < 0 || offset >= file.sizeBytes || count <= 0) return 0;
    const avail = Math.min(count, file.sizeBytes - offset);
    const lastChunk = Math.floor((offset + avail - 1) / CHUNK_SIZE);
    let done = 0;
    while (done < avail) {
      const cur = offset + done;
      const chunkIndex = Math.floor(cur / CHUNK_SIZE);
      const inChunk = cur - chunkIndex * CHUNK_SIZE;
      const key = `${fileId}:${chunkIndex}`;
      const hit = this.cache.get(key);
      if (hit) {
        this.cache.delete(key);
        this.cache.set(key, hit);
        if (inChunk >= hit.length) break;
        const take = Math.min(avail - done, hit.length - inChunk);
        module.HEAPU8.set(hit.subarray(inChunk, inChunk + take), dstPtr + done);
        done += take;
        continue;
      }
      // Coalesce consecutive uncached 256 KiB chunks up to maxBatchChunks (4 MiB) into a single
      // Worker <-> Main sync IPC so bridge.mjs pipelines bounded <= 256 KiB Range reads in parallel.
      let run = 1;
      const maxRun = Math.min(this.maxBatchChunks, lastChunk - chunkIndex + 1);
      while (run < maxRun && !this.cache.has(`${fileId}:${chunkIndex + run}`)) {
        run += 1;
      }
      const got = this.fetchSpan(fileId, chunkIndex, run);
      if (got <= inChunk) break;
      const take = Math.min(avail - done, got - inChunk);
      module.HEAPU8.set(this.readData.subarray(inChunk, inChunk + take), dstPtr + done);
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
let directImageData = null;
let directImageBuffer = null;
let directImagePtr = 0;
let directImageSupported = true;
let sharedReadState = null;

let running = false;
let paused = false;
let ended = false;
let timerId = null;
let frames = 0;
let engineClockMs = 0;
let lastTickAt = 0;
let nextFrameTargetAt = 0;
let lastStatusPushAt = 0;
let lastReportedStatus = {progress: false, revision: "0", changed: false};
const syncedSaveVersions = new Map();

// Held input tracking for clean release on blur/pause
const heldKeys = new Map();
let heldButtons = 0;
let cursorX = 0;
let cursorY = 0;

// Generic gameplay screenshot tracker (zero per-game logic):
// Combines engine full-res save-thumbnail source latch, live dialogue epoch (0083/00A0/00A1),
// and cumulative-anchor pre-menu gameplay frame tracking.
const screenshotTracker = new ScreenshotTracker();
let pendingSaveScreenshot = null; // { rgba: Uint8Array, width, height } | null
let gameplayEpochAtLastInput = 0;
let lastUserInputFrame = -1000;
let inputFocused = true;
// Map<normalizedRelPath | "*", { gpAtInput, gpAtWrite, framesLeft, shot, inMenuAtWrite, spontaneous }>
const pendingSaveWrites = new Map();
const MENU_SAVE_SETTLE_FRAMES = 8;
const GAMEPLAY_SAVE_SETTLE_FRAMES = 36;
const SPONTANEOUS_WRITE_INPUT_WINDOW_FRAMES = 18;

function getLiveRgbaView() {
  if (!wasm || width <= 0 || height <= 0) return null;
  const ptr = wasm._osi_rgba_ptr();
  if (!ptr) return null;
  const byteLen = width * height * 4;
  return wasm.HEAPU8.subarray(ptr, ptr + byteLen);
}

function captureCurrentRgbaCopy() {
  const view = getLiveRgbaView();
  return view ? view.slice() : null;
}

function readEngineSaveThumb() {
  if (!wasm || typeof wasm._osi_save_thumb_epoch !== "function") return null;
  const epoch = wasm._osi_save_thumb_epoch() | 0;
  if (epoch <= 0) return null;
  const tw = wasm._osi_save_thumb_width() | 0;
  const th = wasm._osi_save_thumb_height() | 0;
  const ptr = wasm._osi_save_thumb_rgba_ptr();
  if (!ptr || tw <= 0 || th <= 0) return null;
  const byteLen = tw * th * 4;
  return {epoch, width: tw, height: th, rgba: wasm.HEAPU8.subarray(ptr, ptr + byteLen)};
}

function captureCandidateScreenshot(gpEpoch) {
  const live = getLiveRgbaView();
  const engineThumb = readEngineSaveThumb();
  const chosen = screenshotTracker.selectForSavePoint({
    liveRgba: live,
    width,
    height,
    gameplayEpoch: gpEpoch,
    engineThumb,
  });
  return chosen ? {rgba: chosen.rgba, width: chosen.width, height: chosen.height, source: chosen.source} : null;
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

function normalizeEventSaveKey(rawName) {
  if (!rawName) return "*";
  const cleaned = String(rawName).replace(/\\/g, "/").replace(/^\/+/, "");
  return cleaned ? cleaned.toLowerCase() : "*";
}

function scheduleSaveWrite(rawName = "") {
  if (!wasm || !saveStore) return;
  const curGp = typeof wasm._osi_gameplay_epoch === "function" ? wasm._osi_gameplay_epoch() | 0 : 0;
  const key = normalizeEventSaveKey(rawName);
  if (key !== "*") {
    saveStore.notePresentFiles([key]);
  }
  const inMenu = screenshotTracker.inMenu;
  // A live-gameplay write firing without recent canvas input (e.g. timer auto-save >300ms after
  // last click, or during blur/pause/WM_ACTIVATEAPP) is automatic rather than a player QSave click.
  const spontaneous =
    !inMenu && (!inputFocused || paused || frames - lastUserInputFrame > SPONTANEOUS_WRITE_INPUT_WINDOW_FRAMES);
  // Avoid copying an 8.3 MB 1080p screenshot on every click for known rolling auto/system files.
  const skipShot = curGp <= 0 || spontaneous || Boolean(rawName && saveStore.isLikelyRollingOrGlobal(rawName));
  const shot = skipShot ? null : captureCandidateScreenshot(curGp);
  const existing = pendingSaveWrites.get(key);
  if (!existing) {
    const settleFrames =
      spontaneous ? 1 : inMenu || skipShot ? MENU_SAVE_SETTLE_FRAMES : GAMEPLAY_SAVE_SETTLE_FRAMES;
    pendingSaveWrites.set(key, {
      gpAtInput: gameplayEpochAtLastInput,
      gpAtWrite: curGp,
      framesLeft: settleFrames,
      shot,
      inMenuAtWrite: inMenu,
      spontaneous,
    });
  } else {
    // If dialogue already advanced since the first queued write for this file, or this write fired
    // spontaneously without user input, flush immediately as rolling auto-save into global/.
    if (spontaneous) {
      existing.spontaneous = true;
      flushPendingSaveEntries([key], false);
      return;
    }
    if (curGp > existing.gpAtWrite) {
      flushPendingSaveEntries([key], false);
      return;
    }
    if (inMenu && existing.inMenuAtWrite) {
      existing.framesLeft = Math.max(existing.framesLeft, 4);
    }
    if (shot && (!existing.shot || shot.source === "engine-thumbnail")) {
      existing.shot = shot;
    }
  }
}

function flushMenuPendingSaves() {
  if (!pendingSaveWrites.size) return;
  const menuKeys = [];
  for (const [key, entry] of pendingSaveWrites) {
    if (entry.inMenuAtWrite) menuKeys.push(key);
  }
  if (menuKeys.length > 0) {
    flushPendingSaveEntries(menuKeys, false);
  }
}

function tickPendingSaves(forceAll = false, allowUnsettledLive = false) {
  if (!wasm || !saveStore) return;
  if (pendingSaveWrites.size === 0) {
    if (forceAll) {
      const currentGp = typeof wasm._osi_gameplay_epoch === "function" ? wasm._osi_gameplay_epoch() | 0 : 0;
      syncWasmSavesIntoStore(null, currentGp > gameplayEpochAtLastInput, null, false, currentGp);
    }
    return;
  }
  const currentGp = typeof wasm._osi_gameplay_epoch === "function" ? wasm._osi_gameplay_epoch() | 0 : 0;
  const readyKeys = [];
  for (const [key, entry] of pendingSaveWrites) {
    const advanced = Boolean(entry.spontaneous) || currentGp > entry.gpAtInput || currentGp > entry.gpAtWrite;
    if (advanced) {
      readyKeys.push(key);
      continue;
    }
    // Pause live-gameplay settle countdown while unfocused/paused so external UI interaction (e.g.
    // host toolbar/debug panel blur) never prematurely promotes an unseen rolling auto-save.
    if (!entry.inMenuAtWrite && !inputFocused && !allowUnsettledLive) {
      continue;
    }
    if (!forceAll) {
      entry.framesLeft -= 1;
    }
    if (entry.framesLeft <= 0 || (forceAll && (entry.inMenuAtWrite || allowUnsettledLive))) {
      readyKeys.push(key);
    }
  }
  if (readyKeys.length > 0) {
    flushPendingSaveEntries(readyKeys, forceAll && allowUnsettledLive);
  } else if (forceAll) {
    syncWasmSavesIntoStore(null, currentGp > gameplayEpochAtLastInput, null, false, currentGp);
  }
}

function flushPendingSaveEntries(keys, syncAllRemaining = false) {
  if (!wasm || !saveStore) return;
  const currentGp = typeof wasm._osi_gameplay_epoch === "function" ? wasm._osi_gameplay_epoch() | 0 : 0;
  const flushedMap = new Map();
  let chosenShot = null;
  let wildcardAdvanced = null;
  for (const key of keys) {
    const entry = pendingSaveWrites.get(key);
    if (!entry) continue;
    pendingSaveWrites.delete(key);
    const advanced = Boolean(entry.spontaneous) || currentGp > entry.gpAtInput || currentGp > entry.gpAtWrite;
    if (key === "*") {
      wildcardAdvanced = wildcardAdvanced === null ? advanced : wildcardAdvanced || advanced;
    } else {
      flushedMap.set(key, advanced);
    }
    if (!advanced && entry.shot && (!chosenShot || entry.shot.source === "engine-thumbnail")) {
      chosenShot = entry.shot;
    }
  }
  const defaultAdvanced =
    wildcardAdvanced !== null ? wildcardAdvanced : currentGp > gameplayEpochAtLastInput;
  const filterKeys = syncAllRemaining || wildcardAdvanced !== null ? null : flushedMap;
  syncWasmSavesIntoStore(filterKeys, defaultAdvanced, chosenShot, true, currentGp);
}

function syncWasmSavesIntoStore(
  perFileAdvancedMap = null,
  defaultDialogueAdvanced = false,
  preCapturedShot = null,
  fromEvent = false,
  currentGp = 0,
) {
  if (!wasm || !saveStore) return;
  const count = wasm._osi_save_count();
  const hasVersions = typeof wasm._osi_save_version === "function";
  const present = new Set();
  const indexed = [];
  for (let i = 0; i < count; i += 1) {
    const pathPtr = wasm._osi_save_path(i);
    const rel = wasm.UTF8ToString(pathPtr);
    if (!rel) continue;
    const key = normalizeEventSaveKey(rel);
    present.add(rel);
    indexed.push({i, rel, key});
  }
  // Inform SaveStore of all present VFS save paths first so structural per-slot detection
  // sees explicit numbered files before unnumbered companion files written in the same frame.
  saveStore.notePresentFiles(present);

  let anySavePoint = false;
  for (const {i, rel, key} of indexed) {
    if (perFileAdvancedMap && !perFileAdvancedMap.has(key)) {
      // Leave unrelated files still waiting in pendingSaveWrites untouched until their own window settles.
      if (pendingSaveWrites.has(key)) continue;
    }
    if (hasVersions) {
      const ver = wasm._osi_save_version(i) >>> 0;
      if (ver !== 0 && syncedSaveVersions.get(rel) === ver) {
        continue;
      }
      syncedSaveVersions.set(rel, ver);
    }
    const size = wasm._osi_save_size(i);
    const dataPtr = wasm._osi_save_data(i);
    const bytes = size > 0 && dataPtr ? wasm.HEAPU8.subarray(dataPtr, dataPtr + size) : new Uint8Array(0);
    const dialogueAdvancedSinceInput =
      perFileAdvancedMap && perFileAdvancedMap.has(key) ? perFileAdvancedMap.get(key) : defaultDialogueAdvanced;
    const res = saveStore.write(rel, bytes, {dialogueAdvancedSinceInput, gameplayEpoch: currentGp});
    if (res.isSavePoint) anySavePoint = true;
  }
  // Remove any deleted save files no longer present in WASM VFS
  for (const item of saveStore.restoreFiles()) {
    if (!present.has(item.path)) {
      syncedSaveVersions.delete(item.path);
      saveStore.remove(item.path);
    }
  }
  if (anySavePoint) {
    const chosen =
      preCapturedShot ||
      captureCandidateScreenshot(currentGp);
    if (chosen) {
      pendingSaveScreenshot = {rgba: chosen.rgba, width: chosen.width, height: chosen.height};
    }
    pushStatus("status", true);
  } else if (fromEvent) {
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
  imageData = null;
  directImageData = null;
  directImageBuffer = null;
  directImagePtr = 0;
  screenshotTracker.reset(w, h);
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
  if (!ptr) return false;
  const byteLen = width * height * 4;
  const view = wasm.HEAPU8.subarray(ptr, ptr + byteLen);

  const dirtyAreaRatio = ((r - l) * (b - t)) / Math.max(1, width * height);
  const gpEpoch = typeof wasm._osi_gameplay_epoch === "function" ? wasm._osi_gameplay_epoch() | 0 : 0;
  const thumbEpoch = typeof wasm._osi_save_thumb_epoch === "function" ? wasm._osi_save_thumb_epoch() | 0 : 0;
  screenshotTracker.onFrame(view, width, height, dirtyAreaRatio, gpEpoch, thumbEpoch, Boolean(saveStore?.hasUserInteraction));

  // Zero-copy ImageData directly backed by Emscripten's non-shared ArrayBuffer (0 bytes copied in JS).
  if (directImageSupported) {
    if (!directImageData || directImageBuffer !== wasm.HEAPU8.buffer || directImagePtr !== ptr) {
      try {
        directImageData = new ImageData(new Uint8ClampedArray(wasm.HEAPU8.buffer, ptr, byteLen), width, height);
        directImageBuffer = wasm.HEAPU8.buffer;
        directImagePtr = ptr;
      } catch {
        directImageSupported = false;
        directImageData = null;
      }
    }
    if (directImageData) {
      ctx.putImageData(directImageData, 0, 0, l, t, r - l, b - t);
      return true;
    }
  }

  // Fallback for environments disallowing ImageData over Wasm memory: copy dirty rows only.
  if (!imageData || imageData.width !== width || imageData.height !== height) {
    imageData = ctx.createImageData(width, height);
  }
  const stride = width * 4;
  if (l === 0 && r === width) {
    const start = t * stride;
    const end = b * stride;
    imageData.data.set(view.subarray(start, end), start);
  } else {
    const rowBytes = (r - l) * 4;
    for (let y = t; y < b; y += 1) {
      const off = y * stride + l * 4;
      imageData.data.set(view.subarray(off, off + rowBytes), off);
    }
  }
  ctx.putImageData(imageData, 0, 0, l, t, r - l, b - t);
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
    inputFocused = false;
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
      inputFocused = true;
      lastUserInputFrame = frames;
      flushMenuPendingSaves();
      saveStore?.markUserInteraction();
      gameplayEpochAtLastInput = typeof wasm._osi_gameplay_epoch === "function" ? wasm._osi_gameplay_epoch() | 0 : 0;
      screenshotTracker.onUserInput(input.button === 2, getLiveRgbaView());
    } else if (inputFocused) {
      lastUserInputFrame = frames;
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
    inputFocused = true;
    lastUserInputFrame = frames;
    flushMenuPendingSaves();
    saveStore?.markUserInteraction();
    gameplayEpochAtLastInput = typeof wasm._osi_gameplay_epoch === "function" ? wasm._osi_gameplay_epoch() | 0 : 0;
    screenshotTracker.onUserInput(false, getLiveRgbaView());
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
      inputFocused = true;
      lastUserInputFrame = frames;
      flushMenuPendingSaves();
      saveStore?.markUserInteraction();
      gameplayEpochAtLastInput = typeof wasm._osi_gameplay_epoch === "function" ? wasm._osi_gameplay_epoch() | 0 : 0;
      screenshotTracker.onUserInput(vk === 0x1b, getLiveRgbaView());
      heldKeys.set(vk, scan);
    } else {
      if (inputFocused) lastUserInputFrame = frames;
      heldKeys.delete(vk);
    }
    const msg = input.altKey ? (input.pressed ? WM_SYSKEYDOWN : WM_SYSKEYUP) : input.pressed ? WM_KEYDOWN : WM_KEYUP;
    wasm._osi_message(msg, vk, makeKeyLParam(scan, input.pressed, input.repeat, input.altKey));
  }
}

function scheduleNextTick() {
  if (!running || paused || ended) return;
  const now = performance.now();
  nextFrameTargetAt += FRAME_INTERVAL_MS;
  if (now - nextFrameTargetAt > FRAME_INTERVAL_MS * 2) {
    nextFrameTargetAt = now;
  }
  const delay = Math.max(0, Math.floor(nextFrameTargetAt - now));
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
    if (sharedReadState) Atomics.store(sharedReadState, 2, frames);
    presentFrame(false);
    tickPendingSaves(rc === 0);
    pushStatus("status", false);
    if (rc === 0) {
      tickPendingSaves(true, false);
      running = false;
      ended = true;
      pushStatus("status", true);
      self.postMessage({type: "exit"});
      return;
    }
  } catch (error) {
    running = false;
    ended = true;
    self.postMessage({type: "failure", error: errorMessage(error)});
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
  sharedReadState = readState;
  const readData = new Uint8Array(msg.readShared, 16);
  dialogState = new Int32Array(msg.dialogShared, 0, 4);
  dialogText = new Uint8Array(msg.dialogShared, 16);
  syncedSaveVersions.clear();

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
      scheduleSaveWrite(name);
    },
  };

  wasm._osi_vfs_reset();

  // Register active overlay roots BEFORE files so WasmVirtualFs isolates inactive .retrom/** paths.
  const overlayRoots = Array.isArray(msg.overlayRoots) ? msg.overlayRoots : [];
  for (const root of overlayRoots) {
    const byteLen = wasm.lengthBytesUTF8(root) + 1;
    const ptr = wasm._malloc(byteLen);
    wasm.stringToUTF8(root, ptr, byteLen);
    const ok = wasm._osi_vfs_add_overlay_root(ptr);
    wasm._free(ptr);
    if (!ok) {
      throw new Error("OPENSHIINA_OVERLAY_ROOTS_INVALID");
    }
  }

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
  if (typeof wasm._osi_save_version === "function") {
    const initSaveCount = wasm._osi_save_count();
    for (let i = 0; i < initSaveCount; i += 1) {
      const rel = wasm.UTF8ToString(wasm._osi_save_path(i));
      if (rel) syncedSaveVersions.set(rel, wasm._osi_save_version(i) >>> 0);
    }
  }

  // Load bundled NotoSansSC OFL fallback font into FreeType WebFonts
  const fontBytes = new Uint8Array(msg.font);
  const fPtr = wasm._malloc(fontBytes.length);
  wasm.HEAPU8.set(fontBytes, fPtr);
  const fontOk = wasm._osi_font_load(fPtr, fontBytes.length);
  wasm._free(fPtr);
  if (!fontOk) {
    throw new Error("OPENSHIINA_FONT_INIT_FAILED");
  }

  // Load optional primary overlay font (overlayFontPath) ahead of built-in NotoSansSC with per-glyph fallback
  if (msg.overlayFont) {
    const ovBytes = new Uint8Array(msg.overlayFont);
    const ovPtr = wasm._malloc(ovBytes.length);
    wasm.HEAPU8.set(ovBytes, ovPtr);
    const ovOk = wasm._osi_font_load_overlay(ovPtr, ovBytes.length);
    wasm._free(ovPtr);
    if (!ovOk) {
      throw new Error("OPENSHIINA_OVERLAY_FONT_INIT_FAILED");
    }
  }

  // Load optional external RTXTTHK1 translation text hook (also sets WebFonts font_priority)
  if (msg.textHook) {
    const hookBytes = new Uint8Array(msg.textHook);
    if (hookBytes.length > 0) {
      const hPtr = wasm._malloc(hookBytes.length);
      wasm.HEAPU8.set(hookBytes, hPtr);
      const hookOk = wasm._osi_text_hook_load(hPtr, hookBytes.length);
      wasm._free(hPtr);
      if (!hookOk) {
        const errPtr = wasm._osi_last_error();
        throw new Error(errPtr ? wasm.UTF8ToString(errPtr) : "OPENSHIINA_TEXT_HOOK_INVALID");
      }
    }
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
  nextFrameTargetAt = lastTickAt;
  const firstRc = wasm._osi_frame(engineClockMs);
  if (firstRc < 0) {
    const errPtr = wasm._osi_last_error();
    throw new Error(errPtr ? wasm.UTF8ToString(errPtr) : "OPENSHIINA_FIRST_FRAME_FAILED");
  }
  frames = 1;
  if (sharedReadState) Atomics.store(sharedReadState, 2, frames);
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
      inputFocused = false;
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
      nextFrameTargetAt = lastTickAt;
      wasm?._osi_message(WM_ACTIVATEAPP, 1, 0);
      if (running && !ended && timerId === null) scheduleNextTick();
      self.postMessage({type: "result", id: msg.id, value: true});
      return;
    }
    if (msg.type === "screenshot") {
      const rgba = captureCurrentRgbaCopy() || screenshotTracker.gameplayAnchorRgba;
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
      tickPendingSaves(true, false);
      const needsShot = saveStore.hasUnexportedSavePoint();
      let shotBlob = null;
      let rgbaTransfer = null;
      if (needsShot) {
        const chosen =
          pendingSaveScreenshot ||
          (screenshotTracker.gameplayAnchorRgba ? {rgba: screenshotTracker.gameplayAnchorRgba, width, height} : null);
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
    const message = errorMessage(error);
    if (typeof msg.id === "number") {
      self.postMessage({type: "result", id: msg.id, error: message});
    } else {
      self.postMessage({type: "failure", error: message});
    }
  }
};
