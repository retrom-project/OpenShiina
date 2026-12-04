import test from "node:test";
import assert from "node:assert/strict";
import {
  ScreenshotTracker,
  fingerprintChangeFraction,
  frameChangeFraction,
  sampleFrameFingerprint,
} from "./screenshot-tracker.mjs";

function solidFrame(w, h, r, g, b) {
  const out = new Uint8Array(w * h * 4);
  for (let i = 0; i < out.length; i += 4) {
    out[i] = r;
    out[i + 1] = g;
    out[i + 2] = b;
    out[i + 3] = 255;
  }
  return out;
}

test("Bug #4 repro: Title -> LOAD menu -> Title -> New Game -> Quick Save captures live gameplay, never stale LOAD menu", () => {
  const tracker = new ScreenshotTracker();
  const w = 64;
  const h = 48;
  const titleFrame = solidFrame(w, h, 40, 80, 160);
  const loadMenuFrame = solidFrame(w, h, 200, 180, 140);
  const gameplayFrame = solidFrame(w, h, 60, 180, 90);

  // Title screen (no dialogue yet: gameplayEpoch = 0)
  tracker.onFrame(titleFrame, w, h, 1.0, 0, 0, false);
  // Click LOAD menu
  tracker.onFrame(loadMenuFrame, w, h, 1.0, 0, 0, true);
  // Back to Title
  tracker.onFrame(titleFrame, w, h, 1.0, 0, 0, true);
  // Start New Game -> dialogue renders (gameplayEpoch = 1)
  tracker.onFrame(gameplayFrame, w, h, 1.0, 1, 0, true);

  assert.equal(tracker.inMenu, false);
  const picked = tracker.selectForSavePoint({liveRgba: gameplayFrame, width: w, height: h, gameplayEpoch: 1});
  assert.equal(picked.source, "live");
  assert.equal(picked.rgba[0], 60);
  assert.equal(picked.rgba[1], 180);
  assert.equal(picked.rgba[2], 90);
});

test("Normal Save menu stays pinned on pre-menu gameplay across pages, >15s idle, and right-click inside menu", () => {
  const tracker = new ScreenshotTracker();
  const w = 64;
  const h = 48;
  const gameplay1 = solidFrame(w, h, 50, 120, 210);
  const saveMenuP1 = solidFrame(w, h, 210, 60, 60);
  const saveMenuP2 = solidFrame(w, h, 180, 90, 40);

  // Gameplay dialogue active
  tracker.onFrame(gameplay1, w, h, 1.0, 1, 0, true);
  // Open Save Menu via on-screen button (full-screen transition, gameplayEpoch unchanged)
  tracker.onFrame(saveMenuP1, w, h, 1.0, 1, 0, true);
  assert.equal(tracker.inMenu, true);

  // Browse Save Menu for many frames / page flips / right-click inside menu
  for (let i = 0; i < 2000; i += 1) {
    tracker.onFrame(i % 2 === 0 ? saveMenuP1 : saveMenuP2, w, h, 0.8, 1, 0, true);
  }
  tracker.onMenuTrigger(); // Right-click while already in menu MUST NOT overwrite preMenuRgba with Save Menu!
  tracker.onFrame(saveMenuP2, w, h, 0.2, 1, 0, true);

  // Slot 1 save -> still captures exact gameplay1
  const slot1 = tracker.selectForSavePoint({liveRgba: saveMenuP2, width: w, height: h, gameplayEpoch: 1});
  assert.equal(slot1.source, "pre-menu");
  assert.equal(slot1.rgba[0], 50);
  assert.equal(slot1.rgba[1], 120);
  assert.equal(slot1.rgba[2], 210);

  // Slot 2 save while still inside same Save Menu -> still captures gameplay1
  const slot2 = tracker.selectForSavePoint({liveRgba: saveMenuP2, width: w, height: h, gameplayEpoch: 1});
  assert.equal(slot2.source, "pre-menu");
  assert.equal(slot2.rgba[0], 50);

  // Close Save Menu back to gameplay1 -> exits menu state automatically
  tracker.onFrame(gameplay1, w, h, 1.0, 1, 0, true);
  assert.equal(tracker.inMenu, false);
});

test("Engine full-resolution thumbnail latch takes priority and invalidates when gameplay advances", () => {
  const tracker = new ScreenshotTracker();
  const w = 64;
  const h = 48;
  const gameplay1 = solidFrame(w, h, 90, 40, 180);
  const saveMenu = solidFrame(w, h, 220, 220, 220);
  const gameplay2 = solidFrame(w, h, 30, 200, 150);

  tracker.onFrame(gameplay1, w, h, 1.0, 1, 0, true);
  // Engine ThumbnailAt / Scale32 captures gameplay1 (epoch 1) when entering Save Menu
  tracker.onFrame(saveMenu, w, h, 1.0, 1, 1, true);
  const picked1 = tracker.selectForSavePoint({
    liveRgba: saveMenu,
    width: w,
    height: h,
    gameplayEpoch: 1,
    engineThumb: {rgba: gameplay1, width: w, height: h, epoch: 1},
  });
  assert.equal(picked1.source, "engine-thumbnail");
  assert.equal(picked1.rgba[0], 90);

  // Return to gameplay and advance dialogue (gameplayEpoch 1 -> 2): invalidates old engineThumb epoch 1!
  tracker.onFrame(gameplay2, w, h, 1.0, 2, 1, true);
  assert.equal(tracker.inMenu, false);
  const picked2 = tracker.selectForSavePoint({
    liveRgba: gameplay2,
    width: w,
    height: h,
    gameplayEpoch: 2,
    engineThumb: {rgba: gameplay1, width: w, height: h, epoch: 1},
  });
  assert.equal(picked2.source, "live");
  assert.equal(picked2.rgba[0], 30);
  assert.equal(picked2.rgba[1], 200);
  assert.equal(picked2.rgba[2], 150);
});

test("Bug #5 repro: multi-frame fade-in Save Menu and in-menu 0083 status text keep crisp pre-fade gameplay shot", () => {
  const tracker = new ScreenshotTracker();
  const w = 64;
  const h = 48;
  const gameplay = solidFrame(w, h, 30, 140, 220);
  const saveMenu = solidFrame(w, h, 240, 235, 230);

  // Gameplay settled
  tracker.onFrame(gameplay, w, h, 1.0, 4, 0, true);
  // User clicks toolbar SAVE button (locks gameplayAnchorRgba immediately)
  tracker.onUserInput(false);

  // Save Menu fades in gradually over 15 frames (small per-frame delta, large cumulative delta vs gameplay!)
  for (let step = 1; step <= 15; step += 1) {
    const alpha = step / 15;
    const blended = solidFrame(
      w,
      h,
      Math.round(30 * (1 - alpha) + 240 * alpha),
      Math.round(140 * (1 - alpha) + 235 * alpha),
      Math.round(220 * (1 - alpha) + 230 * alpha),
    );
    tracker.onFrame(blended, w, h, 1.0, 4, 0, true);
  }
  assert.equal(tracker.inMenu, true);

  // Game draws Save Menu status/slot text via 0083 (gameplayEpoch increments 4 -> 5 while Save Menu stays on screen!)
  const saveMenuWithTooltip = saveMenu.slice();
  for (let i = 0; i < 64 * 4; i += 4) {
    saveMenuWithTooltip[i] = 20;
    saveMenuWithTooltip[i + 1] = 20;
    saveMenuWithTooltip[i + 2] = 20;
  }
  tracker.onFrame(saveMenuWithTooltip, w, h, 0.08, 5, 0, true);
  assert.equal(tracker.inMenu, true);

  // Saving Slot 1 MUST capture crisp pre-fade gameplay, NOT the faded Save Menu!
  const picked = tracker.selectForSavePoint({liveRgba: saveMenuWithTooltip, width: w, height: h, gameplayEpoch: 5});
  assert.equal(picked.source, "pre-menu");
  assert.equal(picked.rgba[0], 30);
  assert.equal(picked.rgba[1], 140);
  assert.equal(picked.rgba[2], 220);

  // Loading a save jumps to a completely different gameplay scene AND increments gameplayEpoch -> exits menu cleanly
  const loadedScene = solidFrame(w, h, 180, 60, 120);
  tracker.onFrame(loadedScene, w, h, 1.0, 6, 0, true);
  assert.equal(tracker.inMenu, false);
});

test("Bug #5b repro: OPTION sample text (0083) followed by SAVE&LOAD tab switch keeps gameplay shot and engineThumb", () => {
  const tracker = new ScreenshotTracker();
  const w = 64;
  const h = 48;
  const gameplay = solidFrame(w, h, 45, 95, 200);
  const optionTab = solidFrame(w, h, 20, 35, 60);
  const saveLoadTab = solidFrame(w, h, 180, 185, 210);
  const confirmModal = solidFrame(w, h, 220, 210, 160);

  // Live gameplay
  tracker.onFrame(gameplay, w, h, 1.0, 10, 0, true);
  tracker.onUserInput(false);

  // Enter OPTION (SYSTEM SETTING) menu; engine captures gameplay thumbnail (epoch 1)
  tracker.onFrame(optionTab, w, h, 1.0, 10, 1, true);
  assert.equal(tracker.inMenu, true);

  // SYSTEM SETTING sample text box triggers 0083 (gameplayEpoch 10 -> 11) while OPTION stays on screen
  const optionWithSampleText = optionTab.slice();
  for (let i = 0; i < 40 * 4; i += 4) optionWithSampleText[i] = 240;
  tracker.onFrame(optionWithSampleText, w, h, 0.08, 11, 1, true);
  assert.equal(tracker.inMenu, true);

  // User clicks SAVE&LOAD tab (onUserInput clears stale pendingGameplayExitFrames!)
  tracker.onUserInput(false);
  tracker.onFrame(saveLoadTab, w, h, 1.0, 11, 1, true);
  assert.equal(tracker.inMenu, true);

  // User clicks Slot 1 -> confirm modal overlays -> clicks YES -> Save writes!
  tracker.onUserInput(false);
  tracker.onFrame(confirmModal, w, h, 0.6, 11, 1, true);
  assert.equal(tracker.inMenu, true);

  const pickedWithThumb = tracker.selectForSavePoint({
    liveRgba: confirmModal,
    width: w,
    height: h,
    gameplayEpoch: 11,
    engineThumb: {rgba: gameplay, width: w, height: h, epoch: 1},
  });
  assert.equal(pickedWithThumb.source, "engine-thumbnail");
  assert.equal(pickedWithThumb.rgba[0], 45);

  const pickedWithoutThumb = tracker.selectForSavePoint({
    liveRgba: confirmModal,
    width: w,
    height: h,
    gameplayEpoch: 11,
    engineThumb: null,
  });
  assert.equal(pickedWithoutThumb.source, "pre-menu");
  assert.equal(pickedWithoutThumb.rgba[0], 45);
});

test("Compact RGB fingerprints match full-frame frameChangeFraction and latch live view on user click", () => {
  const w = 128;
  const h = 72;
  const a = solidFrame(w, h, 30, 80, 140);
  const b = solidFrame(w, h, 30, 80, 140);
  for (let i = 0; i < b.length / 2; i += 4) {
    b[i] = 200;
    b[i + 1] = 150;
    b[i + 2] = 40;
  }
  const fpA = sampleFrameFingerprint(a);
  const fpB = sampleFrameFingerprint(b);
  assert.equal(fingerprintChangeFraction(fpA, fpB), frameChangeFraction(a, b));

  // Typewriter finishes during settle window; user clicks SAVE passing live view -> anchor latches finished text frame
  const tracker = new ScreenshotTracker();
  const earlyText = solidFrame(w, h, 40, 60, 100);
  const fullText = solidFrame(w, h, 40, 160, 100);
  const menu = solidFrame(w, h, 230, 220, 210);
  tracker.onFrame(earlyText, w, h, 1.0, 1, 0, true);
  tracker.onFrame(fullText, w, h, 0.2, 1, 0, true);
  tracker.onUserInput(false, fullText);
  tracker.onFrame(menu, w, h, 1.0, 1, 0, true);
  assert.equal(tracker.inMenu, true);
  const picked = tracker.selectForSavePoint({liveRgba: menu, width: w, height: h, gameplayEpoch: 1});
  assert.equal(picked.source, "pre-menu");
  assert.equal(picked.rgba[1], 160);
});
