// OpenShiina SaveStore for Retrom openshiina-save-files-v1 (GPL-3.0-or-later).
// Strictly enforces:
//   - Isolated writable save directory (empty when restore === null; never reads game ZIP saves).
//   - Two namespaces only: "slots/<rel>" (progress) and "global/<rel>" (system/settings).
//   - Zero duplicate <rel> across "slots/" and "global/" simultaneously.
//   - Generic classification of genuine player saves vs startup/settings/read-pointer flushes
//     (zero per-game whitelists or hardcoded game names).

import {toUint8ArrayView} from "./realm.mjs";

export const saveFormat = "openshiina-save-files";
export const maximumEncodedBytes = 128 * 1024 * 1024;
export const maximumDecodedBytes = 64 * 1024 * 1024;
export const maximumFileCount = 10000;
export const systemSyncDelayMs = 30_000;
export const monolithicSubstantialDiffBytes = 512;

const globalOnlyPattern =
  /(?:^|[_-])(?:sys|system|config|cfg|env|setting|settings|global|flag|flags|read|kidoku|log|backlog|trophy|cg|scene|music|album|voice|common|option|options)(?:[_-]|\.)|^(?:sys|system|config|cfg|env|global|common|rio)\./i;

const explicitSlotPattern =
  /(?:^|[_-])(?:qsave|quick|auto)[_-]?\d*\.(?:dat|sav|bin|save|qsv|s\d+)$|(?:^|[_-])(?:save|slot|data)[_-]?\d+\.(?:dat|sav|bin|save|qsv)$|\d{1,4}\.(?:dat|sav|bin|save|qsv)$/i;

export function bytesToBase64(bytes) {
  let binary = "";
  const chunk = 0x8000;
  for (let i = 0; i < bytes.length; i += chunk) {
    binary += String.fromCharCode(...bytes.subarray(i, i + chunk));
  }
  return btoa(binary);
}

export function base64ToBytes(encoded) {
  if (typeof encoded !== "string" || (encoded.length & 3) !== 0) {
    throw new Error("OPENSHIINA_SAVE_INVALID");
  }
  const binary = atob(encoded);
  const out = new Uint8Array(binary.length);
  for (let i = 0; i < binary.length; i += 1) {
    out[i] = binary.charCodeAt(i);
  }
  if (bytesToBase64(out) !== encoded) {
    throw new Error("OPENSHIINA_SAVE_INVALID");
  }
  return out;
}

export function normalizeRelativePath(raw) {
  if (typeof raw !== "string" || !raw || raw.length > 4096) {
    throw new Error("OPENSHIINA_SAVE_PATH_INVALID");
  }
  let cleaned = raw.replace(/\\/g, "/");
  while (cleaned.startsWith("/")) cleaned = cleaned.slice(1);
  if (!cleaned || /[:\x00-\x1f]/.test(cleaned)) {
    throw new Error("OPENSHIINA_SAVE_PATH_INVALID");
  }
  const parts = cleaned.split("/");
  if (parts.some(p => !p || p === "." || p === "..")) {
    throw new Error("OPENSHIINA_SAVE_PATH_INVALID");
  }
  return parts.join("/").toLowerCase();
}

export function splitNamespacedPath(fullPath) {
  if (typeof fullPath !== "string" || !fullPath) {
    throw new Error("OPENSHIINA_SAVE_INVALID");
  }
  const slash = fullPath.indexOf("/");
  if (slash <= 0) {
    throw new Error("OPENSHIINA_SAVE_INVALID");
  }
  const namespace = fullPath.slice(0, slash);
  const relative = normalizeRelativePath(fullPath.slice(slash + 1));
  if (namespace !== "slots" && namespace !== "global") {
    throw new Error("OPENSHIINA_SAVE_INVALID");
  }
  return {namespace, relative};
}

export function bytesEqual(a, b) {
  if (!a || !b || a.length !== b.length) return false;
  const len = a.length;
  let i = 0;
  if ((a.byteOffset & 3) === 0 && (b.byteOffset & 3) === 0) {
    const words = len >>> 2;
    const wa = new Uint32Array(a.buffer, a.byteOffset, words);
    const wb = new Uint32Array(b.buffer, b.byteOffset, words);
    for (let w = 0; w < words; w += 1) {
      if (wa[w] !== wb[w]) return false;
    }
    i = words << 2;
  }
  for (; i < len; i += 1) {
    if (a[i] !== b[i]) return false;
  }
  return true;
}

export function countDiffBytes(prev, next, limit = Infinity) {
  if (!prev) return next.length;
  const minLen = Math.min(prev.length, next.length);
  let diff = Math.abs(prev.length - next.length);
  if (diff >= limit) return diff;
  for (let i = 0; i < minLen; i += 1) {
    if (prev[i] !== next[i]) {
      diff += 1;
      if (diff >= limit) return diff;
    }
  }
  return diff;
}

export function countNonZeroBytes(bytes, limit = 64) {
  let n = 0;
  for (let i = 0; i < bytes.length; i += 1) {
    if (bytes[i] !== 0) {
      n += 1;
      if (n >= limit) return n;
    }
  }
  return n;
}

export function isGlobalOnlyFilename(rel) {
  const leaf = rel.includes("/") ? rel.slice(rel.lastIndexOf("/") + 1) : rel;
  return globalOnlyPattern.test(leaf);
}

export function isExplicitSlotFilename(rel) {
  const leaf = rel.includes("/") ? rel.slice(rel.lastIndexOf("/") + 1) : rel;
  if (globalOnlyPattern.test(leaf)) return false;
  return explicitSlotPattern.test(leaf);
}

export class SaveStore {
  constructor(scope, snapshot = null) {
    this.scope = scope;
    // Map<relativePath, { namespace: "slots" | "global", bytes: Uint8Array, encoded: string | null }>
    // Storing strictly by relativePath structurally guarantees no <rel> can exist in both namespaces.
    this.entries = new Map();
    // Explicit-numbered files observed being written automatically as a side effect of dialogue
    // advancement (rolling auto-resume/backlog buffers) stay in "global/" and never spam savePoints.
    this.rollingAutoFiles = new Set();
    // Structural per-slot vs monolithic detector: once any explicit-numbered slot file is observed
    // (in slots/, rollingAutoFiles, or VFS), unnumbered companion files (e.g. *_save.bin index/sys)
    // stay strictly in "global/" and never spuriously promote to "slots/".
    this.hasExplicitSlotFiles = false;
    this.revision = 0;
    this.acknowledged = 0;
    this.savePoint = 0;
    this.acknowledgedSavePoint = 0;
    this.capturedSavePoint = 0;
    this.lastExportedRevision = 0;
    this.lastExportedSavePoint = 0;
    this.changedAt = 0;
    this.hasUserInteraction = false;

    if (!snapshot) return;
    if (
      typeof snapshot !== "object" ||
      snapshot.format !== saveFormat ||
      snapshot.version !== 1 ||
      snapshot.scope !== scope ||
      !Array.isArray(snapshot.files) ||
      snapshot.files.length === 0 ||
      snapshot.files.length > maximumFileCount
    ) {
      throw new Error("OPENSHIINA_SAVE_INVALID");
    }
    let previousPath = "";
    for (const entry of snapshot.files) {
      if (!entry || typeof entry.path !== "string" || typeof entry.data !== "string") {
        throw new Error("OPENSHIINA_SAVE_INVALID");
      }
      if (entry.path <= previousPath) {
        throw new Error("OPENSHIINA_SAVE_INVALID");
      }
      previousPath = entry.path;
      const {namespace, relative} = splitNamespacedPath(entry.path);
      if (this.entries.has(relative)) {
        throw new Error("OPENSHIINA_SAVE_INVALID");
      }
      const bytes = base64ToBytes(entry.data);
      this.entries.set(relative, {namespace, bytes, encoded: entry.data});
      if (isExplicitSlotFilename(relative)) {
        this.hasExplicitSlotFiles = true;
      }
      if (
        namespace === "global" &&
        (isExplicitSlotFilename(relative) || (!isGlobalOnlyFilename(relative) && bytes.length >= monolithicSubstantialDiffBytes))
      ) {
        this.rollingAutoFiles.add(relative);
      }
    }
    this.checkLimits();
  }

  markUserInteraction() {
    this.hasUserInteraction = true;
  }

  notePresentFiles(rawPaths) {
    if (!rawPaths) return;
    let sawExplicit = false;
    for (const raw of rawPaths) {
      if (!raw) continue;
      try {
        const rel = normalizeRelativePath(raw);
        if (isExplicitSlotFilename(rel)) {
          sawExplicit = true;
          break;
        }
      } catch {
        // ignore invalid paths
      }
    }
    if (sawExplicit && !this.hasExplicitSlotFiles) {
      this.hasExplicitSlotFiles = true;
      this.demoteCompanionFilesToGlobal();
    }
  }

  demoteCompanionFilesToGlobal() {
    for (const [rel, item] of this.entries) {
      if (item.namespace === "slots" && !isExplicitSlotFilename(rel)) {
        item.namespace = "global";
      }
    }
  }

  isLikelyRollingOrGlobal(rawPath) {
    if (!rawPath) return false;
    try {
      const cleaned = String(rawPath).replace(/\\/g, "/");
      const slash = cleaned.lastIndexOf("/");
      const leaf = normalizeRelativePath(slash >= 0 ? cleaned.slice(slash + 1) : cleaned);
      if (this.rollingAutoFiles.has(leaf) || isGlobalOnlyFilename(leaf)) return true;
      if (this.hasExplicitSlotFiles && !isExplicitSlotFilename(leaf)) return true;
      return false;
    } catch {
      return false;
    }
  }

  checkLimits() {
    let decoded = 0;
    for (const item of this.entries.values()) {
      decoded += item.bytes.length;
    }
    if (this.entries.size > maximumFileCount || decoded > maximumDecodedBytes) {
      throw new Error("OPENSHIINA_SAVE_LIMIT");
    }
  }

  restoreFiles() {
    const out = [];
    for (const [relative, item] of this.entries) {
      out.push({path: relative, bytes: item.bytes, namespace: item.namespace});
    }
    return out;
  }

  /**
   * Records a write to a save file under the isolated save directory.
   * Returns { changed: boolean, isSavePoint: boolean, namespace: "slots" | "global" }.
   */
  write(rawPath, bytes, options = {}) {
    const relative = normalizeRelativePath(rawPath);
    const now = options.now ?? Date.now();
    const userInteracted = options.userInteracted ?? this.hasUserInteraction;
    const dialogueAdvancedSinceInput = Boolean(options.dialogueAdvancedSinceInput);
    const inGameplay = options.gameplayEpoch === undefined ? true : Number(options.gameplayEpoch) > 0;
    const view = toUint8ArrayView(bytes);
    const src = view || new Uint8Array(bytes);
    const explicitSlot = isExplicitSlotFilename(relative);
    if (explicitSlot && !this.hasExplicitSlotFiles) {
      this.hasExplicitSlotFiles = true;
      this.demoteCompanionFilesToGlobal();
    }

    const existing = this.entries.get(relative);
    if (existing && bytesEqual(existing.bytes, src)) {
      return {changed: false, isSavePoint: false, namespace: existing.namespace};
    }

    const copy = src.slice();
    let namespace = existing?.namespace || "global";
    let isSavePoint = false;

    if (copy.length > 0) {
      if (dialogueAdvancedSinceInput) {
        // Automatic write triggered as a side effect of dialogue advancing (rolling auto-continue,
        // backlog, or compressed system/read-flag container): never create a savePoint; track in
        // rollingAutoFiles and keep in global/ so later flushes never spam spurious uploads.
        if (
          this.rollingAutoFiles.has(relative) ||
          explicitSlot ||
          countDiffBytes(existing?.bytes || null, copy, monolithicSubstantialDiffBytes) >= monolithicSubstantialDiffBytes
        ) {
          this.rollingAutoFiles.add(relative);
          namespace = "global";
        }
      } else if (this.rollingAutoFiles.has(relative)) {
        // Previously identified rolling auto/continue buffer: keep coalesced in global/.
        namespace = "global";
      } else if (!inGameplay) {
        // Title screen / pre-gameplay initialization or title OPTION menu: never create progress savePoints.
        namespace = existing?.namespace === "slots" && explicitSlot ? "slots" : "global";
      } else if (explicitSlot) {
        namespace = "slots";
        isSavePoint = userInteracted || Boolean(existing);
      } else if (this.hasExplicitSlotFiles) {
        // Structural per-slot game: unnumbered companion/index files (e.g. *_save.bin) stay in global/.
        namespace = "global";
      } else if (!isGlobalOnlyFilename(relative)) {
        // Monolithic or unnamed save container (e.g. *_save.bin / savedata.dat):
        // - Startup empty/zero-filled initialization stays in "global" (no false progress).
        // - Post-interaction non-blank creation OR substantial payload write (>= 512 bytes changed
        //   with real non-zero payload) upgrades to "slots" and marks a genuine player savePoint.
        // - Small post-interaction flushes (< 512 bytes: read pointers / volume / settings)
        //   preserve existing namespace without bumping savePoint!
        const hasRealPayload = countNonZeroBytes(copy, 32) >= 32;
        if (
          userInteracted &&
          hasRealPayload &&
          (!existing || countDiffBytes(existing.bytes, copy, monolithicSubstantialDiffBytes) >= monolithicSubstantialDiffBytes)
        ) {
          namespace = "slots";
          isSavePoint = true;
        }
      }
    }

    const prevEntry = existing;
    this.entries.set(relative, {namespace, bytes: copy, encoded: null});
    try {
      this.checkLimits();
    } catch (error) {
      if (prevEntry) this.entries.set(relative, prevEntry);
      else this.entries.delete(relative);
      throw error;
    }

    this.revision += 1;
    if (!this.changedAt) {
      this.changedAt = now;
    }
    if (isSavePoint) {
      this.savePoint += 1;
    }
    return {changed: true, isSavePoint, namespace};
  }

  remove(rawPath, options = {}) {
    const relative = normalizeRelativePath(rawPath);
    const now = options.now ?? Date.now();
    if (!this.entries.delete(relative)) return false;
    this.revision += 1;
    if (!this.changedAt) {
      this.changedAt = now;
    }
    return true;
  }

  hasProgress() {
    for (const item of this.entries.values()) {
      if (item.namespace === "slots" && item.bytes.length > 0) {
        return true;
      }
    }
    return false;
  }

  status(now = Date.now(), immediate = false) {
    const progress = this.hasProgress();
    const dirty = this.revision !== this.acknowledged;
    const hasNewSavePoint = this.savePoint !== this.acknowledgedSavePoint;
    const systemReady = this.changedAt > 0 && now - this.changedAt >= systemSyncDelayMs;
    return {
      progress,
      revision: String(this.revision),
      changed: progress && dirty && (immediate || hasNewSavePoint || systemReady),
    };
  }

  acknowledge(revision) {
    const rev = Number.parseInt(String(revision ?? "0"), 10);
    if (Number.isFinite(rev) && rev > this.acknowledged) {
      this.acknowledged = Math.min(rev, this.revision);
    }
    if (String(revision) === String(this.lastExportedRevision) && this.lastExportedSavePoint > this.acknowledgedSavePoint) {
      this.acknowledgedSavePoint = this.lastExportedSavePoint;
    }
    if (this.acknowledged >= this.revision) {
      this.acknowledgedSavePoint = this.savePoint;
      this.changedAt = 0;
    }
  }

  hasUnexportedSavePoint() {
    return this.savePoint !== this.capturedSavePoint;
  }

  export(screenshotBlob = null) {
    if (!this.hasProgress()) {
      throw new Error("OPENSHIINA_NO_SAVE");
    }
    const files = [];
    for (const [relative, item] of this.entries) {
      if (item.encoded === null) {
        item.encoded = bytesToBase64(item.bytes);
      }
      files.push({
        path: `${item.namespace}/${relative}`,
        data: item.encoded,
      });
    }
    files.sort((a, b) => (a.path < b.path ? -1 : a.path > b.path ? 1 : 0));

    const snapshot = {
      format: saveFormat,
      version: 1,
      scope: this.scope,
      files,
    };
    const encodedSize = JSON.stringify(snapshot).length;
    if (encodedSize > maximumEncodedBytes) {
      throw new Error("OPENSHIINA_SAVE_LIMIT");
    }

    const isNewSavePoint = this.savePoint !== this.capturedSavePoint;
    this.capturedSavePoint = this.savePoint;
    this.lastExportedRevision = this.revision;
    this.lastExportedSavePoint = this.savePoint;

    if (!isNewSavePoint) {
      return {
        snapshot,
        revision: String(this.revision),
        screenshot: "UNCHANGED",
      };
    }
    return {
      snapshot,
      revision: String(this.revision),
      ...(screenshotBlob ? {screenshot: screenshotBlob} : {}),
    };
  }
}
