// Unit test for gui/wasm_jit.js — compiles real Xtensa LX106 machine code to
// WebAssembly binary modules and executes them on shared WebAssembly.Memory.
import assert from 'node:assert/strict';
import { createRequire } from 'node:module';

const require = createRequire(import.meta.url);
const { XtensaWasmJit } = require('../gui/wasm_jit.js');

// Layout in linear memory (4 pages = 256 KiB):
//   0x00000..0x0003F: info descriptor (12 x u32)
//   0x00100..0x0013F: C.a[0..15]
//   0x00140: C.pc
//   0x00144: C.sar
//   0x01000..0x18FFF: mem_dram (96 KiB)
//   0x20000..0x2FFFF: mem_iram (64 KiB)
const mem = new WebAssembly.Memory({ initial: 4 });
const u8 = new Uint8Array(mem.buffer);
const u32 = new Uint32Array(mem.buffer);

const INFO_PTR = 0x0000;
const REGS_PTR = 0x0100;
const PC_PTR   = 0x0140;
const SAR_PTR  = 0x0144;
const DRAM_PTR = 0x1000;
const IRAM_PTR = 0x20000;

const DRAM_BASE = 0x3FFE8000 >>> 0;
const IRAM_BASE = 0x40100000 >>> 0;

u32[(INFO_PTR >> 2) + 0] = REGS_PTR;
u32[(INFO_PTR >> 2) + 1] = PC_PTR;
u32[(INFO_PTR >> 2) + 2] = SAR_PTR;
u32[(INFO_PTR >> 2) + 3] = DRAM_PTR;
u32[(INFO_PTR >> 2) + 4] = IRAM_PTR;
u32[(INFO_PTR >> 2) + 5] = 0; // rom
u32[(INFO_PTR >> 2) + 6] = 0; // flash
u32[(INFO_PTR >> 2) + 7] = 0;
u32[(INFO_PTR >> 2) + 8] = 0;
u32[(INFO_PTR >> 2) + 9] = 1; // epoch
u32[(INFO_PTR >> 2) + 10] = 0; // icache_model = off
u32[(INFO_PTR >> 2) + 11] = 1; // enabled

const jit = new XtensaWasmJit(mem, INFO_PTR, { hotThreshold: 1 });
jit.enabled = true;

function emit16(buf, off, insn) {
  buf[off]     = insn & 0xFF;
  buf[off + 1] = (insn >>> 8) & 0xFF;
  return off + 2;
}
function emit24(buf, off, insn) {
  buf[off]     = insn & 0xFF;
  buf[off + 1] = (insn >>> 8) & 0xFF;
  buf[off + 2] = (insn >>> 16) & 0xFF;
  return off + 3;
}

// Helpers to encode Xtensa LX106 instructions:
const moviN = (s, imm) => 0xC | (((imm >> 4) & 7) << 4) | (s << 8) | ((imm & 0xF) << 12);
const addN  = (r, s, t) => 0xA | (t << 4) | (s << 8) | (r << 12);
const addiN = (r, s, imm) => 0xB | ((imm === -1 ? 0 : imm) << 4) | (s << 8) | (r << 12);
const s32iN = (t, s, imm4) => 0x9 | (t << 4) | (s << 8) | ((imm4 >> 2) << 12);
const l32iN = (t, s, imm4) => 0x8 | (t << 4) | (s << 8) | ((imm4 >> 2) << 12);
const bnezN = (s, off6) => 0xC | ((0xC | ((off6 >> 4) & 3)) << 4) | (s << 8) | ((off6 & 0xF) << 12);
const mull  = (r, s, t) => 0x0 | (t << 4) | (s << 8) | (r << 12) | (2 << 16) | (8 << 20);
const jOp   = (off18) => 0x6 | ((off18 & 0x3FFFF) << 6);

// ---- Test 1: ALU + DRAM store/load + BNEZ.N branch ----
// Program at IRAM_BASE + 0x100:
//   a2 = 10          (MOVI.N a2, 10)
//   a3 = 20          (MOVI.N a3, 20)
//   a4 = a2 + a3     (ADD.N a4, a2, a3) -> 30
//   a5 = a4 * a2     (MULL a5, a4, a2)  -> 300
//   *(DRAM_BASE+16) = a5  (S32I.N a5, a6, 16)
//   a7 = *(DRAM_BASE+16)  (L32I.N a7, a6, 16)
//   a2 = a2 - 1      (ADDI.N a2, a2, -1) -> 9
//   if (a2 != 0) goto pc+4+8 (BNEZ.N a2, 8)
let p = IRAM_PTR + 0x100;
const startPc = IRAM_BASE + 0x100;
u32[(REGS_PTR >> 2) + 6] = DRAM_BASE;
p = emit16(u8, p, moviN(2, 10));
p = emit16(u8, p, moviN(3, 20));
p = emit16(u8, p, addN(4, 2, 3));
p = emit24(u8, p, mull(5, 4, 2));
p = emit16(u8, p, s32iN(5, 6, 16));
p = emit16(u8, p, l32iN(7, 6, 16));
p = emit16(u8, p, addiN(2, 2, -1));
const branchPc = IRAM_BASE + (p - IRAM_PTR);
p = emit16(u8, p, bnezN(2, 8));

const ran1 = jit.exec(startPc, 64);
assert.equal(ran1, 8, 'should execute all 8 instructions in block');
assert.equal(u32[(REGS_PTR >> 2) + 4], 30, 'a4 = 10 + 20');
assert.equal(u32[(REGS_PTR >> 2) + 5], 300, 'a5 = 30 * 10');
assert.equal(u32[(DRAM_PTR + 16) >> 2], 300, 'DRAM[16] stored');
assert.equal(u32[(REGS_PTR >> 2) + 7], 300, 'a7 loaded back from DRAM[16]');
assert.equal(u32[(REGS_PTR >> 2) + 2], 9, 'a2 decremented to 9');
assert.equal(u32[PC_PTR >> 2], (branchPc + 4 + 8) >>> 0, 'BNEZ.N taken target');

// ---- Test 2: MMIO side-exit safety ----
// Program at IRAM_BASE + 0x200:
//   a8 = 7           (MOVI.N a8, 7)
//   a9 = *(0x60000300) (L32I.N a9, a10, 0) -> outside DRAM! Must side-exit at insn #1 (count=1)
let p2 = IRAM_PTR + 0x200;
const mmioPc = IRAM_BASE + 0x200;
u32[(REGS_PTR >> 2) + 10] = 0x60000300;
u32[(REGS_PTR >> 2) + 9] = 0xDEADBEEF;
p2 = emit16(u8, p2, moviN(8, 7));
p2 = emit16(u8, p2, l32iN(9, 10, 0));

const ran2 = jit.exec(mmioPc, 64);
assert.equal(ran2, 1, 'should side-exit right before MMIO load');
assert.equal(u32[(REGS_PTR >> 2) + 8], 7, 'first insn before side-exit committed');
assert.equal(u32[(REGS_PTR >> 2) + 9], 0xDEADBEEF, 'MMIO load did not touch a9');
assert.equal(u32[PC_PTR >> 2], (mmioPc + 2) >>> 0, 'PC points at MMIO load for C interpreter');
assert.equal(jit.stats.sideExits, 1, 'sideExit counter incremented');

// ---- Test 3: Epoch invalidation (self-modifying IRAM) ----
// Overwrite MOVI.N a8, 7 -> MOVI.N a8, 42 and bump epoch
emit16(u8, IRAM_PTR + 0x200, moviN(8, 42));
u32[(INFO_PTR >> 2) + 9] = 2; // bump epoch
const ran3 = jit.exec(mmioPc, 64);
assert.equal(ran3, 1);
assert.equal(u32[(REGS_PTR >> 2) + 8], 42, 'recompiled block reflects updated IRAM');

// ---- Test 4: Tight loop via J ----
// IRAM_BASE + 0x300: ADDI.N a11, a11, 1; J -6 (jumps back to self)
let p4 = IRAM_PTR + 0x300;
const loopPc = IRAM_BASE + 0x300;
u32[(REGS_PTR >> 2) + 11] = 0;
p4 = emit16(u8, p4, addiN(11, 11, 1));
p4 = emit24(u8, p4, jOp(-6)); // pc=(loopPc+2), target = (loopPc+2)+4-6 = loopPc
// With multi-block chaining, budget=16 chains 8 iterations (16 insns) in one exec() call!
for (let i = 0; i < 25; i++) {
  assert.equal(jit.exec(loopPc, 16), 16);
  assert.equal(u32[PC_PTR >> 2], loopPc);
}
assert.equal(u32[(REGS_PTR >> 2) + 11], 200, '200 chained loop iterations via compiled WASM block');


// ---- Test 5: Mode 3 Superblock (in-WASM loop + WebAssembly.Table + MUL16U/MUL16S/SEXT) ----
// Build a tight 2-block loop at IRAM_BASE + 0x400:
//   L0 (0x400): MUL16S a4, a2, a3   (op0=0, op1=1, op2=13)
//               ADD.N  a5, a5, a4   (accumulate)
//               ADDI.N a2, a2, -1   (counter--)
//               BNEZ.N a2, +2       (if a2 != 0, branch to L1 at +4+2) -- wait, backwards branch uses BNEZ
//   Better: L0 (0x400): MUL16S a4, a2, a3 (3B)
//                       ADD.N  a5, a5, a4 (2B)
//                       ADDI.N a2, a2, -1 (2B)
//                       BNEZ   a2, -11    (3B: pc=0x407, target=0x407+4-11=0x400!)
//   L1 (0x40A): SEXT   a6, a5, 7         (3B: op0=0, op1=3, op2=2, r=6, s=5, t=7 -> sign-extend 15 bits)
//               MUL16U a7, a3, a3        (3B: op0=0, op1=1, op2=12, r=7, s=3, t=3)
//               RET.N                    (2B)
const mul16s = (r, s, t) => (0) | (t << 4) | (s << 8) | (r << 12) | (1 << 16) | (13 << 20);
const mul16u = (r, s, t) => (0) | (t << 4) | (s << 8) | (r << 12) | (1 << 16) | (12 << 20);
const sextOp = (r, s, t) => (0) | (t << 4) | (s << 8) | (r << 12) | (3 << 16) | (2 << 20);
const bnez   = (s, imm12) => (6) | (5 << 4) | (s << 8) | ((imm12 & 0xFFF) << 12); // n=1, m=1 -> t=5
const retN   = () => (13) | (0 << 4) | (0 << 8) | (15 << 12);

const TAG_PTR = 0x18000;
const FN_PTR  = 0x1C000;
u32[(INFO_PTR >> 2) + 12] = TAG_PTR;
u32[(INFO_PTR >> 2) + 13] = FN_PTR;
u32[(INFO_PTR >> 2) + 14] = 4095; // WJIT_CACHE_MASK

const table = new WebAssembly.Table({ initial: 4, element: 'anyfunc' });
const jit3 = new XtensaWasmJit(mem, INFO_PTR, { wasmTable: table, hotThreshold: 1 });
jit3.setMode(3);

let p5 = IRAM_PTR + 0x400;
const sbPc = IRAM_BASE + 0x400;
p5 = emit24(u8, p5, mul16s(4, 2, 3));
p5 = emit16(u8, p5, addN(5, 5, 4));
p5 = emit16(u8, p5, addiN(2, 2, 0)); // imm=0 -> -1
p5 = emit24(u8, p5, bnez(2, -11));   // pc=0x407, 0x407+4-11 = 0x400
p5 = emit24(u8, p5, sextOp(6, 5, 7)); // sign-extend 15 bits (t+8=15)
p5 = emit24(u8, p5, mul16u(7, 3, 3));
p5 = emit16(u8, p5, retN());

u32[(REGS_PTR >> 2) + 0] = 0x40001234; // return address
u32[(REGS_PTR >> 2) + 2] = 100;        // loop 100 times
u32[(REGS_PTR >> 2) + 3] = 0xFFFE;     // -2 as int16, 65534 as uint16
u32[(REGS_PTR >> 2) + 5] = 0;          // accumulator

// First call compiles & installs superblock into WebAssembly.Table and executes
const ran5 = jit3.exec(sbPc, 1000);
assert.equal(ran5, 100 * 4 + 3, 'superblock ran entire 100-iter loop + epilogue in one call');
// sum_{k=1..100} (k * -2) = -10100
assert.equal(u32[(REGS_PTR >> 2) + 5] | 0, -10100, 'MUL16S loop accumulator exact');
assert.equal(u32[(REGS_PTR >> 2) + 6] | 0, -10100, 'SEXT 15-bit preserves -10100');
assert.equal(u32[(REGS_PTR >> 2) + 7] >>> 0, (65534 * 65534) >>> 0, 'MUL16U unsigned 16x16 exact');
assert.equal(u32[PC_PTR >> 2], 0x40001234, 'RET.N returned to a0');

// Verify WebAssembly.Table slot was populated and directly callable
const slotIdx = (sbPc >>> 1) & 4095;
assert.equal(u32[(TAG_PTR >> 2) + slotIdx], sbPc >>> 0, 'C tag table populated');
const fnSlot = u32[(FN_PTR >> 2) + slotIdx];
assert.ok(fnSlot >= 4, 'WebAssembly.Table slot allocated');
const directFn = table.get(fnSlot);
assert.equal(typeof directFn, 'function', 'table slot holds exported WASM function');

// Re-run directly via table function (zero JS dispatch!)
u32[(REGS_PTR >> 2) + 2] = 50;
u32[(REGS_PTR >> 2) + 5] = 0;
const ranDirect = directFn(REGS_PTR, PC_PTR, SAR_PTR, DRAM_PTR, 1000);
assert.equal(ranDirect, 50 * 4 + 3, 'direct table.get() superblock call exact');
assert.equal(u32[(REGS_PTR >> 2) + 5] | 0, -2550, 'direct table.get() MUL16S sum exact');


// ---- Test 6: Mode 3 Leaf CALL0 Inlining (caller loop calling a leaf function) ----
// Leaf function at IRAM_BASE + 0x540 (must be 4-byte aligned for CALL0):
//   ADD.N a3, a3, a2    (2B)
//   ADD.N a3, a3, a2    (2B)  -> a3 += 2 * a2
//   RET.N               (2B)
// Caller loop at IRAM_BASE + 0x500:
//   CALL0 +0x40 (pc=0x500 -> target=(0x500&~3)+(0x0F<<2)+4 = 0x540!) (3B)
//   ADDI.N a2, a2, -1   (2B, pc=0x503)
//   BNEZ   a2, -9       (3B, pc=0x505 -> target=0x505+4-9 = 0x500)
//   RET.N               (2B, pc=0x508)
const call0Op = (imm18) => (5) | ((imm18 & 0x3FFFF) << 6);

let pLeaf = IRAM_PTR + 0x540;
pLeaf = emit16(u8, pLeaf, addN(3, 3, 2));
pLeaf = emit16(u8, pLeaf, addN(3, 3, 2));
pLeaf = emit16(u8, pLeaf, retN());

let pCaller = IRAM_PTR + 0x500;
const callerPc = IRAM_BASE + 0x500;
// target = ((pc & ~3) + (imm18 << 2) + 4) => (0x540 - 0x500 - 4) >> 2 = 0x3C >> 2 = 15
pCaller = emit24(u8, pCaller, call0Op(15));
pCaller = emit16(u8, pCaller, addiN(2, 2, 0)); // a2 -= 1
pCaller = emit24(u8, pCaller, bnez(2, -9));    // loop to 0x500
pCaller = emit16(u8, pCaller, retN());

u32[(REGS_PTR >> 2) + 2] = 10; // 10 iterations
u32[(REGS_PTR >> 2) + 3] = 0;  // accumulator
// Each iteration executes: CALL0 (1) + leaf (3) + ADDI.N (1) + BNEZ (1) = 6 insns; plus final RET.N (1) = 61 insns!
const ran6 = jit3.exec(callerPc, 500);
assert.equal(ran6, 10 * 6 + 1, 'caller loop + 10 inlined leaf CALL0s executed in one superblock call');
// sum_{k=1..10} (2*k) = 110
assert.equal(u32[(REGS_PTR >> 2) + 3], 110, 'inlined leaf CALL0 computed exact sum 110');
assert.equal(u32[(REGS_PTR >> 2) + 0], (callerPc + 3) >>> 0, 'a0 holds exact CALL0 return address');

console.log('wasm_jit_test.mjs PASSED:', { mode1: jit.stats, mode3: jit3.stats, tableSlot: fnSlot });


