# A5005 FastBrowse 0.1 — uncompiled development prototype

This is a GPLv3 derivative of the supplied A-Series source (upstream commit 406f06b4a40cd9c1338859997c3549ae881c97bc). Original notices and license retained. No Yamaha firmware or sample content included.

Implemented in source: a top browser strip, previous/next patch and bank, search, favorites, recursive scan of saved snapshot files, capture and restore using upstream DAW-state serialization. Separate VST3 identity F5b1 so the original can remain installed. Original panel remains below. Snapshot storage uses user application data/A5005-FastBrowse/Presets to avoid Program Files write permissions. Each subfolder is a bank. Capture creates a timestamped file in Captured; rename/move it using Explorer and Rescan. Favorite markers are sibling .favorite files. Use Save state to disk: Never before capture. Stop transport and release notes before capture/restore. Use a disposable Ableton project, not a production project. Original media paths must remain accessible. Snapshot restore can affect machine settings and media; it uses the original project-state restoration path, including engine restart. This is NOT a real-time patch swap.

Not implemented: automatic factory ISO indexing and program loading, bulk conversion, background preload, low-latency engine swap, dynamic knob labels, automatic current-preset UI recall. No speed or audio quality guarantee. This prototype is an intermediate development tool, not the requested finished browser. Do not manually convert the entire factory collection with it.

## Build
Create a separate GitHub repository with the contents of this source folder, including .github/workflows/fastbrowse.yml. Use Actions > FastBrowse Windows prototype > Run workflow. Download the artifact if the build succeeds. The workflow uses the upstream MinGW cross-compilation setup. It has not been run. Alternatively use the upstream README_Technical.md build instructions. The local configure attempt failed because github.com could not resolve and JUCE 7.0.12 could not be fetched; no compilation or runtime tests were possible. The original workflow packaging expects original filenames, so use the dedicated FastBrowse workflow.

## First validation
1. Confirm build succeeds and Ableton discovers the separate plug-in.
2. Load firmware and one factory patch, confirm playback. Save current patch. Repeat with a second patch.
3. Test arrows, bank folders, search, favorite filter, persistence and audio after restoring. Measure time to playable audio. Check project save/reopen and original plugin unaffected.
4. Next engineering milestone: automate library conversion and implement validated in-memory restore without restarting the engine; benchmark before promising instant switching.
