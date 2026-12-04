// Generic gameplay screenshot tracker for OpenShiina save points (GPL-3.0-or-later).
// Zero per-game rules: combines engine-level full-res thumbnail capture, live dialogue epoch
// (0083/00A0/00A1), and cumulative-anchor pre-menu state tracking (handles instant AND multi-frame
// fade-in Save Menus as well as Save Menu UI status text).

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
    this.menuRgba = null;
    this.gameplayAnchorRgba = null;
    this.lastGameplayRgba = null;
    this.lastRenderedRgba = null;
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
    this.menuRgba = null;
    this.gameplayAnchorRgba = null;
    this.lastGameplayRgba = null;
    this.lastRenderedRgba = null;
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
  onUserInput(isMenuTrigger = false) {
    if (this.inMenu) {
      // Clicking inside a menu (e.g. switching OPTION -> SAVE&LOAD tab) must never combine
      // an earlier sample-text 0083 with the tab switch to falsely exit inMenu!
      this.pendingGameplayExitFrames = 0;
      return;
    }
    if (this.messagesSeen > 0) {
      if (this.settleFrames > 0 && this.lastGameplayRgba) {
        this.gameplayAnchorRgba = copyInto(this.gameplayAnchorRgba, this.lastGameplayRgba);
        this.settleFrames = 0;
      }
      if (isMenuTrigger) {
        this.pendingMenuFrames = 20;
      }
    }
  }

  onMenuTrigger() {
    this.onUserInput(true);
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

    if (this.inMenu) {
      if (gameplayAdvanced) {
        this.messagesSeen = gpEpoch;
        this.pendingGameplayExitFrames = 20;
      }
      const returnedToGameplay = Boolean(this.preMenuRgba && frameChangeFraction(this.preMenuRgba, rgba) < 0.18);
      // Only treat a gameplayEpoch increment as exiting the menu if the screen visually leaves
      // the menu within a short window (e.g. Load Slot jumps/fades to another scene); UI sample
      // text or status text drawn via 0083 while the menu stays on screen expires cleanly and
      // never wipes preMenuRgba or engineThumb on a later sub-tab switch (e.g. OPTION -> SAVE&LOAD).
      const leftMenuViaGameplay =
        this.pendingGameplayExitFrames > 0 && (!this.menuRgba || frameChangeFraction(this.menuRgba, rgba) >= 0.25);

      if (returnedToGameplay || leftMenuViaGameplay) {
        this.inMenu = false;
        this.preMenuRgba = null;
        this.menuRgba = null;
        this.pendingMenuFrames = 0;
        this.pendingGameplayExitFrames = 0;
        this.messagesSeen = Math.max(this.messagesSeen, gpEpoch);
        this.invalidatedThumbEpoch = Math.max(this.invalidatedThumbEpoch, thumbEpoch);
        this.settleFrames = leftMenuViaGameplay ? 30 : 0;
        this.gameplayAnchorRgba = copyInto(this.gameplayAnchorRgba, rgba);
        this.lastGameplayRgba = copyInto(this.lastGameplayRgba, rgba);
        this.lastRenderedRgba = copyInto(this.lastRenderedRgba, rgba);
        return;
      }

      if (this.pendingGameplayExitFrames > 0) {
        this.pendingGameplayExitFrames -= 1;
      }
      // Track the settled menu frame (including sub-tab switches), unless awaiting a load-exit fade.
      if (this.pendingGameplayExitFrames === 0 && (!this.menuRgba || dirtyAreaRatio >= 0.45)) {
        this.menuRgba = copyInto(this.menuRgba, rgba);
      }
      this.lastRenderedRgba = copyInto(this.lastRenderedRgba, rgba);
      return;
    }

    // Currently NOT in menu (live gameplay or pre-gameplay title/load screens where messagesSeen === 0).
    if (gameplayAdvanced) {
      this.messagesSeen = gpEpoch;
      this.pendingMenuFrames = 0;
      this.settleFrames = 30;
      this.invalidatedThumbEpoch = Math.max(this.invalidatedThumbEpoch, thumbEpoch);
      this.gameplayAnchorRgba = copyInto(this.gameplayAnchorRgba, rgba);
      this.lastGameplayRgba = copyInto(this.lastGameplayRgba, rgba);
      this.lastRenderedRgba = copyInto(this.lastRenderedRgba, rgba);
      return;
    }

    if (this.messagesSeen > 0 && hasUserInteraction && this.gameplayAnchorRgba) {
      const stepFrac = this.lastRenderedRgba ? frameChangeFraction(this.lastRenderedRgba, rgba) : 0;
      const anchorFrac = frameChangeFraction(this.gameplayAnchorRgba, rgba);
      const triggeredMenu = this.pendingMenuFrames > 0 && (stepFrac >= 0.12 || anchorFrac >= 0.15);
      const fadedIntoMenu = this.settleFrames === 0 && anchorFrac >= 0.3;
      const suddenScreenMenu = dirtyAreaRatio >= 0.5 && stepFrac >= 0.35;
      if (triggeredMenu || fadedIntoMenu || suddenScreenMenu) {
        this.inMenu = true;
        this.preMenuRgba = this.gameplayAnchorRgba.slice();
        this.menuRgba = rgba.slice();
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
      if (this.settleFrames > 0) {
        this.settleFrames -= 1;
        this.gameplayAnchorRgba = copyInto(this.gameplayAnchorRgba, rgba);
      } else if (!this.gameplayAnchorRgba) {
        this.gameplayAnchorRgba = copyInto(this.gameplayAnchorRgba, rgba);
      }
    }
    this.lastRenderedRgba = copyInto(this.lastRenderedRgba, rgba);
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
