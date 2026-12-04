// Generic gameplay screenshot tracker for OpenShiina save points (GPL-3.0-or-later).
// Zero per-game rules: combines engine-level full-res thumbnail capture, live dialogue epoch
// (0083/00A0/00A1), and cumulative-anchor pre-menu state tracking (handles instant AND multi-frame
// fade-in Save Menus as well as Save Menu UI status text).
//
// Performance design: per-frame change detection uses compact ~1.5 KiB sampled RGB fingerprints
// (reused in-place with zero allocations), avoiding multi-megabyte 1080p frame copies on every tick.
// Full-resolution RGBA buffers are copied lazily only on dialogue advance, pre-click anchor lock,
// menu entry, or save capture.

export function isFrameVisuallyNonBlank(rgba) {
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

export function sampleFrameFingerprint(rgba, target = null) {
  if (!rgba || rgba.length === 0) return new Uint8Array(0);
  const step = Math.max(4, Math.floor(rgba.length / 2048) * 4);
  const samples = Math.ceil(rgba.length / step);
  const byteLen = samples * 3;
  const out = target && target.length === byteLen ? target : new Uint8Array(byteLen);
  for (let i = 0, o = 0; i < rgba.length; i += step, o += 3) {
    out[o] = rgba[i];
    out[o + 1] = rgba[i + 1];
    out[o + 2] = rgba[i + 2];
  }
  return out;
}

export function fingerprintChangeFraction(prevFp, nextFp) {
  if (!prevFp || !nextFp || prevFp.length !== nextFp.length || prevFp.length === 0) return 1;
  let changed = 0;
  const samples = (prevFp.length / 3) | 0;
  for (let i = 0; i < prevFp.length; i += 3) {
    const dr = Math.abs(prevFp[i] - nextFp[i]);
    const dg = Math.abs(prevFp[i + 1] - nextFp[i + 1]);
    const db = Math.abs(prevFp[i + 2] - nextFp[i + 2]);
    if (dr + dg + db > 36) changed += 1;
  }
  return samples > 0 ? changed / samples : 0;
}

export function frameChangeFraction(prev, next) {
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

function copyInto(target, src) {
  if (!target || target.length !== src.length) {
    return src.slice();
  }
  target.set(src);
  return target;
}

export class ScreenshotTracker {
  constructor() {
    this.width = 0;
    this.height = 0;
    this.messagesSeen = 0;
    this.inMenu = false;
    this.preMenuRgba = null;
    this.preMenuFp = null;
    this.menuFp = null;
    this.gameplayAnchorRgba = null;
    this.gameplayAnchorFp = null;
    this.lastRenderedFp = null;
    this.scratchFp = null;
    this.dirtySinceAnchor = false;
    this.settleFrames = 0;
    this.pendingMenuFrames = 0;
    this.pendingGameplayExitFrames = 0;
    this.invalidatedThumbEpoch = 0;
  }

  reset(width = 0, height = 0) {
    this.width = width;
    this.height = height;
    this.inMenu = false;
    this.preMenuRgba = null;
    this.preMenuFp = null;
    this.menuFp = null;
    this.gameplayAnchorRgba = null;
    this.gameplayAnchorFp = null;
    this.lastRenderedFp = null;
    this.scratchFp = null;
    this.dirtySinceAnchor = false;
    this.settleFrames = 0;
    this.pendingMenuFrames = 0;
    this.pendingGameplayExitFrames = 0;
  }

  /**
   * Called on user pointer/key press.
   * - In live gameplay, freezes the current gameplay frame as the anchor so a subsequent
   *   multi-frame Save Menu fade-in is measured against the crisp pre-fade gameplay scene.
   * - Arms menu-trigger detection on right-click / Escape when not already in a menu.
   * - Inside a menu, never overwrites preMenuRgba.
   */
  onUserInput(isMenuTrigger = false, liveRgba = null) {
    if (this.inMenu) {
      // Clicking inside a menu (e.g. switching OPTION -> SAVE&LOAD tab) must never combine
      // an earlier sample-text 0083 with the tab switch to falsely exit inMenu!
      this.pendingGameplayExitFrames = 0;
      return;
    }
    if (this.messagesSeen > 0) {
      if (
        liveRgba &&
        liveRgba.length === this.width * this.height * 4 &&
        (this.settleFrames > 0 || this.dirtySinceAnchor || !this.gameplayAnchorRgba) &&
        isFrameVisuallyNonBlank(liveRgba)
      ) {
        const curFp = sampleFrameFingerprint(liveRgba, this.scratchFp);
        this.scratchFp = curFp;
        if (!this.gameplayAnchorFp || fingerprintChangeFraction(this.gameplayAnchorFp, curFp) >= 0.005) {
          this.gameplayAnchorRgba = copyInto(this.gameplayAnchorRgba, liveRgba);
          this.gameplayAnchorFp = copyInto(this.gameplayAnchorFp, curFp);
        }
        this.dirtySinceAnchor = false;
      }
      if (this.settleFrames > 0) {
        this.settleFrames = 0;
      }
      if (isMenuTrigger) {
        this.pendingMenuFrames = 20;
      }
    }
  }

  onMenuTrigger(liveRgba = null) {
    this.onUserInput(true, liveRgba);
  }

  /**
   * Processes a presented RGBA frame together with the engine's live dialogue epoch
   * (0083/00A0/00A1) and save-thumbnail epoch.
   */
  onFrame(rgba, width, height, dirtyAreaRatio, gameplayEpoch, saveThumbEpoch, hasUserInteraction) {
    if (width <= 0 || height <= 0 || !rgba) return;
    if (width !== this.width || height !== this.height) {
      this.reset(width, height);
    }

    const gpEpoch = gameplayEpoch | 0;
    const thumbEpoch = saveThumbEpoch | 0;
    const gameplayAdvanced = gpEpoch > this.messagesSeen;

    if (!isFrameVisuallyNonBlank(rgba)) {
      if (this.pendingMenuFrames > 0) this.pendingMenuFrames -= 1;
      if (this.settleFrames > 0) this.settleFrames -= 1;
      return;
    }

    const curFp = sampleFrameFingerprint(rgba, this.scratchFp);
    this.scratchFp = curFp;

    if (this.inMenu) {
      if (gameplayAdvanced) {
        this.messagesSeen = gpEpoch;
        this.pendingGameplayExitFrames = 20;
      }
      const returnedToGameplay = Boolean(this.preMenuFp && fingerprintChangeFraction(this.preMenuFp, curFp) < 0.18);
      // Only treat a gameplayEpoch increment as exiting the menu if the screen visually leaves
      // the menu within a short window (e.g. Load Slot jumps/fades to another scene); UI sample
      // text or status text drawn via 0083 while the menu stays on screen expires cleanly and
      // never wipes preMenuRgba or engineThumb on a later sub-tab switch (e.g. OPTION -> SAVE&LOAD).
      const leftMenuViaGameplay =
        this.pendingGameplayExitFrames > 0 && (!this.menuFp || fingerprintChangeFraction(this.menuFp, curFp) >= 0.25);

      if (returnedToGameplay || leftMenuViaGameplay) {
        this.inMenu = false;
        this.preMenuRgba = null;
        this.preMenuFp = null;
        this.menuFp = null;
        this.pendingMenuFrames = 0;
        this.pendingGameplayExitFrames = 0;
        this.messagesSeen = Math.max(this.messagesSeen, gpEpoch);
        this.invalidatedThumbEpoch = Math.max(this.invalidatedThumbEpoch, thumbEpoch);
        this.settleFrames = leftMenuViaGameplay ? 30 : 0;
        this.gameplayAnchorRgba = copyInto(this.gameplayAnchorRgba, rgba);
        this.gameplayAnchorFp = copyInto(this.gameplayAnchorFp, curFp);
        this.lastRenderedFp = copyInto(this.lastRenderedFp, curFp);
        this.dirtySinceAnchor = false;
        return;
      }

      if (this.pendingGameplayExitFrames > 0) {
        this.pendingGameplayExitFrames -= 1;
      }
      // Track the settled menu fingerprint (including sub-tab switches), unless awaiting a load-exit fade.
      if (this.pendingGameplayExitFrames === 0 && (!this.menuFp || dirtyAreaRatio >= 0.45)) {
        this.menuFp = copyInto(this.menuFp, curFp);
      }
      this.lastRenderedFp = copyInto(this.lastRenderedFp, curFp);
      return;
    }

    // Currently NOT in menu (live gameplay or pre-gameplay title/load screens where messagesSeen === 0).
    if (gameplayAdvanced) {
      this.messagesSeen = gpEpoch;
      this.pendingMenuFrames = 0;
      this.settleFrames = 30;
      this.invalidatedThumbEpoch = Math.max(this.invalidatedThumbEpoch, thumbEpoch);
      this.gameplayAnchorRgba = copyInto(this.gameplayAnchorRgba, rgba);
      this.gameplayAnchorFp = copyInto(this.gameplayAnchorFp, curFp);
      this.lastRenderedFp = copyInto(this.lastRenderedFp, curFp);
      this.dirtySinceAnchor = false;
      return;
    }

    if (this.messagesSeen > 0 && hasUserInteraction && this.gameplayAnchorFp) {
      const stepFrac = this.lastRenderedFp ? fingerprintChangeFraction(this.lastRenderedFp, curFp) : 0;
      const anchorFrac = fingerprintChangeFraction(this.gameplayAnchorFp, curFp);
      const triggeredMenu = this.pendingMenuFrames > 0 && (stepFrac >= 0.12 || anchorFrac >= 0.15);
      const fadedIntoMenu = this.settleFrames === 0 && anchorFrac >= 0.3;
      const suddenScreenMenu = dirtyAreaRatio >= 0.5 && stepFrac >= 0.35;
      if (triggeredMenu || fadedIntoMenu || suddenScreenMenu) {
        this.inMenu = true;
        this.preMenuRgba = copyInto(this.preMenuRgba, this.gameplayAnchorRgba);
        this.preMenuFp = copyInto(this.preMenuFp, this.gameplayAnchorFp);
        this.menuFp = copyInto(this.menuFp, curFp);
        this.pendingMenuFrames = 0;
        this.lastRenderedFp = copyInto(this.lastRenderedFp, curFp);
        return;
      }
    }

    if (this.pendingMenuFrames > 0) {
      this.pendingMenuFrames -= 1;
    }
    if (this.messagesSeen > 0) {
      this.dirtySinceAnchor = true;
      if (this.settleFrames > 0) {
        this.settleFrames -= 1;
        // Snapshot the settled gameplay anchor once when the settle window finishes (avoiding 30× 8.3 MB copies).
        if (this.settleFrames === 0) {
          this.gameplayAnchorRgba = copyInto(this.gameplayAnchorRgba, rgba);
          this.gameplayAnchorFp = copyInto(this.gameplayAnchorFp, curFp);
          this.dirtySinceAnchor = false;
        }
      } else if (!this.gameplayAnchorRgba) {
        this.gameplayAnchorRgba = copyInto(this.gameplayAnchorRgba, rgba);
        this.gameplayAnchorFp = copyInto(this.gameplayAnchorFp, curFp);
        this.dirtySinceAnchor = false;
      }
    }
    this.lastRenderedFp = copyInto(this.lastRenderedFp, curFp);
  }

  /**
   * Selects the cleanest full-resolution gameplay RGBA frame for a newly created save point.
   */
  selectForSavePoint({liveRgba, width, height, gameplayEpoch = this.messagesSeen, engineThumb = null}) {
    const gpEpoch = gameplayEpoch | 0;
    if (gpEpoch > this.messagesSeen && !this.inMenu) {
      this.messagesSeen = gpEpoch;
      this.pendingMenuFrames = 0;
    }

    // Priority 1: Engine's own full-res gameplay source latched during save thumbnail generation.
    if (
      engineThumb &&
      engineThumb.rgba &&
      engineThumb.width > 0 &&
      engineThumb.height > 0 &&
      (engineThumb.epoch | 0) > this.invalidatedThumbEpoch &&
      isFrameVisuallyNonBlank(engineThumb.rgba)
    ) {
      return {
        rgba: engineThumb.rgba.slice(),
        width: engineThumb.width,
        height: engineThumb.height,
        source: "engine-thumbnail",
      };
    }

    // Priority 2: Pre-menu gameplay frame latched before the Save Menu opened/faded in.
    if (this.inMenu && this.preMenuRgba && this.width > 0 && this.height > 0 && isFrameVisuallyNonBlank(this.preMenuRgba)) {
      return {
        rgba: this.preMenuRgba.slice(),
        width: this.width,
        height: this.height,
        source: "pre-menu",
      };
    }

    // Priority 3: Current live gameplay frame (e.g. Quick Save during live gameplay).
    if (liveRgba && width > 0 && height > 0 && isFrameVisuallyNonBlank(liveRgba)) {
      return {
        rgba: liveRgba.slice(),
        width,
        height,
        source: "live",
      };
    }

    // Priority 4: Fallback to last latched non-blank gameplay anchor if mid-fade black.
    if (this.gameplayAnchorRgba && this.width > 0 && this.height > 0 && isFrameVisuallyNonBlank(this.gameplayAnchorRgba)) {
      return {
        rgba: this.gameplayAnchorRgba.slice(),
        width: this.width,
        height: this.height,
        source: "last-gameplay",
      };
    }
    return null;
  }
}
