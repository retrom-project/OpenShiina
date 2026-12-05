// Cross-realm-safe binary/error/Blob guards for SAME_ORIGIN_BLANK iframe hosting (GPL-3.0-or-later).

/**
 * Returns a local-realm Uint8Array view over any ArrayBufferView (including cross-realm
 * Uint8Array / TypedArray / DataView returned by a host-window Content reader), or null.
 */
export function toUint8ArrayView(value) {
  if (!ArrayBuffer.isView(value)) {
    return null;
  }
  return new Uint8Array(value.buffer, value.byteOffset, value.byteLength);
}

/**
 * Preserves local and cross-realm Error/ContentIOError objects intact (including `.code` etc.).
 */
export function toErrorObject(error) {
  if (error instanceof Error || (error && typeof error === "object" && typeof error.message === "string")) {
    return error;
  }
  return new Error(String(error));
}

export function errorMessage(error) {
  if (error && typeof error === "object" && typeof error.message === "string") {
    return error.message;
  }
  return String(error);
}

export function isBlobLike(value) {
  return Boolean(
    value &&
      typeof value === "object" &&
      typeof value.arrayBuffer === "function" &&
      typeof value.size === "number",
  );
}

/**
 * Synchronizes host-side checkpoint status with monotonic acknowledgedRevision so synchronous
 * acknowledge(revision) immediately clears `changed` and suppresses stale in-flight worker status
 * packets from triggering duplicate save uploads.
 */
export class SaveStatusSync {
  constructor() {
    this.status = {progress: false, revision: "0", changed: false};
    this.acknowledgedRevision = 0;
  }

  applyWorkerStatus(next) {
    const revStr = String(next?.revision ?? "0");
    const revNum = Number.parseInt(revStr, 10);
    const changed = Boolean(next?.changed) && (!Number.isFinite(revNum) || revNum > this.acknowledgedRevision);
    this.status = {
      progress: Boolean(next?.progress),
      revision: revStr,
      changed,
    };
    return this.status;
  }

  acknowledge(revision) {
    const revStr = String(revision ?? "0");
    const revNum = Number.parseInt(revStr, 10);
    if (Number.isFinite(revNum) && revNum > this.acknowledgedRevision) {
      this.acknowledgedRevision = revNum;
    }
    const curNum = Number.parseInt(String(this.status.revision ?? "0"), 10);
    if (Number.isFinite(curNum) && curNum <= this.acknowledgedRevision && this.status.changed) {
      this.status = {...this.status, changed: false};
    }
    return revStr;
  }
}
