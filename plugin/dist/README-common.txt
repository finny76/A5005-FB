From the top:
  Displays        the LCD's and the File Browser's Contrast, Hue and INV (Reset: the defaults); a project keeps them.
  Machine         Select A4004 / A5005: the A4000 with the A4004's blue panel, or the A5000 (needs 0475slv1.pgm too) with the
                  A5005's black one; and the sample memory.  Either restarts the sampler.
  Floppy Manager  Insert floppy image... (from anywhere; it is also listed in the file browser's RECENT from then on),
                  Eject, Clear library (empties RECENT again; the files stay).
  Options         write changes back into floppy image files (hard-disk images always keep them); fast boot; fast loading (loading from disks, and the editor's
                  transfers, run as fast as your computer allows, with the sound paused meanwhile).
                  Multiple Audio Out: Disable / Enable.  Enable fits the AIEB1 I/O expansion board: samples whose Output is
                  AsgnOut 1&2, 3&4, 5&6 or DIG&OPT then come out on the plug-in's outputs 2-5 (AS1-AS2, AS3-AS4, AS5-AS6,
                  Digital Out), and AsgnOut L&R (the sampler's own ASSIGNABLE OUT L/R jacks) on output 6, instead of the main
                  output, at the main output's level and without MASTER VOLUME, as on the sampler.  It works at once, no
                  restart.  Switch those outputs on in your host's routing (most hosts start them disabled).  While it is off,
                  AsgnOut L&R is mixed into the main output and the board's outputs are silent.  A project keeps the choice,
                  and it is the default for new instances.
  Folders and disks
                  the firmware folder; the library folder (the file browser's FILES; INTERNAL's backups go there); a folder
                  as a SCSI drive (id 2, 3, 5 or 6; a folder the A4000 formats stays formatted: it gets "A4000 DISK.txt");
                  New disk: the size of a new INTERNAL (Auto = 256 MB, 1 GB at most) and of the folder drive (Auto = its
                  files + 256 MB, up to 2 GB; held in memory, so it takes that much RAM); INTERNAL: where it is, Back up,
                  New INTERNAL... (backed up, then made again empty).
  Reset Emulator  restarts the sampler; under it, "A-Series on GitHub" (the project page) and the format and version of
                  this instance (e.g. "A-Series VST3 0.7.5").  The folder drive goes back into its folder by itself, 3 s
                  after the A4000's last write to it.
A project keeps the volume knobs, the window's size, the floppy (or the zip it came from), the hard-disk and CD images that were
in, and its INTERNAL.

Disks.  Everything the sampler saves to a SCSI disk of the plug-in is kept:
  SCSI 0  a hard-disk image from the library: the A4000's writes go into the file at once.
  SCSI 1  INTERNAL: the plug-in's own hard disk, always there, next to the settings file as INTERNAL.hds (a second instance open at
          the same time has INTERNAL 2.hds, and so on; a project keeps its own).  Made the first time in the A4000's format,
          ready to save to: DISK, F5, knob 1 to 1, knob 2 MOUNT on.  Back up INTERNAL copies it into the library folder
          ("INTERNAL 2026-11-19 1432.hds"), which loads from there as a hard disk on SCSI 0.
  SCSI 2  (or 3, 5, 6) the folder drive.
  SCSI 4  a CD-ROM image from the library (read only), beside a hard disk on SCSI 0.

The panel: click the keys; drag or scroll on the five encoders (a click pushes one); drag MASTER VOL / REC VOL.
Audio input: the plug-in has an optional stereo "Audio In" (turn it on in the host: a side-chain or input selector).  It is the unit's
A/D converter, so the REC pages record from it; REC VOL is its gain (unity at 12 o'clock).  Hosts that only route audio to effects
(Ableton Live, Logic, FL Studio ...) get "A-Series FX": the same plug-in listed as an effect, with its input on.  On the unit, PLAY-ADInput
(ADInput on) mixes the input into its outputs and effects.
MIDI learn: right-click an encoder, then turn a relative MIDI encoder back and forth (it takes the first controller that sends -1 / +1;
an encoder that had it loses it).  Right-click again cancels; shift + right-click forgets the assignment.
Computer keys: 1-6 F1-F6, C / A / S COMMAND / ASSIGNABLE / AUDITION, P / E / R / D / U PLAY / EDIT / REC / DISK / UTILITY,
arrows and Enter for the file browser.  It has two pages (VIEW):
  FILES   the library folder and its subfolders (.. goes up; RECENT: floppies inserted from anywhere), each file tagged FD (floppy
          image), ZIP, CD, HD (hard-disk image), WAV / AIF / FILE.  The footer says what SELECT will do: -> FLOPPY, -> HARD DISK,
          -> CD-ROM.  A zip of sampler files (or a WAV, or any other file) goes in as a floppy when it fits on one - the
          sampler's saves to it go to NAME.img beside the zip - or else as a hard disk NAME.hds made beside it, on SCSI 0.  The zip
          itself is never changed; from then on it loads from NAME.img / NAME.hds.  * marks what is in; SELECT on it takes it out.
  DRIVES  what is in the floppy drive and on each SCSI id; SELECT ejects or unmounts, Back up INTERNAL copies INTERNAL into the
          library, the folder drive's line writes it back now.
The window keeps the panel's proportions when resized (900 to 3200 pixels wide).

The EDITOR rocker (top right) opens the editor in its own resizable window: press "Read memory", pick a program, drag samples or
banks onto the keyboard map (or WAV / AIFF files from your computer), drag a zone or its edges to map it, and edit every sample
parameter and the program's settings and effects in the tabs.  Its Size menu (75-300 %) scales it; it also grows and shrinks with the
panel.  Close it with its close button or the rocker.
