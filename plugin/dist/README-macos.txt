A-Series @VERSION@ - AU, VST3 and CLAP instrument for macOS (Apple silicon and Intel)
=====================================================================================

An emulator of the Yamaha A4000 / A5000 sampler as a plug-in instrument: it runs the sampler's own firmware, with the front
panel filling the plug-in's window.

Project page (source, updates, issues): @PROJECT@

No Yamaha code or data is included. You need the firmware files:
  - 0475mst1.pgm (the A4000, and the A5000's master), and 0475slv1.pgm for the A5000 (its slave processor).
  Decoded .bin images of them work too.

Install (any of the formats)
  1. AU:    copy A-Series.component  to  ~/Library/Audio/Plug-Ins/Components/
     VST3:  copy A-Series.vst3       to  ~/Library/Audio/Plug-Ins/VST3/
     CLAP:  copy A-Series.clap       to  ~/Library/Audio/Plug-Ins/CLAP/
  2. The plug-ins are signed ad hoc, not notarised, so macOS blocks them after a download.  Clear that once in Terminal,
     for the ones you copied:
       xattr -dr com.apple.quarantine ~/Library/Audio/Plug-Ins/Components/A-Series.component
       xattr -dr com.apple.quarantine ~/Library/Audio/Plug-Ins/VST3/A-Series.vst3
       xattr -dr com.apple.quarantine ~/Library/Audio/Plug-Ins/CLAP/A-Series.clap
  3. Rescan plug-ins in your host (for Logic and GarageBand, logging out and in is the sure way).

Requirements: macOS 11 or newer.

The first time, Settings opens: under Folders and disks choose the firmware folder (and, if you like, the library folder
the panel's file browser shows - floppies, zips, CD and disk images, samples - and a folder to use as a SCSI hard disk), then
press "Apply folders and restart".  The SETTINGS key under REC VOL opens Settings again (in its own window; close it with its
close button).  Its Size menu (75-300 %, on the Displays line) scales it; dragging its corner resizes it freely.
It shows as an instrument "A-Series" by "A-Series": stereo out, five more stereo outputs for Multiple Audio Out, MIDI in and out.

Settings are shared by every instance and project: ~/Library/Application Support/A-Series/A-Series.settings (the sampler's EEPROMs and the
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
