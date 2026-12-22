// node tests/vdisk_test.js: the FAT images web/aseries_vdisk.js makes hold the file, byte for byte, where a FAT reader expects it.
"use strict";
const assert = require("assert"), V = require("../web/aseries_vdisk.js");
const file = new Uint8Array(200000).map((_, i) => (i * 13) & 255);
function readFat(img) {                                           // a minimal FAT12/16 reader: root directory, first file, its cluster chain
  const v = new DataView(img.buffer, img.byteOffset), bps = v.getUint16(11, true), spc = v.getUint8(13), res = v.getUint16(14, true);
  const nf = v.getUint8(16), re = v.getUint16(17, true), fs = v.getUint16(22, true), total = v.getUint16(19, true) || v.getUint32(32, true);
  const root = (res + nf * fs) * bps, data = root + re * 32, clusters = Math.floor((total - res - nf * fs - re * 32 / bps) / spc), fat16 = clusters >= 4085;
  let e = root; while (img[e + 11] & 0x08) e += 32;                 // skip the volume label
  const size = v.getUint32(e + 28, true), out = new Uint8Array(size);
  let c = v.getUint16(e + 26, true), o = 0;
  while (o < size) {
    const off = data + (c - 2) * spc * bps, n = Math.min(spc * bps, size - o);
    out.set(img.subarray(off, off + n), o); o += n;
    const fo = res * bps;
    c = fat16 ? v.getUint16(fo + c * 2, true) : ((c & 1) ? v.getUint16(fo + (c * 3 >> 1), true) >> 4 : v.getUint16(fo + (c * 3 >> 1), true) & 0xFFF);
  }
  return { name: String.fromCharCode(...img.subarray(e, e + 11)), out, fat16 };
}
const fl = V.fat12Floppy("Sample One.wav", file, "TEST");
let r = readFat(fl);
assert.strictEqual(fl.length, 1474560); assert.strictEqual(r.name, "SAMPLE~1WAV"); assert.ok(!r.fat16); assert.deepStrictEqual(r.out, file);
const blob = { size: file.length, readSync: (o, n) => file.slice(o, o + n) };
const vol = V.fat16Volume("loop.aif", blob, "TEST"), img = new Uint8Array(vol.size);
vol.read(0, img);
r = readFat(img);
assert.ok(r.fat16); assert.strictEqual(r.name, "LOOP    AIF"); assert.deepStrictEqual(r.out, file);
const part = new Uint8Array(1000); vol.read(img.length - 500, part); assert.ok(part.every((b) => b === 0));
assert.strictEqual(V.kind("a.img", 1474560), "floppy"); assert.strictEqual(V.kind("cd.iso", 2048 * 10), "cdrom");
assert.strictEqual(V.kind("hd.hds", 64 << 20), "disk"); assert.strictEqual(V.kind("kick.wav", 5000), "file");
// a zip (one stored, one deflated entry, in a folder with YAMAHA.SYM) becomes a floppy holding both under their 8.3 names
function zip(entries) {
  const zlib = require("zlib"), parts = [], dir = []; let off = 0;
  for (const e of entries) {
    const name = Buffer.from(e.path), body = e.deflate ? zlib.deflateRawSync(e.data) : Buffer.from(e.data);
    const h = Buffer.alloc(30); h.writeUInt32LE(0x04034B50, 0); h.writeUInt16LE(e.deflate ? 8 : 0, 8); h.writeUInt32LE(body.length, 18); h.writeUInt32LE(e.data.length, 22); h.writeUInt16LE(name.length, 26);
    const c = Buffer.alloc(46); c.writeUInt32LE(0x02014B50, 0); c.writeUInt16LE(e.deflate ? 8 : 0, 10); c.writeUInt32LE(body.length, 20); c.writeUInt32LE(e.data.length, 24); c.writeUInt16LE(name.length, 28); c.writeUInt32LE(off, 42);
    parts.push(h, name, body); dir.push(c, name); off += 30 + name.length + body.length;
  }
  const d = Buffer.concat(dir), end = Buffer.alloc(22); end.writeUInt32LE(0x06054B50, 0); end.writeUInt16LE(entries.length, 8); end.writeUInt16LE(entries.length, 10); end.writeUInt32LE(d.length, 12); end.writeUInt32LE(off, 16);
  return new Uint8Array(Buffer.concat([...parts, d, end]));
}
const sym = new Uint8Array(100); sym.set(Buffer.from("My Volume"), 1);
V.fromZip(zip([{ path: "set/YAMAHA.SYM", data: sym }, { path: "set/SMP_0001.003", data: file, deflate: true }, { path: "other/skip.txt", data: new Uint8Array(3) }]), "set.zip").then((z) => {
  assert.strictEqual(z.kind, "floppy"); assert.strictEqual(z.count, 2); assert.strictEqual(z.label, "My Volume");
  const v = new DataView(z.image.buffer), root = (1 + 2 * 9) * 512;
  assert.strictEqual(String.fromCharCode(...z.image.subarray(root + 64, root + 75)), "SMP_0001003");
  const c = v.getUint16(root + 64 + 26, true), at = (33 + c - 2) * 512;
  assert.deepStrictEqual(z.image.subarray(at, at + file.length), file);
  console.log("vdisk ok");
});
