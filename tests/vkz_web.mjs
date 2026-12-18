// Node check of the browser build: node tests/vkz_web.mjs build/site [capture.bin nch rate]
// Round-trips raw <-> VKZ1 and VKZ1 <-> VCD through vkz.js + vkz_api.js and compares with the input.
import { createRequire } from 'module';
import { readFileSync } from 'fs';
import assert from 'assert';
const dir = process.argv[2] || 'build/site';
const require = createRequire(import.meta.url);
globalThis.createVkz = require(process.cwd() + '/' + dir + '/vkz.js');
require(process.cwd() + '/' + dir + '/vkz_api.js');
const vkz = await VKZ.load();

// synthetic 3-channel capture: SPI-like bursts between idle gaps (24000 samples)
const nblocks = 3000, N = 3, raw = new Uint8Array(nblocks * N);
for (let b = 0; b < nblocks; b++) if (b % 100 < 12) { raw[b * N] = 0xAA; raw[b * N + 1] = b & 1 ? 0xF0 : 0x3C; raw[b * N + 2] = 0xFF; }
for (const [layout, chunk] of [[8, 0], [8, 64], [8, 4096], [16, 4096], [0, 0], [0, 64], [64, 128]]) {
  const z = vkz.encodeRaw(raw, N, 1000000, { ids: [6, 7, 8], chunk, layout });
  const d = vkz.decodeRaw(z);
  assert.equal(d.nch, N); assert.equal(d.rate, 1000000);
  assert.deepEqual(d.raw, raw, 'raw round trip, layout ' + layout + ' chunk ' + chunk);
  console.log(`raw -> vkz layout=${layout} chunk=${chunk}: ${raw.length} -> ${z.length} B, lossless`);
}
const z = vkz.encodeRaw(raw, N, 1000000, { ids: [6, 7, 8] });
const vcd = vkz.toVcd(z);
assert(vcd.includes('$var wire 1 ! GPIO6 $end'));
const z2 = vkz.fromVcd(vcd, { rate: 1000000 });
assert.deepEqual(vkz.decodeRaw(z2).raw, raw, 'vkz -> vcd -> vkz');
const z3 = vkz.fromVcd(vcd);   // rate derived from timestamps
assert.deepEqual(vkz.decodeRaw(z3).raw, raw, 'auto rate');
console.log('vkz -> vcd -> vkz lossless (explicit and derived rate); vcd bytes', vcd.length);
assert.throws(() => vkz.decodeRaw(new Uint8Array([1, 2, 3])), /VKZ1/);
{   // Saleae CSV import: 24 MHz grid, times rounded to 1 ns, rate detected
  let csv = 'Time [s],Channel 0,Channel 1\n', a = 0, b = 1; const fr = [];
  for (let f = 0; f < 4000; f += 1 + (f * 7) % 5) { a ^= f % 3 === 0 ? 1 : 0; b ^= f % 11 === 0 ? 1 : 0; fr.push([f, a, b]); csv += (Math.round(f / 24e6 * 1e9) / 1e9).toFixed(9) + ',' + a + ',' + b + '\n'; }
  const zz = vkz.fromCsv(csv), dd = vkz.decodeRaw(zz);
  assert.equal(dd.rate, 24000000); assert.equal(dd.nch, 2);
  let cur = [0, 0], k = 0;
  for (let f = 0; f <= fr[fr.length - 1][0]; f++) { while (k < fr.length && fr[k][0] <= f) { cur = [fr[k][1], fr[k][2]]; k++; } for (let c = 0; c < 2; c++) assert.equal(dd.raw[(f >> 3) * 2 + c] >> (f & 7) & 1, cur[c], `csv f=${f} c=${c}`); }
  console.log('saleae csv -> vkz OK, rate detected', dd.rate);
}
if (process.argv[3]) {   // optional real capture
  const cap = new Uint8Array(readFileSync(process.argv[3])), n = +process.argv[4], rate = +process.argv[5];
  const zc = vkz.encodeRaw(cap, n, rate);
  assert.deepEqual(vkz.decodeRaw(zc).raw, cap);
  console.log(`capture ${cap.length} -> ${zc.length} B in wasm`);
}
console.log('OK');
