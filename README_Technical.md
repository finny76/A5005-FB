# A-Series: technical details

All the boring technical info about building, running and the emulation itself. [README.md](README.md) is the short overview;
[docs/FINDINGS.md](docs/FINDINGS.md) has everything read from the firmware so far.

## Contents

1. [Overview](#overview)
2. [The plug-in](#the-plug-in)
    - [Formats and installing](#formats-and-installing)
    - [The window](#the-window)
    - [Settings](#settings)
    - [The editor](#the-editor)
    - [The file browser](#the-file-browser)
    - [INTERNAL](#internal)
    - [Fast loading](#fast-loading)
    - [Multiple Audio Out](#multiple-audio-out)
    - [The output DACs](#the-output-dacs)
    - [The project, MIDI and timing](#the-project-midi-and-timing)
3. [The emulator with the panel in your browser](#the-emulator-with-the-panel-in-your-browser)
    - [Disks](#disks)
    - [A folder as a SCSI drive](#a-folder-as-a-scsi-drive)
    - [Setup](#setup)
    - [MIDI, models and outputs](#midi-models-and-outputs)
    - [The editor on the page](#the-editor-on-the-page)
    - [The page without the emulator](#the-page-without-the-emulator)
4. [Building](#building)
5. [Command-line runner](#command-line-runner)
6. [Tests](#tests)
7. [Status](#status)

---

## Overview

- **A4000:** one SH7043A CPU and one SWP30B tone generator.
- **A5000:** adds a second SH7043A (the slave processor) with its own SWP30B, behind a dual-port memory.

Where the code comes from:

- **CPU and on-chip peripherals:** tarboh's S-MU2000 (`third_party/s-mu2000`, BSD-3-Clause), with a few small changes listed in
  `third_party/PATCHES.md`.

- **The board** (`src/a4000.cpp`): new.
- **LCD, PNG writer, WebSocket server, MIDI ports** (`src/rs7000lcd`) **and audio output** (`src/rs7000swp`): from the
  [RS7007 project](https://github.com/sneak-thief/RS7007). The one change is marked "A4000 change" in `ws_server.cpp` (whole frames
  are handed on as they arrive, for uploads).

> **Nothing of Yamaha's is here.** The firmware (`0475mst1.pgm`, or the decoded image) is given at run time and stays on your disk;
> `.gitignore` keeps out firmware, dumps, samples and disk images. The A4000 needs only the master file; the A5000 also needs the
> slave processor's `0475slv1.pgm`.

---

## The plug-in

`plugin/` makes A-Series an instrument plug-in (JUCE 7). It is drawn natively, with no web view.

### Formats and installing

| Platform | Formats | Install to |
|---|---|---|
| Windows (x64) | `A-Series.vst3`, `A-Series.clap` | `C:\Program Files\Common Files\VST3\` and `...\CLAP\` |
| macOS 11+ (Apple silicon and Intel) | `A-Series.component` (AU), `.vst3`, `.clap` | `~/Library/Audio/Plug-Ins/Components`, `VST3`, `CLAP` |
| Linux (x86-64) | `A-Series.vst3`, `A-Series.clap` | `~/.vst3/` and `~/.clap/` |

- On macOS, run `xattr -dr com.apple.quarantine` on each plug-in after copying: they are signed ad hoc, not notarised.
- It shows as the instrument **"A-Series"**: stereo out, five more stereo outputs for [Multiple Audio Out](#multiple-audio-out),
  MIDI in and out.

- The Windows plug-ins need no DLLs (everything is linked in statically); on Linux, libstdc++ and libgcc are linked in.

**Where the settings live** (the settings file, the EEPROMs and INTERNAL, all in one folder):

| Windows | macOS | Linux |
|---|---|---|
| `%APPDATA%\A-Series` | `~/Library/Application Support/A-Series` | `~/A-Series` |

The settings EEPROM is saved about 2 seconds after the sampler changes it, whenever the host saves the project, and when the plug-in unloads
(so a host crash loses at most the last 2 seconds), and only when a byte actually changed: an instance you did not touch never overwrites
what another instance saved. The file is replaced atomically.

### The window

The window is the front panel and nothing else: the panel fills it edge to edge, with no outline or background around it.

- **Size:** it keeps the panel's proportions when you resize it (900–3200 px wide); the width is saved with the project.
- **Sharpness:** everything is drawn at the screen's own resolution (with Windows display scaling at 150 % or 200 %, the artwork and
  the LCD are made at 1.5 or 2 times the window's size), so nothing is stretched.

- **Drawing:** the panel artwork is the page's own, captured by `tools/capture_plugin_art.js` into `plugin/assets` and drawn with
  lunasvg (`third_party/lunasvg`, MIT). The LCD dot matrix, LEDs, encoders, volume knobs and file browser are drawn by the plug-in
  the way the page draws them.

**Mouse:** click the keys; drag or scroll on the encoders (a click pushes one); drag the knobs.
**Audio input (0.7.0, fixed in 0.7.1):** the plug-in has an optional stereo input, "Audio In" (off until the host routes something to it: a side-chain
or input selector, depending on the host).  Some hosts (Ableton Live, Logic, FL Studio ...) only give audio inputs to audio effects, so there
is also **A-Series FX**, the same plug-in listed as an effect (AU music effect, VST3 Fx, CLAP audio-effect; its own plug-in code A5k6,
bundle id and CLAP id, so both can be installed).  Its input is on from the start and carries the track's audio.  The converter's signal
also reaches the sampler's sound chip as its serial inputs MELI 0 / 1 (the firmware's PLAY-ADInput page: ADInput on, Output1 / Output2 and
their levels), so with ADInput on the audio comes out of the unit's outputs and through its effects, which makes the board an effects
processor.  Build it with `-DASERIES_EFFECT=ON` (another build folder). It is the A/D converter of the unit: the REC pages (RECORD, the level meter, MONITOR) and sampling
work from it (checked in the emulator: a sine recorded through RECORD plays back at the right pitch). The host's rate is converted to 44.1 kHz (a 32-lobe windowed sinc, pass band 0.454 fs); a mono input feeds both channels.
**REC VOL** is the gain in front of the converter: unity at 12 o'clock (its default), +6 dB at full, off at zero; the converter clips at
0 dBFS. The input only goes to the sampler's recording; whether the REC page's MONITOR plays it through the outputs has not been
checked. `aseries_boot --audio-in F.wav` or `--audio-in-sine HZ[:AMP]` feeds the input in the command-line tool.
**MIDI learn:** right-click an encoder and it blinks an amber ring. The first MIDI controller (channel + CC number) that sends a relative
-1 / +1 is assigned to it once it has turned both ways, so turn the hardware encoder back and forth. The three usual relative codings are
recognised (two's complement 01/7F, offset binary 41/3F, sign + magnitude 01/41) and a fast turn's larger counts are followed. An encoder that
had the same channel + CC is unassigned, and the controller no longer reaches the sampler. Right-click again cancels; shift + right-click forgets
the assignment. Assignments are kept in the settings file (all instances and projects share them).

**Keyboard:**

| Keys | Do |
|---|---|
| `1`–`6` | F1–F6 |
| `C` / `A` / `S` | COMMAND / ASSIGNABLE / AUDITION |
| `P` / `E` / `R` / `D` / `U` | PLAY / EDIT / REC / DISK / UTILITY |
| Arrows, Enter | The file browser |

### Settings

![The A-Series Settings window](docs/images/A-Series_Settings.png)

SETTINGS (under REC VOL) opens Settings in its own window over the host. It opens by itself the first time.

- **Size** (75–300 %, on the Displays line) scales it, like the editor's Size. Dragging its corner also resizes it, in any
  direction and independently of the panel.

- Settings are shared by every instance and project.

From the top:

| Section | What it holds |
|---|---|
| **Displays** | The LCD's and the file browser's look: Contrast, Hue (0–90 once round the colour circle, 90–100 to white), INV and Reset. Live, saved with the project; the colours are the page's (`plugin/source/LcdLook.h`). |
| **Machine** | A4004 or A5005 (the A4000 with the A4004's blue panel, or the A5000 with the A5005's black one; the sampler restarts), and the sample memory. |
| **Floppy Manager** | Insert floppy image… from anywhere (also adds it to the file browser's RECENT); Eject; Clear library (empties RECENT; the files stay). |
| **Options** | Write changes back into floppy image files (hard-disk images always keep them); fast boot; [fast loading](#fast-loading); [the output DACs](#the-output-dacs); [Multiple Audio Out](#multiple-audio-out). |
| **Folders and disks** | The firmware folder (`0475mst1.pgm`, plus `0475slv1.pgm` for the A5000; decoded `.bin` images too); the library folder (the file browser's FILES; INTERNAL's backups go there); a folder as a SCSI hard disk and its id (2, 3, 5 or 6); the **New disk** size; "Apply folders and restart"; INTERNAL (where it is, Back up, New INTERNAL…). |
| **Bottom** | **Reset Emulator**; **A-Series on GitHub** (`ASERIES_HOMEPAGE` in `plugin/CMakeLists.txt`); the format and version of this instance, e.g. "A-Series VST3 0.7.5". |

**New disk size:**

- INTERNAL, when it is made: Auto = 256 MB, at most 1 GB.
- The folder drive: Auto = its files plus 256 MB to spare, or 128 MB to 2 GB; it is held in memory.
- The A4000's Format puts at most 1 GB in a partition.

A folder drive the A4000 formats stays formatted: the folder gets an `A4000 DISK.txt` marker (delete it to make the folder a FAT
disk again).

### The editor

![The A-Series editor](docs/images/editor.png)

The editor communicates with the emulator over an accelerated MIDI connection. It's at least 8 times faster than editing the
original, but you'll have to be patient if you're used to lightning-fast, modern editors.

**Opening it:** the EDITOR rocker opens it in its own window, over the host's windows. Close it with its close button or the rocker
again. It is resizable, drawn at the panel's scale (the plug-in's width ÷ 1400) times its own **Size** menu (75–300 %, next to Read
memory). The project keeps whether it is open, where it is, its size and Size.

**What it does:** the same as the page's editor (see [The editor on the page](#the-editor-on-the-page)): programs and samples, the
keyboard map, every sample parameter, the program's settings and effects, and WAV / AIFF files dropped on the map.

**How it works:**

- `plugin/source/EditorModel.cpp` talks to the firmware the way `web/aseries_editor.js` does: the same SysEx. While it transfers,
  MIDI port A runs 8 times faster, Bulk Protect is off, the bulk box is confirmed, and its replies are kept from the host's MIDI OUT.

- `plugin/source/EditorView.cpp` draws it.
- The parameter, effect and value tables come from the page's editor. After changing them there, run
  `node tools/gen_editor_data.js web/aseries_editor.js plugin/source/EditorData.inc`.

**Dropped files** go in through a FAT16 transfer disk on a free SCSI id (the highest free of 6, 5, 3, 2) and the firmware's own
DISK > Import. In the plug-in this key script runs in real time, so leave the panel alone for those few seconds. The transfer disk
is there only for the import: afterwards it is unmounted and leaves the bus.

### The file browser

<p>
  <img src="docs/images/file_browser.png" alt="The file browser" width="49%">
  <img src="docs/images/drive_browser.png" alt="The drive browser" width="49%">
</p>

The browser has two pages; VIEW switches between them.

#### FILES

The **library folder** (Settings) and its subfolders (`..` goes up). Every line is tagged with what it is:

| Tag | Is | SELECT puts it… |
|---|---|---|
| `FD` | A floppy image | In the floppy drive |
| `HD` | A hard-disk image | On SCSI 0 (the A4000's writes go into the file at once) |
| `CD` | A CD image | On SCSI 4 |
| `ZIP`, `WAV`, `AIF`, `FILE` | A zip, or any other file | On a floppy made of its files, or a hard disk if they don't fit (below) |
| `DIR` | A folder | Opens it |
| `RECENT` | (at the top) Floppies inserted from anywhere with Settings' Floppy Manager | In the floppy drive |

- The footer says what SELECT will do with the line: `-> FLOPPY`, `-> HARD DISK`, `-> CD-ROM, SCSI 4`.
- `*` marks what is in. SELECT on something that is in takes it out.
- **Zips and other files:** a zip that is an A3000 / A4000 volume uses the files beside `YAMAHA.SYM`; otherwise all of them.
  - If they fit on a floppy, they become one, and its changes are saved to `NAME.img` beside the zip.
  - If not, they become a hard-disk image `NAME.hds` beside it, put on SCSI 0.
  - The zip itself is never changed. Once `NAME.img` / `NAME.hds` exists, the zip loads from it, with what the A4000 saved.

#### DRIVES

What is where:

| Line | Is | SELECT |
|---|---|---|
| `FD` | The floppy | Ejects it |
| `HD0` | The hard-disk image | Takes it out |
| `HD1` | INTERNAL | Shows where it is |
| Back up INTERNAL | | Copies INTERNAL into the library |
| `HD2`… | The folder drive, on its id | Writes it back now |
| `CD4` | The CD-ROM image | Takes it out |

### INTERNAL

The plug-in's own SCSI hard disk on id 1, always there.

- **The file:** `INTERNAL.hds` in the settings folder. With several instances open at once, the second gets `INTERNAL 2.hds` and so
  on, and a project keeps its number.

- **Made** the first time the sampler starts, in the A4000's own format: one partition "INTERNAL", ready to save to (DISK, F5,
  knob 1 to 1, knob 2 MOUNT on). 256 MB, or Settings' New disk size (1 GB at most).

- **Saving:** what the A4000 writes goes into the file at once.
- **Back up INTERNAL** (DRIVES, or Settings) copies it into the library folder as `INTERNAL 2026-11-19 1432.hds`, which loads from
  FILES as a hard disk on SCSI 0.

- **New INTERNAL…** (Settings) backs it up, then makes it again, empty.

So no SCSI disk of the plug-in loses what is saved to it: the hard-disk images, INTERNAL and the folder drive all keep it.

### Fast loading

While a disk moves data, the machine runs as fast as the computer allows and its sound pauses. That covers loads (16 KB or more in a
burst, so a drive's occasional polls don't pause the sound) and the editor reading memory or bringing files in.

- Settings' **"Load from disks as fast as possible"** turns it off (`build/aseries`: `--no-fast-load`).
- The emulator also skips the time the firmware spends in its idle loop instead of running it, so everything costs far less CPU
  (docs/FINDINGS.md 29).

### Multiple Audio Out

Settings > Options > Multiple Audio Out fits the AIEB1 I/O board (as `--aieb1` does for `build/aseries`) and gives the plug-in five
more stereo outputs beside the main one:

| Plug-in output | Sampler output | A sample goes there when its Output is |
|---|---|---|
| Main | STEREO OUT | StereoOut |
| AS1-AS2 | AIEB1 AS1/AS2 | AsgnOut 1&2 |
| AS3-AS4 | AIEB1 AS3/AS4 | AsgnOut 3&4 |
| AS5-AS6 | AIEB1 AS5/AS6 | AsgnOut 5&6 |
| Digital Out | AIEB1 DIGITAL / OPTICAL | DIG&OPT |
| AsgnOut L&R | The sampler's own ASSIGNABLE OUT L/R jacks | AsgnOut L&R |

- The extra outputs play at the main output's level; MASTER VOLUME doesn't act on them, as on the sampler.
- **Off:** AsgnOut L&R is mixed into the main output and the board's outputs are silent.
- It takes effect at once, without a restart (the firmware routes the outputs whether a board is fitted or not).
- The outputs exist in the host either way. Most hosts start them disabled, so switch them on in the host's routing.
- It is kept with the project, and as the default for new instances.
- On the A5000, the second chip's voices reach every output too (docs/FINDINGS.md 30).

### The output DACs

Settings > Options > **Model the output DACs** (on by default) takes the sampler's 44.1 kHz sound to the host's rate the way its
PCM1716 DACs and analogue output stage put it on the jacks (`plugin/source/DacModel.h`). It acts on every output, the
Multiple Audio Out buses included, and runs at 44.1 kHz too.

- **The DAC's filter:** linear phase, flat to 0.454 fs, at least 82 dB down from 0.546 fs (the datasheet: 75 dB there, 82 dB from
  0.567 fs), with the chip's own 30/fs delay (0.68 ms at 44.1 kHz). At 48 and 96 kHz nothing above -108 dB folds back below 20 kHz;
  the plain resampler's images reach -4.5 dB at 20 kHz (-16 dB at 15 kHz).
- **The analogue stage:** the PCM1716's internal filter (-3 dB at 100 kHz), IC806's buffer, IC809's gain stage and the output RC:
  -0.29 dB at 10 kHz, -0.64 dB at 15 kHz, -1.1 dB at 20 kHz.
- **The output mutes:** SPFMUTE (IC51 1Q: bit 8 of the word the firmware writes to `0xF00000`) reaches the PCM1716s' MUTE through
  the SPF (IC503 MUTEI -> OPMUTE): their soft mute, 1024 frames (23 ms) each way (the datasheet gives no time; that of AKM's
  DACs assumed). RES (power-on, Reset Emulator) cuts STEREO OUT and ASSIGNABLE OUT at once through the shunt transistors
  (TR11 / TR12) and mutes the DACs until the machine runs. The firmware raises SPFMUTE for only about 35 µs at start-up, which
  the soft mute barely follows; the AIEB1's outputs have DACs of their own and are not muted.

It takes effect at once. Off: the plain 4-point resampler and no mutes, as before.

### The project, MIDI and timing

**The project keeps:** the volume knobs, the window's width, the floppy (or the zip it was made from), the hard-disk and CD images
that were in, and its INTERNAL.

**MIDI:** MIDI from the host goes to MIDI IN A; MIDI OUT A comes back to the host.

**Timing:**

- The machine runs in the audio thread at 44.1 kHz, as far as each block needs, and is resampled to the host's rate.
- Each MIDI event goes in at its own sample of the block: a note sounds 1 ms after its place, the sampler's own time
  (docs/FINDINGS.md 32).

- When the host stops calling (no transport, no audio device), a background thread keeps it running in real time, so the panel
  stays alive.

**Floppy swaps:** a floppy picked while another is in goes in as on the sampler. The drive is empty for a moment so the sampler lets
go of the old one, and in DISK mode DISK is pressed once so the page shows it (docs/FINDINGS.md 33).

---

## The emulator with the panel in your browser

```
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build
build/aseries 0475mst1.pgm 0475slv1.pgm --panel-html aseries_ui.html --open      # the A5000; or open http://localhost:8765/ yourself
build/aseries 0475mst1.pgm --model a4000 --panel-html aseries_ui.html --open        # the A4000 only
```

`build/aseries` runs the sampler in real time and serves your A-Series panel page over HTTP and WebSocket. Ctrl+C stops it and saves
the settings EEPROM.

- **WSL2:** open the page in Windows' browser (`--open` does that); WSL2 forwards localhost.
- **How it talks to the page:** it puts a small client into the page (`web/aseries_ws.js` and `web/aseries_vdisk.js`, built into the
  program). Panel actions go to the emulator as short text commands; the LCD, LEDs and sound come back.

- **The LCD:** the client draws the main LCD itself (the colours, the contrast / hue / INV curve of the panel's Main LCD look, and the
  dot grid), over whatever the page draws, so any version of the page looks the same. The grid shows from about 2 device pixels per
  dot.

**Sound** goes to the page by default (Web Audio; under WSL2 that's Windows' own audio, without WSLg's 0.5–1 s delay). Click the page
once to let it start. MASTER VOL sets the level either way.

| Option | Sound goes to |
|---|---|
| (default) | The page |
| `--audio pulse[:SINK]` | PulseAudio |
| `--audio cmd:COMMAND` | A command's stdin (raw S16LE stereo 44.1 kHz) |
| `--audio null` | Nowhere |
| `--audio-latency MS` | (the output's latency) |

### Disks

**On the command line:**

| Option | Does |
|---|---|
| `--floppy IMG` | A floppy image (`--floppy-writeback` writes the A4000's changes back) |
| `--scsi ID IMG` | A hard-disk image on that id. What the A4000 saves goes into the file at once, as in the plug-in, unless the file is read-only. |
| `--cdrom ID IMG` | A CD-ROM image on that id, read from the file as needed (any size) |
| `--scsi 1 IMG` | That image in place of INTERNAL |

**CD-ROM images:** `.iso` / `.img` (2048-byte sectors); raw `.bin` / `.img` (2352-byte MODE1 or MODE2 sectors, found from the sync
pattern); or a `.cue` sheet with its `.bin` / `.wav` files (several files, audio tracks, gaps).

**INTERNAL** works as in the plug-in: a SCSI hard disk on id 1, always there.

- `INTERNAL.hds` next to the settings file; a second emulator running at once gets `INTERNAL 2.hds`, and so on.
- Made the first time in the A4000's format with one partition "INTERNAL", ready to save to (DISK, F5, knob 1 to 1, MOUNT on).
  256 MB, or Setup's **New disk size** (1 GB at most).

- **Back up** (the browser's DRIVES, or Setup) copies it into the library folder; **New INTERNAL…** (Setup, click twice) backs it up
  and makes it again, empty.

**The library** (Setup's **Library folder**) is one folder for floppy images, zips, and hard-disk and CD images. When the page is
connected, its file browser shows FILES and DRIVES exactly as [in the plug-in](#the-file-browser), in place of the page's own three
views. The page's VIEW key (or a click on the title) switches between them.

**Floppy speed:** the floppy driver's 10 ms sleep after every controller byte is skipped, so a full disk loads in a few seconds instead
of about a minute; `--real-floppy` keeps the original timing.

### A folder as a SCSI drive

`--scsi-folder ID DIR`, or Setup's **Folder as SCSI drive** (a folder on the computer running the emulator, and its id: 2, 3, 5 or 6).

- **What it becomes:** the folder's files and subfolders become a hard disk, mounted as usual (DISK, F5, the id, MOUNT on).
  - Size: the files plus 256 MB to spare, or Setup's **New disk size** / `--scsi-size MB` (128 MB to 2 GB, more if the files need it).
  - It's held in memory. The A4000's Format puts at most 1 GB in a partition.
  - The folder is read when the drive is attached: Apply in Setup again to see files added since.
- **Writing back:** new and changed files go back into the folder 3 s after the A4000 stops writing, when the drive is changed, and
  when the emulator quits. **Write back now** in Setup does it at once. A file keeps its own long name; nothing in the folder is
  deleted.

The A4000 saves only to a disk in its own format (what DISK, COMMAND, FORMAT writes), not to a FAT disk. So:

| The folder holds | It becomes | The A4000 can |
|---|---|---|
| No A4000 volumes | A FAT16 disk (8.3 names, as the A4000 shows them) | Load and import (WAV, AIFF…), but not save. Format it on the A4000 (DISK-Disk, COMMAND, FORMAT, EXEC, YES) to save to it. |
| A4000 volume folders | A disk in the A4000's own format with those volumes on it (other files stay in the folder, off the disk) | Load what it saved and save again |

**How saved data looks in the folder:** `<volume>/SMPL`, `SBNK`, `SBAC`, `SEQU`, `PROG` folders with one file per sample, bank,
program… Names lose their padding spaces; `/` and `%` are written as `%2F` and `%25`; a `*` kept by a Windows drive as U+F02A, or
written "#Uf02a" by a zip tool, is read back as `*`.

**Limits:**

- Nothing is deleted from the folder: what the A4000 deletes (or a SAVE with "All (wipe)" replaces) stays there, and is on the disk
  again next time.

- A file the A4000 split into more than four pieces is not written back yet (the note says which).

### Setup

The panel's Settings > Media and firmware. Folders are browsed on the computer that runs the emulator.

| Setting | |
|---|---|
| Firmware folder | `0475mst1.pgm`, plus `0475slv1.pgm` for the A5005; used when no firmware is on the command line |
| Library folder | The file browser's FILES, read in place (no upload); a `.bin` uses the `.cue` next to it. An older settings file's image and floppy folders become it. |
| Folder drive and its id | [A folder as a SCSI drive](#a-folder-as-a-scsi-drive) |
| New disk size | INTERNAL when it's made, and the folder drive |
| INTERNAL | Where it is, Back up, New INTERNAL… |
| Settings EEPROM file | |
| Write-back | The A4000's changes into floppy images from the library (hard disks, INTERNAL and floppies made from zips always keep them) |
| MIDI IN / MIDI OUT | The computer's ports |
| MIDI sync to host | Clock, Start / Continue / Stop and Song Position from MIDI IN reach the A4000; off: they're left out |
| Audio output | |
| Sample memory, fast floppy, turbo at boot | |

**Buttons:** **Apply** saves the folders (a new firmware folder or EEPROM file restarts the machine); **Restart** is a cold boot;
**Write back now** writes the floppy and the folder drive back.

Everything is kept in `~/.config/aseries/aseries.settings` (Windows: `%APPDATA%\aseries\aseries.settings`); command-line options win
for that run. The emulator's own controls (connection, machine time, turbo, sample memory, sound, boot log, save floppy) are in the
panel's Settings > Emulator.

### MIDI, models and outputs

- **MIDI IN:** the Web MIDI input picked in the panel's Settings, and / or a host port with `--midi-in-port P` (`--midi-list` lists
  them; Linux: ALSA raw MIDI; WSL2 has none by default). Both go to MIDI IN A.

- **MIDI OUT** (SCI1's transmit line, put back into bytes) goes to Setup's MIDI OUT port and to the Web MIDI output chosen in the
  panel's Settings > MIDI.

- **A5000 / A4000:** the panel's Settings > Model picks the machine (A5005 when the page is first opened): at once while it's still
  starting, else at the next Reset. The A5000 also needs `0475slv1.pgm`, on the command line or with Load firmware in Settings (either
  file goes there; the emulator tells them apart). `--model a4000|a5000` on the command line wins over the page. The A5000 keeps its
  settings in `a5000_settings.eep`.

- **The AIEB1 I/O board** (`--aieb1`): samples whose Output is AsgnOut 1&2, 3&4 or 5&6 (pan picks the side) or DIG&OPT leave the main
  output for the board's AS1–AS6 and DIGITAL / OPTICAL OUT. `--aieb1-wav F` records those 8 channels as one WAV; `--aieb1-monitor`
  also mixes AS1–AS6 into the main output (odd outputs left, even right). The digital inputs are not emulated (section 30).

- **ASSIGNABLE OUT L/R** (the sampler's own second jack pair): samples whose Output is AsgnOut L&R come out of the chip's second DAC
  pair, which the server mixes into the main output (the plug-in can keep it apart: [Multiple Audio Out](#multiple-audio-out)).

**Other options:**

| Option | Does |
|---|---|
| `--simm MB` | Sample memory (default 128); also the page's memory menu, at the next Reset |
| `--eeprom FILE` | The settings EEPROM (default `a4000_settings.eep`) |
| `--port`, `--host` | Where it serves (default 127.0.0.1:8765) |
| `--no-turbo` | Don't run the first 12 s of every boot as fast as possible |
| `--no-fast-load` | Don't run disk loads as fast as possible |
| `--real-floppy` | The floppy's original timing |

Power, Reset and firmware loading are also in the panel's Settings / toolbar.

### The editor on the page

The editor appears under the panel (`web/aseries_editor.js`, built in).

- **Read memory** lists the samples and sample banks in memory, and the programs.
- **The keyboard map:** pick a program to see its samples on it (keys across, velocity up; overlapping zones are layers).
  - Drag a zone's edges to change its key or velocity range; drag the zone to move it (its original key moves with it).
  - Click a zone to edit every sample parameter (mapping, pitch, filter, amplitude, LFO, wave, outputs, controls) and the program's
    offsets for it.
  - Drag a sample or bank from the lists onto the map to put it in the program; **Remove from program** (or Delete) takes it out.
  - A sample that belongs to a bank has **Take out of bank** under its name (Mapping), and a list of the samples that are in no bank
    with **Add to bank** to put another one in. The editor sends the sampler's link message (`F0 43 1n 58 04`, bank, sample, 1 or 0 -
    the one that links a sample to a program, with the bank as the upper object, as the old bZone editor did); a sample taken out stays
    in memory as one of its own, and the sampler ignores a link for a sample that is in another bank (one bank at most). The bank, and so
    every program that uses it, keeps the others. (Remove from program takes the whole bank out of the program; the sampler's
    COMMAND > DELETE and MOVE work on a whole sample or bank.)
  - **Wave** tab: the wave is read from the sampler the first time the tab is shown and drawn with the start, loop start, loop end and end
    as markers to drag (the wheel zooms, a drag on the wave moves along it, a double click shows it whole; "Snap to zero crossing" puts a
    marker on the nearest rising zero crossing). The new points are sent when the drag ends. **Save as WAV** writes the sample with its
    sampling rate, original key and loop.
  - **Undo / redo** (Ctrl/Cmd+Z, Ctrl/Cmd+Shift+Z or Y, or the row at the top): sample, easy-edit, program and effect parameters; a knob
    dragged is one step. The list is cleared when the memory is read again or a link, import, trim, remix or rename changes it.
  - **Copy / paste of a page** (Ctrl/Cmd+C and V, or the row on each page of a sample): the settings of the page onto another sample.
    The key and velocity range, the original key and the Wave page are left out (they belong to one sample and its wave). **Save this page
    to a file / Load a page from a file** keep a page as a text file (`ZoneTemplate.h`, "A-Series zone settings 1").
  - Files dropped on the editor are mapped by the note in their names when every file has one (`kick_C3.wav`, `Piano F#2.wav`; C3 = 60).
  - Click the keys under the map to play.
- **Whole program:** level, transpose, portamento and the effect connection (Program); the effects with every parameter of each
  type, named as on the sampler's screen (Effects); the program LFO and step wave; the four program controls; the AD input; the
  per-channel MIDI switches. Choices show their names and values their units where the sampler shows them (Hz, dB, ms, D=W…).

**Bringing in WAV or AIFF files** (8–32 bit; a stereo file becomes a stereo sample; a WAV loop is kept): drop them on the map. One
file covers the keyboard with its root where it was dropped; several go one key each from there.

- They go the A4000's own way, through DISK > Import: the editor writes them as 16-bit WAVs onto a small FAT16 disk at a free SCSI id
  (the highest free of 6, 5, 3, 2: Import takes the last drive), mounts it, imports each file and takes the disk away again
  (docs/FINDINGS.md 22).

- A sample is named after the first 8 letters and digits of its file ("Kick A.wav" becomes KICKA).
- It takes about 5–8 s whatever the length. Leave the panel alone meanwhile (the sound pauses too): the editor is pressing its keys.

Reading and editing use the firmware's own SysEx (docs/FINDINGS.md 21); meanwhile MIDI port A runs 8 times faster and its MIDI OUT
goes to the editor only.

### The page without the emulator

The page can also run the sampler itself in the browser, from a WebAssembly build of the emulator (`web/build_wasm.sh` makes
`web/aseries.wasm`, which is not kept in the repository). It then has its own three file views instead of FILES / DRIVES:

| View | Does |
|---|---|
| **Floppy Browser** (Gotek-style) | Raw 1.44 MB / 720 KB images; insert and eject while running. **save floppy** downloads the image after the A4000 wrote to it. |
| **Drive / CD Image Browser** | A hard-disk image on SCSI 0, a CD-ROM image on SCSI 4, read in slices, never copied whole. **save SCSI** downloads the image with the A4000's changes. |
| **Folder Browser** | A file from a local folder: a floppy or disk image goes in the drive or on the bus; any other file (WAV, AIFF…) goes on a FAT floppy made for it (a FAT16 volume "FOLDER" on SCSI 5 when it's over 1.4 MB). |

- A zip of disk files becomes a FAT floppy (a FAT16 volume on SCSI 5 when it's larger), keeping the 8.3 names. An A3000 / A4000
  volume (with `YAMAHA.SYM`) in the drive at power-on is loaded by the A4000 by itself (docs/FINDINGS.md 15).

- To load an imported file: DISK, F6 (Import), knob 4 to the file, push knob 4, knob 5 = YES.
- `web/aseries_core.js` is the same core for Node or a Web Worker (`ASeriesCore.load(wasmBytes)`, then `init`, `run(ms)`, `key`,
  `encoder`, `frame`, `leds`, `audio`, `midi`, `insertDisk`, `attachScsi` / `attachScsiHost`); `web/aseries_vdisk.js` makes the FAT
  images and the slice reader.

---

## Building

**The emulator and its tools** (Linux, or WSL):

```
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build
```

**The plug-ins:** the "Plug-ins" GitHub workflow (`.github/workflows/plugins.yml`) builds all three platforms. Run it from the Actions
tab, or push a tag `v*`: the zips are then attached to that tag's release, and the tag's number (`v0.7.5` → `0.7.5`) is the
plug-in's version. Each zip is packed by `scripts/package_plugins.sh` with its README.txt, SOURCE.txt and licences from `plugin/dist/`.

By hand (JUCE 7.0.12 and clap-juce-extensions are downloaded, or give `-DASERIES_JUCE_DIR=` / `-DASERIES_CLAP_EXT_DIR=`):

```
# Windows, cross-built from Linux / WSL with clang and MinGW-w64
cmake -S . -B build-win -G Ninja -DASERIES_PLUGIN=ON -DASERIES_CLAP=ON -DCMAKE_TOOLCHAIN_FILE=cmake/clang-mingw-w64-x86_64.cmake -DCMAKE_BUILD_TYPE=Release
cmake --build build-win --target ASeries_VST3 ASeries_CLAP

# Linux (clang needs LLVM's ar and lld for JUCE's link-time optimisation)
cmake -S . -B build-linux -G Ninja -DASERIES_PLUGIN=ON -DASERIES_CLAP=ON -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
      -DCMAKE_AR=/usr/bin/llvm-ar -DCMAKE_RANLIB=/usr/bin/llvm-ranlib -DCMAKE_MODULE_LINKER_FLAGS=-fuse-ld=lld
cmake --build build-linux --target ASeries_VST3 ASeries_CLAP

# macOS (universal)
cmake -S . -B build-mac -G Xcode -DASERIES_PLUGIN=ON -DASERIES_CLAP=ON "-DCMAKE_OSX_ARCHITECTURES=arm64;x86_64"
cmake --build build-mac --config Release --target ASeries_AU ASeries_VST3 ASeries_CLAP
```

The plug-ins land in `<build>/plugin/ASeries_artefacts/Release/`.

**Pushing to GitHub:** `bash scripts/prepare_github.sh -r <repository URL>` checks that nothing that doesn't belong is in the folder,
then commits; `--push` pushes, `--tag` also tags `v<version>`, `--check` only checks.

---

## Command-line runner

```
build/aseries_boot <firmware.pgm | decoded.bin> --seconds 12 --dip 00 --eeprom settings.eep --lcd lcd.png
```

**Script steps** (`--script`, comma separated):

| Step | Does |
|---|---|
| `DISK`, `F5`… | Press a key |
| `KEY+` / `KEY-` | Hold / let go of a key |
| `F6/1000` | Hold a key for a time (ms) |
| `En:d` | Turn encoder n by d |
| `Wms` | Wait |
| `Mhex` | MIDI IN bytes |
| `I:file` | MIDI IN from a file (runs until it's all received) |
| `S:file.png` | The LCD now |
| `D:file` | Master SRAM + DRAM dump |
| `P:addr=val` | Poke a byte (hex) |
| `FD:IMAGE` / `EJECT` | A floppy in / out now, as a host does |
| `L:N[:KEY[:CH]]` | MIDI-to-sound time of N notes, and its spread |

Example: `--script "DISK,F5,E2:1,W500,M903C64,F6/1000,S:lcd.png"`.

**Options:**

| Area | Options |
|---|---|
| Run | `--seconds S`, `--hz N`, `--jit`, `--simm MB` (0, 32, 64, 128 = default), `--real-floppy`, `--no-sound`, `--dip HEX` (the byte at 0x00F80003), `--eeprom FILE` |
| Output | `--lcd FILE.png`, `--wav FILE` (the SWP30B's output) |
| Disks | `--floppy IMG`, `--insert IMG` (after the boot run), `--scsi ID IMG`, `--cdrom ID IMG` |
| MIDI | `--midi-speed N` (port A N times faster), `--midi-out FILE` (every MIDI OUT byte) |
| Panel | `--press ROW BIT` / `--turn ENC DELTA` with `--settle S` (one action after the run), `--keyscan DIR` (press every matrix bit, one PNG each) |
| A5000 | `--slave 0475slv1.pgm`; `--slave-uart` with `--slave-dip 08` (the slave's DBUG+ monitor text); `--a5000` (the dual-port memory with a stand-in slave, which stops at "init TGM"); `--dpm`, `--dpm-after MS` |
| AIEB1 | `--aieb1`, `--aieb1-wav F`, `--aieb1-monitor` (as for `build/aseries`) |
| Debugging | `--services`, `--jumps N` with `--ignore LO HI`, `--dump-onchip`, `--dump-dram FILE`, `--monitor-at MS KEYS` (the firmware's DBUG+ monitor; needs `--dip 0C`; `\|` = Enter), `--serial TEXT` |

**Environment variables** (traces):

| Variable | Prints |
|---|---|
| `A4K_FDC`, `A4K_PNL`, `A4K_SCSI`, `A4K_SWP`, `A4K_DBG` | Traces of those devices |
| `SWP_WLOG` | Wave-memory sessions |
| `A4K_PROF=from,to` | A PC profile, by 256-byte page (`A4K_PROF_FINE=1`: by instruction) |
| `A4K_WATCH=addr,len` | Writes to a DRAM range |
| `A4K_TRACEPC=addr,...` | Registers at those PCs (`A4K_STRACEPC` on the slave) |
| `A4K_SPF` | The SPF (0x880000) |
| `A4K_SLAVE_TTY=1` | The slave's UART text, to stderr |
| `A4K_SLAVE_LEVEL=1` | The slave chip's output levels |
| `A4K_NO_MELI=1` | Leaves the slave's voices out |
| `A4K_MEGDUMP=PREFIX` | Both chips' MEG programs and mixer, at exit |

---

## Tests

- `ctest --test-dir build`: the SCSI block store, the AIEB1's outputs and WAV, the made disks (zips to floppies and hard disks), the
  folder drive, and the FAT images (with Node).

- **Plug-in test hosts** (`-DASERIES_PLUGIN_TESTS=ON`):

| Host | Does |
|---|---|
| `aseries_clap_host` (`plugin/tests/clap_host.cpp`; Linux, also needs `-DASERIES_CLAP=ON`) | Loads `A-Series.clap` with only the CLAP headers and checks what a host relies on: the descriptor, the note and audio ports, the editor (X11), playing notes, the state into a second instance. |
| `aseries_vst3_host` (`plugin/tests/vst3_host.cpp`) | Loads the `.vst3` as a host does (under Wine on Linux too), boots it, renders a WAV with notes, shows the editor, and saves and reloads the state. |

`aseries_vst3_host` environment variables:

| Variable | Does |
|---|---|
| `ASERIES_LOG=1` | Prints the plug-in's boot on stderr |
| `ASERIES_MULTI_OUT=1` | Turns Multiple Audio Out and every output bus on, and writes all 12 channels |
| `ASERIES_SYSEX=HEX` | Sends SysEx at 1 s into the render |
| `ASERIES_LATENCY=N` | Plays N notes at random samples of their blocks and prints the time from each to its sound, and the spread |

`tools/dis_sh2.py` and `tools/xref.py` are the helpers for reading the firmware.

---

## Status

| Part | State |
|---|---|
| CPU, kernel, console text | Done (the console hook at 0x1705F0 records the boot text) |
| Model detection | A4000: nothing at 0x400000, so the firmware picks the A4000 names and logo (docs/FINDINGS.md 9) |
| A5000 | The slave SH7043A runs 0475slv1, the dual-port memory with its two mailbox interrupts, the slave's SWP30B into the master's mixer: "SYNC NEGO DONE", 126 voices (16) |
| Record input (SPF, 0x880000) | Done: the host's audio input is the A/D converter's signal (17); the digital input is not emulated |
| LCD | SED1335, 320 × 80: splash, main screens |
| Front panel | 19 keys (3-row matrix at 0xA00000), 5 encoders (0xA00001 / 0xA00003), 14 button LEDs (0xB80000) (10) |
| Settings EEPROM | 24LC32 on port E, kept between runs |
| Floppy | HD63266 (uPD765 command set) + raw 1440 / 720 / 1200 / 1232 KB images, DMA, PC-type drive (READY always on, DSKCHG latch); FAT disks mount, also when inserted while running (11, 14) |
| SCSI | MB89352 at 0x800000 + disk / CD-ROM targets, in memory or read on demand with a write overlay: hard-disk images mount and show their volume (12) |
| Import | DISK-Import loads WAV files from a floppy or SCSI volume (14) |
| CD-ROM images | `.iso`, raw `.bin` / `.img`, `.cue` sheets (data + audio tracks): a FAT volume on any of them mounts and imports (19). CD audio playback (REC-CDDACtrl) is not emulated. |
| IDE (CD-ROM) | 0xC80000 / 0xD00000, empty bus |
| SWP30B (0xD80000), audio | SWP30 core: voices, wave-memory port, sample memory (4 MB + SIMMs), 44.1 kHz stereo out; MIDI IN plays samples (13) |
| AIEB1 I/O board | AS1–AS6 = MELO 8–13, DIGITAL OUT = MELO 14/15, at StereoOut's level; the A5000's slave chip's AsgnOut 3&4, 5&6, DIG&OPT from its own outputs; digital inputs open (30) |
| ASSIGNABLE OUT L/R | The chip's second DAC pair: mixed into the main output, or the plug-in's AsgnOut L&R output (30) |
| Boot block | Not dumped: the application's vector table is copied to address 0, and the reset PC goes through a jump at 0x400 |

Numbers in brackets are sections of [docs/FINDINGS.md](docs/FINDINGS.md).
