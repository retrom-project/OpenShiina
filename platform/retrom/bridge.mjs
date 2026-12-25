// Retrom OpenShiina host bridge implementing openshiina-host-v1 (GPL-3.0-or-later).
// All game bytes arrive through Retrom's bounded range reader (readFile, <= 256 KiB per request,
// aligned 1:1 with retrom-runtime's 256 KiB archiveFetchPolicy window, pipelined up to 4-way
// concurrently across multi-block contiguous reads inside a bounded 4 MiB sync mailbox).
import {attachInput} from "./input.mjs";
import {openAudio} from "./audio.mjs";
import {showEditBox, showMessageBox} from "./dialogs.mjs";
import {SaveStatusSync, isBlobLike, toErrorObject, toUint8ArrayView} from "./realm.mjs";

export const abi = "openshiina-host-v1";

const HTTP_BLOCK_LIMIT = 262144; // 256 KiB aligned with retrom-runtime archiveFetchPolicy
const READ_MAILBOX_LIMIT = 16 * HTTP_BLOCK_LIMIT; // 4 MiB bounded sync read mailbox
const MAX_PARALLEL_READ_BLOCKS = 4; // matches retrom-runtime BlockScheduler active limit
const MAX_OVERLAY_FONT_BYTES = 64 * 1024 * 1024;
const MAX_TEXT_HOOK_BYTES = 64 * 1024 * 1024;
const DIALOG_TEXT_BYTES = 16384;

function normalizeTextHook(raw) {
  if (raw == null) return null;
  if (raw instanceof ArrayBuffer || Object.prototype.toString.call(raw) === "[object ArrayBuffer]") {
    if (raw.byteLength === 0) return null;
    if (raw.byteLength > MAX_TEXT_HOOK_BYTES) throw new Error("OPENSHIINA_TEXT_HOOK_INVALID");
    return new Uint8Array(raw).slice().buffer;
  }
  if (ArrayBuffer.isView(raw)) {
    if (raw.byteLength === 0) return null;
    if (raw.byteLength > MAX_TEXT_HOOK_BYTES) throw new Error("OPENSHIINA_TEXT_HOOK_INVALID");
    return new Uint8Array(raw.buffer, raw.byteOffset, raw.byteLength).slice().buffer;
  }
  throw new Error("OPENSHIINA_TEXT_HOOK_INVALID");
}

function normalizeSafeRelativePath(value, code) {
  if (typeof value !== "string") throw new Error(code);
  const normalized = value.trim().replaceAll("\\", "/");
  if (
    !normalized ||
    normalized.startsWith("/") ||
    normalized.endsWith("/") ||
    normalized.includes("\0") ||
    normalized.includes(":")
  ) {
    throw new Error(code);
  }
  for (const part of normalized.split("/")) {
    if (!part || part === "." || part === "..") throw new Error(code);
  }
  return normalized;
}

function normalizeOverlayRoots(raw) {
  if (raw == null) return [];
  if (!Array.isArray(raw)) throw new Error("OPENSHIINA_OVERLAY_ROOTS_INVALID");
  const out = [];
  const seen = new Set();
  for (const entry of raw) {
    const normalized = normalizeSafeRelativePath(entry, "OPENSHIINA_OVERLAY_ROOTS_INVALID");
    const lower = normalized.toLowerCase();
    if (!seen.has(lower)) {
      seen.add(lower);
      out.push(normalized);
    }
  }
  return out;
}

function isRuntimeMetadataPath(filePath) {
  if (typeof filePath !== "string") return false;
  const lower = filePath.replaceAll("\\", "/").toLowerCase();
  const first = lower.split("/").find(part => part && part !== ".");
  return first === ".retrom";
}

function isWithinOverlayRoot(filePath, overlayPrefixes) {
  if (typeof filePath !== "string" || overlayPrefixes.length === 0) return false;
  const lower = filePath.replaceAll("\\", "/").toLowerCase();
  for (const prefix of overlayPrefixes) {
    if (lower.startsWith(prefix)) return true;
  }
  return false;
}

function filterVisibleFiles(files, overlayRoots) {
  if (!Array.isArray(files)) return [];
  const overlayPrefixes = overlayRoots.map(root => `${root.toLowerCase()}/`);
  return files.filter(file => {
    if (!file || typeof file.path !== "string") return false;
    if (isRuntimeMetadataPath(file.path) && !isWithinOverlayRoot(file.path, overlayPrefixes)) {
      return false;
    }
    return true;
  });
}

async function readBoundedSpan(readFile, filePath, offset, length, dst, isAborted, mismatchCode) {
  const startBlock = Math.floor(offset / HTTP_BLOCK_LIMIT);
  const endBlock = Math.floor((offset + length - 1) / HTTP_BLOCK_LIMIT);
  if (length <= HTTP_BLOCK_LIMIT && startBlock === endBlock) {
    const res = readFile(filePath, offset, length);
    const bytes = res && typeof res.then === "function" ? await res : res;
    if (isAborted()) return false;
    const view = toUint8ArrayView(bytes);
    if (!view || view.byteLength !== length) {
      throw new Error(mismatchCode);
    }
    dst.set(view, 0);
    return true;
  }

  // Split contiguous multi-block spans along 256 KiB block boundaries and fetch up to
  // 4 bounded <= 256 KiB blocks concurrently to saturate retrom-runtime's BlockScheduler.
  const slices = [];
  const endOffset = offset + length;
  for (let cur = offset; cur < endOffset; ) {
    const nextBoundary = (Math.floor(cur / HTTP_BLOCK_LIMIT) + 1) * HTTP_BLOCK_LIMIT;
    const sliceLen = Math.min(endOffset - cur, nextBoundary - cur, HTTP_BLOCK_LIMIT);
    slices.push({offset: cur, length: sliceLen, dstOffset: cur - offset});
    cur += sliceLen;
  }
  let nextSlice = 0;
  const workerCount = Math.min(MAX_PARALLEL_READ_BLOCKS, slices.length);
  const workers = Array.from({length: workerCount}, async () => {
    while (!isAborted()) {
      const idx = nextSlice++;
      if (idx >= slices.length) return;
      const slice = slices[idx];
      const res = readFile(filePath, slice.offset, slice.length);
      const bytes = res && typeof res.then === "function" ? await res : res;
      if (isAborted()) return;
      const view = toUint8ArrayView(bytes);
      if (!view || view.byteLength !== slice.length) {
        throw new Error(mismatchCode);
      }
      dst.set(view, slice.dstOffset);
    }
  });
  await Promise.all(workers);
  return !isAborted();
}

async function readOverlayFont(visibleFiles, readFile, overlayRoots, overlayFontPath, isAborted) {
  if (overlayFontPath == null || overlayFontPath === "") return null;
  const normalized = normalizeSafeRelativePath(overlayFontPath, "OPENSHIINA_OVERLAY_FONT_INVALID");
  const overlayPrefixes = overlayRoots.map(root => `${root.toLowerCase()}/`);
  if (isRuntimeMetadataPath(normalized) && !isWithinOverlayRoot(normalized, overlayPrefixes)) {
    throw new Error("OPENSHIINA_OVERLAY_FONT_INVALID");
  }
  const lower = normalized.toLowerCase();
  const file = visibleFiles.find(entry => entry && entry.path.replaceAll("\\", "/").toLowerCase() === lower);
  if (!file || !Number.isSafeInteger(file.sizeBytes) || file.sizeBytes <= 0) {
    throw new Error("OPENSHIINA_OVERLAY_FONT_NOT_FOUND");
  }
  if (file.sizeBytes > MAX_OVERLAY_FONT_BYTES) {
    throw new Error("OPENSHIINA_OVERLAY_FONT_TOO_LARGE");
  }
  const out = new Uint8Array(file.sizeBytes);
  const ok = await readBoundedSpan(
    readFile,
    file.path,
    0,
    file.sizeBytes,
    out,
    isAborted,
    "OPENSHIINA_OVERLAY_FONT_READ_FAILED",
  );
  if (!ok) return null;
  return out.buffer;
}

async function rgbaToPngBlob(canvas, rgbaBuffer, width, height) {
  const imageData = new ImageData(new Uint8ClampedArray(rgbaBuffer), width, height);
  if (typeof OffscreenCanvas === "function") {
    const off = new OffscreenCanvas(width, height);
    const ctx = off.getContext("2d", {alpha: false});
    if (ctx) {
      ctx.putImageData(imageData, 0, 0);
      const blob = await off.convertToBlob({type: "image/png"});
      if (blob?.size) return blob;
    }
  }
  const doc = canvas.ownerDocument || document;
  const scratch = doc.createElement("canvas");
  scratch.width = width;
  scratch.height = height;
  const ctx = scratch.getContext("2d", {alpha: false});
  if (!ctx) throw new Error("OPENSHIINA_SCREENSHOT_UNAVAILABLE");
  ctx.putImageData(imageData, 0, 0);
  return await new Promise((resolve, reject) =>
    scratch.toBlob(
      blob => (blob?.size ? resolve(blob) : reject(new Error("OPENSHIINA_SCREENSHOT_UNAVAILABLE"))),
      "image/png",
    ),
  );
}

export async function create(options) {
  const {canvas, files, readFile, onFailure, onExit} = options;
  if (!globalThis.crossOriginIsolated || typeof SharedArrayBuffer !== "function") {
    throw new Error("OPENSHIINA_ISOLATION_REQUIRED");
  }
  const overlayRoots = normalizeOverlayRoots(options.overlayRoots);
  const visibleFiles = filterVisibleFiles(files, overlayRoots);
  const overlayFontPath = options.overlayFontPath ?? null;
  const textHook = normalizeTextHook(options.textHook);

  // Bounded 4 MiB sync read mailbox: [state, length, completedEngineFrames, 0] + 4 MiB payload
  const readShared = new SharedArrayBuffer(16 + READ_MAILBOX_LIMIT);
  const readState = new Int32Array(readShared, 0, 4);
  const readData = new Uint8Array(readShared, 16);

  // Sync dialog mailbox: [state, resultCode, textByteLen, 0] + 16 KiB UTF-8 text
  const dialogShared = new SharedArrayBuffer(16 + DIALOG_TEXT_BYTES);
  const dialogState = new Int32Array(dialogShared, 0, 4);
  const dialogText = new Uint8Array(dialogShared, 16);

  const closeController = new AbortController();
  const encoder = new TextEncoder();

  let worker;
  let audio;
  let disposeInput;
  let closing;
  let stopped = false;
  let readyState = false;
  let nextId = 0;
  let frames = 0;
  const statusSync = new SaveStatusSync();
  const pending = new Map();

  const command = (type, values = {}) =>
    new Promise((resolve, reject) => {
      if (stopped) {
        reject(new Error("OPENSHIINA_STOPPED"));
        return;
      }
      const id = ++nextId;
      pending.set(id, {resolve, reject});
      worker.postMessage({type, id, ...values});
    });

  const notify = (type, values = {}) => {
    if (!stopped && (type !== "input" || readyState)) {
      worker.postMessage({type, ...values});
    }
  };

  const close = () =>
    (closing ??= (async () => {
      stopped = true;
      closeController.abort();
      disposeInput?.();
      Atomics.store(readState, 0, -2);
      Atomics.notify(readState, 0);
      Atomics.store(dialogState, 0, -2);
      Atomics.notify(dialogState, 0);
      worker?.terminate();
      for (const {reject} of pending.values()) reject(new Error("OPENSHIINA_STOPPED"));
      pending.clear();
      await audio?.close();
    })());

  const failure = error => {
    if (!stopped) {
      const normalized = toErrorObject(error);
      if (!readyState && pending.has(0)) {
        const startCall = pending.get(0);
        pending.delete(0);
        startCall.reject(normalized);
      }
      onFailure?.(normalized);
      void close().catch(() => {});
    }
  };

  try {
    worker = new Worker(options.workerURL, {type: "module", name: "Retrom OpenShiina"});
    worker.onerror = event => failure(new Error(event.message || "OPENSHIINA_WORKER_ERROR"));

    const ready = new Promise((resolve, reject) => {
      pending.set(0, {resolve, reject});
      worker.onmessage = async event => {
        const message = event.data;
        if (stopped) return;

        if (message.type === "size") {
          canvas.style.aspectRatio = `${message.width} / ${message.height}`;
          disposeInput?.setSize(message.width, message.height);
        } else if (message.type === "pointerVisible") {
          canvas.style.cursor = message.shown ? "" : "none";
        } else if (message.type === "read") {
          try {
            const file = visibleFiles[message.file];
            if (
              !file ||
              !Number.isSafeInteger(message.offset) ||
              message.offset < 0 ||
              !Number.isSafeInteger(message.length) ||
              message.length < 1 ||
              message.length > READ_MAILBOX_LIMIT ||
              message.offset + message.length > file.sizeBytes
            ) {
              throw new Error("OPENSHIINA_READ_INVALID");
            }
            const completed = await readBoundedSpan(
              readFile,
              file.path,
              message.offset,
              message.length,
              readData,
              () => stopped || Atomics.load(readState, 0) !== 1,
              "OPENSHIINA_READ_LENGTH_MISMATCH",
            );
            if (!completed) return;
            Atomics.store(readState, 1, message.length);
            Atomics.store(readState, 0, 2);
            Atomics.notify(readState, 0);
          } catch (error) {
            Atomics.store(readState, 0, -1);
            Atomics.notify(readState, 0);
            failure(error);
          }
        } else if (message.type === "messageBox") {
          try {
            const code = await showMessageBox(
              canvas,
              {text: message.text, caption: message.caption, flags: message.flags},
              closeController.signal,
            );
            if (stopped || Atomics.load(dialogState, 0) !== 1) return;
            Atomics.store(dialogState, 1, code | 0);
            Atomics.store(dialogState, 2, 0);
            Atomics.store(dialogState, 0, 2);
            Atomics.notify(dialogState, 0);
          } catch {
            Atomics.store(dialogState, 1, 2);
            Atomics.store(dialogState, 0, 2);
            Atomics.notify(dialogState, 0);
          }
        } else if (message.type === "editBox") {
          try {
            const text = await showEditBox(canvas, message, closeController.signal);
            if (stopped || Atomics.load(dialogState, 0) !== 1) return;
            if (typeof text === "string") {
              const encoded = encoder.encode(text);
              const n = Math.min(encoded.length, DIALOG_TEXT_BYTES);
              dialogText.set(encoded.subarray(0, n), 0);
              Atomics.store(dialogState, 1, 1);
              Atomics.store(dialogState, 2, n);
            } else {
              Atomics.store(dialogState, 1, 0);
              Atomics.store(dialogState, 2, 0);
            }
            Atomics.store(dialogState, 0, 2);
            Atomics.notify(dialogState, 0);
          } catch {
            Atomics.store(dialogState, 1, 0);
            Atomics.store(dialogState, 2, 0);
            Atomics.store(dialogState, 0, 2);
            Atomics.notify(dialogState, 0);
          }
        } else if (message.type === "started" || message.type === "status") {
          frames = message.frames;
          statusSync.applyWorkerStatus(message);
          if (message.type === "started") {
            pending.get(0)?.resolve();
            pending.delete(0);
          }
        } else if (message.type === "result") {
          const call = pending.get(message.id);
          pending.delete(message.id);
          if (message.error) call?.reject(new Error(message.error));
          else call?.resolve(message.value);
        } else if (message.type === "failure") {
          failure(new Error(message.error));
        } else if (message.type === "exit") {
          onExit?.();
        }
      };
    });
    void ready.catch(() => {});

    const [font, overlayFont] = await Promise.all([
      (async () => {
        const fontResponse = await fetch(options.fontURL);
        if (!fontResponse.ok) throw new Error("OPENSHIINA_FONT_LOAD_FAILED");
        return await fontResponse.arrayBuffer();
      })(),
      readOverlayFont(visibleFiles, readFile, overlayRoots, overlayFontPath, () => stopped),
    ]);

    audio = await openAudio(options.audioWorkletURL);
    disposeInput = attachInput(
      canvas,
      input => notify("input", {input}),
      () => audio.resume().catch(() => {}),
    );

    const offscreen = canvas.transferControlToOffscreen();
    const transfer = [offscreen, font, audio.port];
    if (overlayFont) transfer.push(overlayFont);
    if (textHook) transfer.push(textHook);
    worker.postMessage(
      {
        type: "start",
        files: visibleFiles,
        overlayRoots,
        overlayFont,
        textHook,
        canvas: offscreen,
        readShared,
        dialogShared,
        wasmURL: options.wasmURL,
        identity: options.identity,
        restore: options.restore ?? null,
        textEncoding: options.textEncoding || "auto",
        font,
        sampleRate: audio.sampleRate,
        audioPort: audio.port,
      },
      transfer,
    );

    await ready;
    readyState = true;

    return {
      frames: () => Math.max(frames, Atomics.load(readState, 2) >>> 0),
      status: () => statusSync.status,
      acknowledge: revision => {
        const rev = statusSync.acknowledge(revision);
        notify("acknowledge", {revision: rev});
      },
      export: async () => {
        const result = await command("export");
        if (result && result.rgbaScreenshot) {
          const {buffer, width, height} = result.rgbaScreenshot;
          const blob = await rgbaToPngBlob(canvas, buffer, width, height);
          return {
            snapshot: result.snapshot,
            revision: result.revision,
            screenshot: blob,
          };
        }
        return result;
      },
      screenshot: async () => {
        const result = await command("screenshot");
        if (isBlobLike(result)) return result;
        if (result && result.kind === "rgba") {
          return await rgbaToPngBlob(canvas, result.buffer, result.width, result.height);
        }
        throw new Error("OPENSHIINA_SCREENSHOT_UNAVAILABLE");
      },
      pause: async () => {
        disposeInput?.release();
        await command("pause");
        await audio.pause();
      },
      resume: async () => {
        await command("resume");
        await audio.resume();
      },
      volume: value => audio.volume(value),
      close,
    };
  } catch (error) {
    await close();
    throw error;
  }
}

globalThis.retromOpenShiina = Object.freeze({abi, create});
