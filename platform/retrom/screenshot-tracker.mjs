// Generic gameplay screenshot tracker for OpenShiina save points (GPL-3.0-or-later).
// Zero per-game rules: combines engine-level thumbnail capture (ThumbnailAt / whole-screen downscale),
// live dialogue epoch (0083/00A0/00A1), and non-expiring pre-menu gameplay state tracking.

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
    this.lastGameplayRgba = null;
    this.lastRenderedRgba = null;
    this.pendingMenuFrames = 0;
    this.invalidatedThumbEpoch = 0;
  }

  reset(width = 0, height = 0) {
    this.width = width;
    this.height = height;
    this.inMenu = false;
    this.preMenuRgba = null;
    this.lastGameplayRgba = null;
    this.lastRenderedRgba = null;
    this.pendingMenuFrames = 0;
  }

  /**
   * Called on Right-Click down or Escape key down.
   * Only arms a menu-entry latch when currently in live gameplay; never overwrites
   * an already-latched pre-menu gameplay frame when right-clicking inside a menu.
   */
  onMenuTrigger() {
    if (!this.inMenu && this.messagesSeen > 0) {
      this.pendingMenuFrames = 15;
    }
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
    if (gameplayAdvanced) {
      this.messagesSeen = gpEpoch;
      this.inMenu = false;
      this.preMenuRgba = null;
      this.pendingMenuFrames = 0;
      this.invalidatedThumbEpoch = Math.max(this.invalidatedThumbEpoch, thumbEpoch);
    }

    if (!isFrameVisuallyNonBlank(rgba)) {
      if (this.pendingMenuFrames > 0) this.pendingMenuFrames -= 1;
      return;
    }

    if (gameplayAdvanced) {
      this.lastGameplayRgba = copyInto(this.lastGameplayRgba, rgba);
      this.lastRenderedRgba = copyInto(this.lastRenderedRgba, rgba);
      return;
    }

    if (this.inMenu) {
      // Returning to the pre-menu gameplay frame exits menu state cleanly.
      if (this.preMenuRgba && frameChangeFraction(this.preMenuRgba, rgba) < 0.18) {
        this.inMenu = false;
        this.preMenuRgba = null;
        this.pendingMenuFrames = 0;
        this.invalidatedThumbEpoch = Math.max(this.invalidatedThumbEpoch, thumbEpoch);
        this.lastGameplayRgba = copyInto(this.lastGameplayRgba, rgba);
      }
      // Stay pinned on preMenuRgba indefinitely while browsing Save Menu pages/slots.
      this.lastRenderedRgba = copyInto(this.lastRenderedRgba, rgba);
      return;
    }

    // Currently in live gameplay (or pre-gameplay title/load screens where messagesSeen === 0).
    if (this.messagesSeen > 0 && hasUserInteraction && this.lastRenderedRgba) {
      const frac = frameChangeFraction(this.lastRenderedRgba, rgba);
      const triggeredMenu = this.pendingMenuFrames > 0 && frac >= 0.12;
      const suddenScreenMenu = dirtyAreaRatio >= 0.5 && frac >= 0.35;
      if (triggeredMenu || suddenScreenMenu) {
        this.inMenu = true;
        this.preMenuRgba = (this.lastGameplayRgba || this.lastRenderedRgba).slice();
        this.pendingMenuFrames = 0;
        this.lastRenderedRgba = copyInto(this.lastRenderedRgba, rgba);
        return;
      }
    }

    if (this.pendingMenuFrames > 0) {
      this.pendingMenuFrames -= 1;
    }
    if (this.messagesSeen > 0) {
      this.lastGameplayRgba = copyInto(this.lastGameplayRgba, rgba);
    }
    this.lastRenderedRgba = copyInto(this.lastRenderedRgba, rgba);
  }

  /**
   * Selects the cleanest full-resolution gameplay RGBA frame for a newly created save point.
   */
  selectForSavePoint({liveRgba, width, height, gameplayEpoch = this.messagesSeen, engineThumb = null}) {
    const gpEpoch = gameplayEpoch | 0;
    if (gpEpoch > this.messagesSeen) {
      // Dialogue advanced or restored (e.g. post-Load) before the next presentFrame().
      this.messagesSeen = gpEpoch;
      this.inMenu = false;
      this.preMenuRgba = null;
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

    // Priority 2: Pre-menu gameplay frame latched when entering the Save Menu (never expires on timer).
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

    // Priority 4/5: Fallback to last known non-blank gameplay / rendered frame if mid-fade black.
    if (this.lastGameplayRgba && this.width > 0 && this.height > 0 && isFrameVisuallyNonBlank(this.lastGameplayRgba)) {
      return {
        rgba: this.lastGameplayRgba.slice(),
        width: this.width,
        height: this.height,
        source: "last-gameplay",
      };
    }
    if (this.lastRenderedRgba && this.width > 0 && this.height > 0 && isFrameVisuallyNonBlank(this.lastRenderedRgba)) {
      return {
        rgba: this.lastRenderedRgba.slice(),
        width: this.width,
        height: this.height,
        source: "last-rendered",
      };
    }
    return null;
  }
}
