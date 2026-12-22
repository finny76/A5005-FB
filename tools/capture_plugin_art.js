// Captures the A-Series panel page's artwork for the plug-in: panel.svg (static: styles inlined, the moving / lighting parts taken
// out), pot_master.svg / pot_rec.svg (the two knobs, drawn turned by the plug-in), knob_strip.png (the encoders' 16 frames).
//   node capture_plugin_art.js PAGE.html OUT_DIR [A5005|A4004]
// A4004 (the blue panel, the plug-in's art when Settings selects the A4004) writes the same files with _a4004 before the extension.
const { chromium } = require('playwright'); const fs = require('fs');
(async () => {
  const [page_html, out, model = 'A5005'] = process.argv.slice(2);
  const sfx = model === 'A4004' ? '_a4004' : '';
  const b = await chromium.launch(); const p = await b.newPage({ viewport: { width: 1600, height: 500 } });
  await p.goto('file://' + page_html); await p.waitForTimeout(600);
  await p.evaluate((m) => { const s = document.getElementById('sModel'); s.value = m; s.dispatchEvent(new Event('change')); }, model);
  await p.waitForTimeout(300);
  const r = await p.evaluate((m5) => {
    const svg = document.getElementById('panel');
    const props = ['fill', 'fill-opacity', 'fill-rule', 'stroke', 'stroke-width', 'stroke-opacity', 'stroke-linecap', 'stroke-linejoin', 'stroke-miterlimit',
                   'stroke-dasharray', 'opacity', 'font-family', 'font-size', 'font-weight', 'text-anchor', 'stop-color', 'stop-opacity', 'clip-path', 'mask'];
    const strip = (m5 && document.querySelector('#knob-strip-rs')) || document.querySelector('#knob-strip');
    const stripHref = strip.getAttribute('href');
    // the knobs that turn: the groups rotGroup made (around path569 / path527)
    const potG = id => document.getElementById(id).parentNode;
    const pots = { master: potG('path569'), rec: potG('path527') };
    const inline = root => root.querySelectorAll('*').forEach(e => {
      if (['defs', 'linearGradient', 'radialGradient', 'stop', 'pattern', 'clipPath', 'mask', 'image', 'filter'].includes(e.tagName) || e.closest('defs')) {
        if (e.tagName === 'stop') { const cs = getComputedStyle(e); e.setAttribute('stop-color', cs.stopColor); e.setAttribute('stop-opacity', cs.stopOpacity); e.removeAttribute('style'); }
        return;
      }
      const cs = getComputedStyle(e);
      if (cs.display === 'none' || cs.visibility === 'hidden') { e.setAttribute('data-gone', '1'); return; }
      for (const k of props) { let v = cs.getPropertyValue(k); if (!v) continue; v = v.replace(/url\("?([^")]*)"?\)/, (m, u) => 'url(' + u.replace(/^.*#/, '#') + ')'); if (v === 'none' && (k === 'clip-path' || k === 'mask')) continue; e.setAttribute(k, v); }
      e.removeAttribute('style'); e.removeAttribute('class');
    });
    // the live parts: LEDs, presses, hit areas, encoder bodies and marks (drawn by the plug-in)
    svg.querySelectorAll('.led, .kbody, .encmark, .hit, .press').forEach(e => e.remove());
    inline(svg);
    svg.querySelectorAll('[data-gone]').forEach(e => e.remove());
    svg.querySelectorAll('text').forEach(e => e.remove());   // the browser keys' VIEW / SELECT: drawn by the plug-in (no font needed)
    const potSvg = {};
    for (const k in pots) { const g = pots[k]; g.removeAttribute('transform'); potSvg[k] = g.outerHTML; g.remove(); }   // unturned (0 degrees): the plug-in turns them
    svg.querySelectorAll('rect,circle').forEach(e => { if ((e.getAttribute('fill') || '').startsWith('rgba(0, 0, 0, 0)')) e.remove(); });
    // borderless in the plug-in: the viewBox is the plate itself (no margin, no dark outline), its corners square
    svg.setAttribute('viewBox', '108.42 161.36 554.93 114.27');
    svg.querySelectorAll('rect[rx]').forEach(e => { if (+e.getAttribute('width') > 500) e.removeAttribute('rx'); });
    svg.querySelectorAll('path[stroke="rgb(74, 68, 70)"]').forEach(e => e.setAttribute('stroke', 'none'));
    return { svg: svg.outerHTML, pots: potSvg, stripHref, vb: svg.getAttribute('viewBox') };
  }, model === 'A5005');
  fs.mkdirSync(out, { recursive: true });
  const head = '<?xml version="1.0" encoding="UTF-8"?>\n';
  fs.writeFileSync(out + '/panel' + sfx + '.svg', head + r.svg.replace('<svg id="panel"', '<svg id="panel" xmlns:xlink="http://www.w3.org/1999/xlink"'));
  // each knob with the paint servers it uses (its gradients) from the panel's <defs>
  const defsOf = g => [...new Set([...g.matchAll(/url\(#([\w-]+)\)/g)].map(m => m[1]))]
    .map(id => (r.svg.match(new RegExp('<(\\w+)[^>]*\\bid="' + id + '"[\\s\\S]*?</\\1>')) || [''])[0]).join('');
  for (const k in r.pots) fs.writeFileSync(out + '/pot_' + k + sfx + '.svg', head + '<svg xmlns="http://www.w3.org/2000/svg" viewBox="' + r.vb + '"><defs>' + defsOf(r.pots[k]) + '</defs>' + r.pots[k] + '</svg>');
  fs.writeFileSync(out + '/knob_strip' + sfx + '.png', Buffer.from(r.stripHref.split(',')[1], 'base64'));
  console.log('viewBox', r.vb, 'svg', r.svg.length, 'bytes');
  await b.close();
})();
