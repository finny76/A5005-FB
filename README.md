# A-Series: An A4000 / A5000 sampler emulator.


**A4004**

![A-Series in A4004 mode](docs/images/a4004.png)

**A5005**

![A-Series in A5005 mode](docs/images/a5005.png)

## PROJECT DESCRIPTION

A-Series is a software emulation of the A4000 and A5000 samplers. It runs the A4000 or A5000 firmware on emulated SH-2 CPUs alongside models of the A-Series' chips:

- the SWP30B tone generator;
- the SED1335 LCD;
- the front panel;
- MIDI;
- SCSI drives;
- AIEB1 output expander;
- settings flash.

A-Series has two modes: A4004 & A5005 which respectively emulate each device. A5005 uses slightly more CPU as it emulates 2x SWP30B instead of one for A4004.

*...shameless plug: if you appreciate this emulator, [check out my music](https://involucija.bandcamp.com/album/katalit).*

## The file and drive browsers

<p>
  <img src="docs/images/file_browser.png" alt="The file browser" width="49%">
  <img src="docs/images/drive_browser.png" alt="The drive browser" width="49%">
</p>

In the spirit of modern floppy/drive emulators, I added a file/drive browser. 

FILES lists your library folder: floppy images, zips of samples, and hard-disk and CD images. The bottom line says what a file
becomes before you load it: a zip becomes a floppy if its files fit on one, otherwise a hard disk. DRIVES shows what is in each
drive. When a file/drive is mounted, it will be marked with an asterisk at the beginning of the file name.

## The editor

![The A-Series editor](docs/images/editor.png)

NOTE: this editor has similar limitations to other A-Series sampler software editors - it's kinda slow as I didn't actually modify the firmware behaviour at all. As a compromise, the emulator "cheats" and accelerates its SYSEX transfer speed when connecting to the editor, so it's somewhat faster than the actual hardware.

Clicking the EDITOR button opens the editor in a pop-up window and it communicates with the emulated sampler over MIDI with the firmware's SysEx messages. Clicking **Read memory** lists the samples, sample banks and programs. 

Pick a program to see its samples laid out on the keyboard, then drag zones to change their key and velocity ranges and edit every sample
parameter and the program's settings and effects. 

Drop WAV or AIFF files onto the keyboard map to bring them in: the editor puts them on a small transfer disk, presses the sampler's own DISK > Import keys for you, and removes the disk again when it is done.

## What you need

The sampler's firmware, which is not included: `0475mst1.pgm` for the A4000, plus `0475slv1.pgm` for the A5000. 

**No Yamaha code or whatnot is in this repository or in the releases.**

## Emulator versions

- **Plug-in** (VST3 and CLAP on Windows and Linux; AU, VST3 and CLAP on macOS): download a zip from
  [Releases](../../releases), copy the plug-in to your plug-ins folder (the README.txt inside says where), and choose the firmware
  folder in Settings the first time.
- **Standalone with the panel in a browser** (Linux, or WSL on Windows): build `build/aseries` and start it with the firmware and
  the A-Series panel page (`build/aseries 0475mst1.pgm --panel-html aseries_ui.html --open`); the panel opens in your browser.

## Disks

- **INTERNAL** is a hard disk that is always there. What you save on it is kept between sessions, and it can be backed up into
  your library.
- **The library** is one folder for floppy images, zips, and hard-disk and CD images, shown in the FILES browser.
- **A folder as a SCSI drive** lets the sampler save straight into a folder on your computer.

## Building

```
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build
```

builds the standalone emulator and its tools. The plug-ins are built by the "Plug-ins" GitHub workflow for all three platforms;
building them by hand is described in [README_Technical.md](README_Technical.md), along with everything else: the command-line
options, the panel page, how each part of the sampler is emulated, and what works so far.

## Credits and licences

A-Series is free software under the GNU General Public License version 3 ([LICENSE](LICENSE)): you may use, copy, change
and pass it on, as long as whatever you pass on stays under the GPLv3 with its full source code. The plug-ins are GPLv3
too.

Parts that came from elsewhere keep their own licences ([NOTICE.md](NOTICE.md)):

- The SH-2 CPU and its peripherals come from [S-MU2000](third_party/s-mu2000) (BSD-3-Clause).
- The LCD model, WebSocket server, MIDI ports and audio output come from the RS7007 project (GPLv3).
- The plug-in is built with JUCE 7 (GPLv3). The panel is drawn with lunasvg and plutovg (MIT).

Yamaha, A4000 and A5000 are trademarks of Yamaha Corporation. This project is not affiliated with or endorsed by Yamaha.
