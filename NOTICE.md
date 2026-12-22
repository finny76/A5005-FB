# Notices

A-Series is free software: you can redistribute it and/or modify it under the terms of the GNU General Public License
as published by the Free Software Foundation, version 3 ([LICENSE](LICENSE)). It is distributed in the hope that it
will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A
PARTICULAR PURPOSE. See the GNU General Public License for more details.

Copyright (C) 2026 the A-Series authors.

## Third-party code

These parts keep their own licences; every one of them allows its use in a GPLv3 program. Keep this file with source
and binary releases.

| Part | Where | Licence |
|---|---|---|
| S-MU2000: the SH7043 CPU and its peripherals, the SWP30 core (portions from MAME) | `third_party/s-mu2000/` | BSD 3-Clause ([its LICENSE](third_party/s-mu2000/LICENSE)) |
| The LCD model, WebSocket server, MIDI ports and audio output, from RS7007 | `src/rs7000lcd/`, `src/rs7000swp/` | GNU GPLv3 |
| lunasvg and plutovg (the plug-in's panel drawing) | `third_party/lunasvg/` | MIT (in that folder) |
| JUCE 7 (plug-ins only; downloaded by the build) | | GNU GPLv3 |
| Steinberg VST3 SDK (the VST3 plug-in; comes with JUCE) | | GNU GPLv3 |
| clap-juce-extensions, CLAP, clap-helpers (the CLAP plug-in; downloaded by the build) | | MIT |
| MinGW-w64 runtime (Windows builds; linked in) | | Its own permissive terms (shipped with the Windows plug-ins) |

The plug-in release zips carry each of these licence texts in their `licenses` folder.

## Not part of this project

Yamaha's firmware, and any sample, disk or settings data, are not part of this project and are not covered by its
licence. None of it is included in this repository or its releases.

Yamaha, A4000 and A5000 are trademarks of Yamaha Corporation. This project is not affiliated with or endorsed by Yamaha.
VST is a trademark of Steinberg Media Technologies GmbH.
