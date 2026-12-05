# OpenShiina Retrom Fork Guidelines

- **Strict generality**: Never add per-game whitelists, title/directory/hash branching, or hardcoded per-game encryption keys. All format, PE scheme, overlay, encoding, font, and save behavior must derive generically from file headers, PE/archive structures, format metadata, or explicit options.
- **ABI & asset closure**: Keep `platform/retrom/` aligned with `retrom-fork.json` (`openshiina-host-v1`, exact 9 release assets plus manifest).
- **Dialogs**: Never use browser native `alert()`, `confirm()`, or `prompt()`. Render all modal prompts via `platform/retrom/dialogs.mjs` inside `canvas.parentElement`.
- **Bounded I/O**: Every read against Retrom's `readFile` must stay bounded (`<= 64 KiB`) and on-demand; never eagerly read entire `.WAR`, `.pk2`, or movie files.
- **Reproducibility**: Keep builds deterministic (`SOURCE_DATE_EPOCH=0`, `ZERO_AR_DATE=1`, sorted tar with `mtime=0`, pinned Emscripten `6.0.9`, pinned `esbuild` via `platform/retrom/package-lock.json`).
