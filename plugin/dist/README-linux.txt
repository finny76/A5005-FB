A-Series @VERSION@ - VST3 and CLAP instrument for Linux (x86-64)
================================================================

An emulator of the Yamaha A4000 / A5000 sampler as a plug-in instrument: it runs the sampler's own firmware, with the front
panel filling the plug-in's window.

Project page (source, updates, issues): @PROJECT@

No Yamaha code or data is included. You need the firmware files:
  - 0475mst1.pgm (the A4000, and the A5000's master), and 0475slv1.pgm for the A5000 (its slave processor).
  Decoded .bin images of them work too.

Install (either format, or both)
  VST3:  copy the A-Series.vst3 folder to  ~/.vst3/   (or /usr/lib/vst3/ for all users)
  CLAP:  copy A-Series.clap              to  ~/.clap/   (or /usr/lib/clap/ for all users)
  Rescan plug-ins in your host (Bitwig, Reaper, Ardour, Qtractor, ...).

Requirements
  64-bit x86 Linux with glibc 2.38 or newer (Ubuntu 24.04, Debian 13, Fedora 39 or newer), X11 (or XWayland), and the
  system libraries libfreetype6, libasound2 and libatomic1 (normally installed already).  The C++ runtime is built in.
  For older distributions, build from source on that system (SOURCE.txt).

The first time, Settings opens: under Folders and disks choose the firmware folder (and, if you like, the library folder
the panel's file browser shows - floppies, zips, CD and disk images, samples - and a folder to use as a SCSI hard disk), then
press "Apply folders and restart".  The SETTINGS key under REC VOL opens Settings again (in its own window; close it with its
close button).  Its Size menu (75-300 %, on the Displays line) scales it; dragging its corner resizes it freely.
It shows as an instrument "A-Series" by "A-Series": stereo out, five more stereo outputs for Multiple Audio Out, MIDI in and out.

Settings are shared by every instance and project: ~/A-Series/A-Series.settings (the sampler's EEPROMs and the
INTERNAL disk are kept next to it).

@COMMON@
Licences
  licenses/GPL-3.0.txt                 A-Series' licence, the GNU GPLv3 (it is also JUCE's and the VST3 SDK's, which
                                       these binaries link). You may copy, change and pass them on, also for money, under its
                                       terms; SOURCE.txt says where their source is
  NOTICE.md                            the third-party code included, and which licence below covers which part
  licenses/S-MU2000-BSD-3-Clause.txt   the SH7043 CPU and SWP30 code (S-MU2000)
  licenses/lunasvg-MIT.txt, licenses/plutovg-MIT.txt   the SVG renderer that draws the panel
  licenses/clap-juce-extensions.txt, licenses/CLAP.txt, licenses/clap-helpers.txt
                                       MIT licences of the CLAP wrapper and SDK linked into A-Series.clap

VST is a trademark of Steinberg Media Technologies GmbH.
