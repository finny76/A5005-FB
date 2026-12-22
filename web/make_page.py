#!/usr/bin/env python3
"""Builds the playable page: the A-Series panel page + the emulator (wasm inlined), one file that opens from disk.

    python3 web/make_page.py <panel.html> <out.html>

<panel.html> is the front-panel page that defines window.ASeries (window.A5005 before aseries_ui-m40, window.A4004 before a5005_ui-m30) (lcd.writeFrame, led, on("button"/"encoder"/"power"), power).
Run web/build_wasm.sh first.  The page contains no firmware; the user loads their own 0475mst1.pgm into it.
"""
import base64
import json
import pathlib
import sys

here = pathlib.Path(__file__).resolve().parent


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    panel = pathlib.Path(sys.argv[1]).read_text(encoding='utf-8')
    wasm = (here / 'aseries.wasm').read_bytes()
    vdisk = (here / 'aseries_vdisk.js').read_text(encoding='utf-8')
    core = (here / 'aseries_core.js').read_text(encoding='utf-8') + '\n' + vdisk   # the worker needs both
    glue = (here / 'aseries_web.js').read_text(encoding='utf-8')
    i = panel.lower().rfind('</body>')
    if i < 0:
        print('no </body> in the panel page')
        return 1
    # the core's source goes in as a JS string (the worker is built from it); "</script" must not appear inside the inline script
    core_lit = json.dumps(core).replace('</', '<\\/')
    inject = ('<script>\nconst A4000_WASM_B64="' + base64.b64encode(wasm).decode() + '";\n'
              'const A4000_CORE_SRC=' + core_lit + ';\n</script>\n'
              '<script>\n' + vdisk.replace('</script', '<\\/script') + '\n</script>\n'
              '<script>\n' + glue.replace('</script', '<\\/script') + '\n</script>\n')
    pathlib.Path(sys.argv[2]).write_text(panel[:i] + inject + panel[i:], encoding='utf-8')
    print(f'wrote {sys.argv[2]} ({len(panel) + len(inject)} bytes)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
