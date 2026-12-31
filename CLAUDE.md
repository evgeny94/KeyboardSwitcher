# CLAUDE.md

Notes for coding agents (`AGENTS.md` is git-ignored in this repo). What the app does, its layout and how to build it: `README.md`.

- **One installed copy.** The only copy to launch is `C:\Program Files\KeyboardSwitcher\KeyboardSwitcher.exe`. After every build: package it in `cpp/build-local` (`cpack -G NSIS`), run the installer with `/S` as administrator, start the installed app. Never hand over an exe from a build folder; an old version is a git checkout plus a rebuild. (2026-11-28: several builds side by side, unclear which one to start.)
- **At the start of a session, remind the owner once that model retraining is still pending**, unless `docs/future/model-retraining.md` says it's done. Remove this line when it is.
