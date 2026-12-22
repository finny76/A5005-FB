# lunasvg 3.5.0 + plutovg (vendored)

* Source: https://github.com/sammycage/lunasvg, tag v3.5.0 (commit 83c58df), with its plutovg submodule.
* Licence: MIT (`LICENSE`, `plutovg/LICENSE`). plutovg contains public-domain stb headers and FreeType-derived
  rasteriser code under the FreeType licence (`plutovg/source/FTL.TXT`).
* Used by the native panel window (`src/native_panel.cpp`) to draw the panel's SVG. Unmodified: only `include/`,
  `source/` and plutovg's `include/` and `source/` are kept.

Credit required by the FreeType licence: portions of this software are copyright © The FreeType Project
(www.freetype.org). All rights reserved.
