//! Machine code: where an address follows in x86 code, and the contexts that predict
//! x86 and ARM64 code for the mixing model. (`code.h`, `mix_code.inc`)

/// Opcodes that are often followed by a ModRM byte and an address. 1: one-byte opcodes,
/// 2: after 0x0f.
pub(crate) static ADDRESS: [u8; 256] = {
    const ONE: [u8; 23] =
        [0x03, 0x0b, 0x23, 0x2b, 0x33, 0x38, 0x39, 0x3a, 0x3b, 0x63, 0x80, 0x81, 0x83, 0x85, 0x88, 0x89, 0x8a, 0x8b, 0x8d, 0xc6, 0xc7, 0xf6, 0xff];
    const TWO: [u8; 25] =
        [0x10, 0x11, 0x12, 0x16, 0x28, 0x29, 0x2e, 0x2f, 0x54, 0x57, 0x58, 0x59, 0x5c, 0x5e, 0x6e, 0x6f, 0x7f, 0xaf, 0xb1, 0xb6, 0xb7, 0xbe, 0xbf, 0xc1, 0xef];
    let mut op = [0; 256];
    let mut i = 0;
    while i < ONE.len() {
        op[ONE[i] as usize] |= 1;
        i += 1;
    }
    i = 0;
    while i < TWO.len() {
        op[TWO[i] as usize] |= 2;
        i += 1;
    }
    op
};
/// Is the ModRM byte `x`, which comes after `q` and `p`, followed by an address (in 64-bit
/// code)?
#[inline(always)]
pub(crate) fn has_address(q: u8, p: u8, x: u8) -> bool {
    x & 0xc7 == 5 && ADDRESS[p as usize] & (if q == 0x0f { 3 } else { 1 }) != 0
}

// ---------- a light x86 parser ----------
// It does not know all instructions; after a mistake it is soon back on track.

const MODRM: u8 = 128;
/// 4 bytes, or 2 after the prefix 0x66.
const OPERAND: u8 = 5;
/// What follows an opcode: `MODRM`, and the number of bytes at the end.
static ONE: [u8; 256] = {
    let mut t = [0; 256];
    let mut i = 0;
    while i < 256 {
        t[i] = match i {
            0..0x40 => match i & 7 {
                0..4 => MODRM,
                4 => 1,
                5 => OPERAND,
                _ => 0,
            },
            0x62 | 0x63 | 0x84..0x90 | 0xd0..0xd4 | 0xd8..0xe0 | 0xf6 | 0xf7 | 0xfe | 0xff => MODRM,
            0x6b | 0x80 | 0x82 | 0x83 | 0xc0 | 0xc1 | 0xc6 => MODRM | 1,
            0x69 | 0x81 | 0xc7 => MODRM | OPERAND,
            0x68 | 0xa9 | 0xb8..0xc0 => OPERAND,
            0x6a | 0x70..0x80 | 0xa8 | 0xb0..0xb8 | 0xcd | 0xe0..0xe8 | 0xeb => 1,
            0xa0..0xa4 => 4,
            0xc2 => 2,
            0xc8 => 3,
            _ => 0,
        };
        i += 1;
    }
    t
};
/// The same for opcodes after 0x0f.
static TWO: [u8; 256] = {
    let mut t = [0; 256];
    let mut i = 0;
    while i < 256 {
        t[i] = match i {
            0x05..=0x09 | 0x0b | 0x30..=0x35 | 0x77 | 0x80..=0x8f | 0xa0..=0xa2 | 0xa8..=0xaa | 0xc8..=0xcf => 0,
            0x70..=0x73 | 0xa4 | 0xac | 0xba | 0xc2 | 0xc4..=0xc6 => MODRM | 1,
            _ => MODRM,
        };
        i += 1;
    }
    t
};

#[derive(Clone, Copy, PartialEq, PartialOrd)]
enum State {
    Opcode,
    Map1,
    Map23,
    Vex,
    ModRm,
    Sib,
    Offset,
    Number,
}
pub(crate) struct X86 {
    /// This and the last four instructions: map << 24 | opcode << 16 | ModRM << 8 | prefixes.
    insn: [u32; 5],
    /// Of the bytes of this instruction so far.
    hash: u32,
    state: State,
    /// Bytes left of this part.
    left: u8,
    /// Bytes of the number at the end.
    number: u8,
}
impl X86 {
    pub(crate) fn new() -> X86 {
        X86 { insn: [0; 5], hash: 0, state: State::Opcode, left: 0, number: 0 }
    }
    /// ModRM, SIB and offset are complete.
    fn rest(&mut self) {
        self.left = self.number;
        self.state = State::Number;
        if self.left == 0 {
            self.insn.copy_within(0..4, 1);
            (self.insn[0], self.hash, self.state) = (0, 0, State::Opcode);
        }
    }
    fn opcode(&mut self, b: u8, follows: u8) {
        self.insn[0] |= (b as u32) << 16;
        self.number = match follows & 7 {
            OPERAND if self.insn[0] & 1 != 0 => 2,
            OPERAND => 4,
            k => k,
        };
        if follows & MODRM != 0 {
            self.state = State::ModRm;
        } else {
            self.rest();
        }
    }
    /// `b`: the next byte, which comes after `q` and `p`.
    pub(crate) fn next(&mut self, q: u8, p: u8, b: u8, x64: bool) {
        self.hash = self.hash.wrapping_add(b as u32 + 1).wrapping_mul(0x2F0B_4C47);
        let insn = self.insn[0];
        match self.state {
            State::Opcode => match b {
                0x66 => self.insn[0] |= 1,
                0xf2 => self.insn[0] |= 2,
                0xf3 => self.insn[0] |= 4,
                0xf0 | 0x2e | 0x3e | 0x26 | 0x36 | 0x64 | 0x65 => {}
                0x40..0x50 if x64 => self.insn[0] = insn & 7 | (b as u32 & 15) << 3 | 128, // REX
                0x0f => self.state = State::Map1,
                0xc4 | 0xc5 if x64 => (self.state, self.left) = (State::Vex, if b == 0xc4 { 2 } else { 1 }),
                _ => {
                    self.opcode(b, ONE[b as usize]);
                    if x64 && (0xb8..0xc0).contains(&b) && insn & 64 != 0 {
                        self.left = 8; // the only long number
                    }
                }
            },
            State::Vex => {
                self.left -= 1;
                if self.left == 0 {
                    self.insn[0] |= 4 << 24;
                    self.state = State::Map1;
                }
            }
            State::Map1 if insn >> 24 != 0 => self.opcode(b, TWO[b as usize] | MODRM),
            State::Map1 if b == 0x38 || b == 0x3a => {
                self.insn[0] |= if b == 0x38 { 2 << 24 } else { 3 << 24 };
                self.state = State::Map23;
            }
            State::Map1 => {
                self.insn[0] |= 1 << 24;
                self.opcode(b, TWO[b as usize]);
            }
            State::Map23 => self.opcode(b, MODRM | (insn >> 24 == 3) as u8),
            State::ModRm => {
                let (mode, rm) = (b >> 6, b & 7);
                self.insn[0] |= (b as u32) << 8;
                if insn >> 17 == 0xf6 >> 1 && b >> 4 & 3 == 0 {
                    self.number = if insn >> 16 & 1 == 0 { 1 } else { 4 >> (insn & 1) }; // TEST
                }
                self.left = match (mode, rm) {
                    (1, _) => 1,
                    (2, _) => 4,
                    (0, 5) if x64 && has_address(q, p, b) => 0, // it was removed
                    (0, 5) => 4,
                    _ => 0,
                };
                if mode != 3 && rm == 4 {
                    self.state = State::Sib;
                } else {
                    self.offset();
                }
            }
            State::Sib => {
                if insn & 0xc000 == 0 && b & 7 == 5 {
                    self.left = 4;
                }
                self.offset();
            }
            State::Offset => {
                self.left -= 1;
                self.offset();
            }
            State::Number => {
                self.left -= 1;
                if self.left == 0 {
                    self.number = 0;
                    self.rest();
                }
            }
        }
    }
    fn offset(&mut self) {
        if self.left != 0 {
            self.state = State::Offset;
        } else {
            self.rest();
        }
    }
}

// ---------- contexts ----------

const M1: u32 = 0x2F0B_4C47;
const M2: u32 = 0x3D4D_51CB;
const M4: u32 = 0x2C92_77B5;
const M5: u32 = 0x6F4F_2A35;
const M6: u32 = 0x85EB_CA6B;
const GOLD: u32 = 0x9E37_79B1;
#[inline(always)]
fn m(a: u32, b: u32) -> u32 {
    a.wrapping_mul(b)
}
#[inline(always)]
fn ctx(key: u32, x: u32, i: u32) -> u32 {
    m(key ^ m(x.wrapping_add(i * 0x100_0193), M6), M5).wrapping_add(i)
}

impl X86 {
    /// Fills in the contexts of the set `FULL`. `o2`, `o8`: hashes of the last 2 and 8
    /// bytes. Returns the selector of the network.
    #[inline(always)]
    pub(crate) fn contexts<const FULL: usize>(&self, h: &mut [u32; 14], c4: u32, o2: u32, o8: u32) -> u32 {
        let (c1, i) = (c4 & 255, &self.insn);
        let part = self.state as u32 | if self.state >= State::Offset { (self.left as u32) << 3 } else { 0 };
        let k = m(self.hash.wrapping_add(1), GOLD).wrapping_add(m(part, M1));
        let kop = m((i[0] >> 8) + 1, M6).wrapping_add(m(part, M2));
        let x33 = ctx(k, m(m(i[1] >> 16, M2) ^ i[2] >> 16, M4) ^ i[3] >> 16 ^ m(i[4] >> 16, M5), 34);
        let (x27, x17) = (ctx(part, c1, 28), m(c4 & 0xff_ff00, M1).wrapping_add(1));
        let (x1, x22) = (ctx(k, i[1] >> 16, 2), ctx(kop, i[1], 23));
        if FULL > 0 {
            h[0] = m(c4 >> 16, M4).wrapping_add(4);
            h[1] = x33;
            h[2] = ctx(part, c4 & 0xffff, 26);
            h[3] = x27;
            h[4] = ctx(k, i[2], 8);
            h[5] = x1;
            h[6] = x22;
            h[7] = ctx(k, m(i[1], M2) ^ i[2], 5);
            h[8] = x17;
            h[9] = k;
            if FULL == 2 {
                h[10] = ctx(kop, c4 & 0xffff, 33);
                h[11] = o2;
                h[12] = o8;
                h[13] = ctx(k, i[1] & 0xff00, 29);
            }
        } else {
            h[..6].copy_from_slice(&[x33, x27, x17, x1, k, x22]);
        }
        (self.state as u32) << 5 | c1 >> 3
    }
}

/// The last four instructions, and for every opcode the last two.
pub(crate) struct Arm {
    w: [u32; 4],
    same: [[u32; 2]; 256],
}
impl Arm {
    pub(crate) fn new() -> Arm {
        Arm { w: [0; 4], same: [[0; 2]; 256] }
    }
    /// The last four bytes were an instruction.
    #[inline(always)]
    pub(crate) fn next(&mut self, c4: u32) {
        self.w.copy_within(0..3, 1);
        self.w[0] = c4;
        let same = &mut self.same[(c4 >> 24) as usize];
        *same = [c4, same[0]];
    }
    /// `j`: position in the instruction; opcodes come first. Returns the selectors of the
    /// network and of the first probability map.
    #[inline(always)]
    pub(crate) fn contexts<const FULL: usize>(&self, h: &mut [u32; 14], c4: u32, j: u32) -> (u32, u32) {
        let now = if j > 0 { c4 & ((1 << (8 * j)) - 1) } else { 0 }; // this instruction so far
        let (w1, w2, sh) = (self.w[0], self.w[1], 24 - 8 * j);
        let op1 = w1 >> 24;
        let (op, [same, same2]) = if j > 0 {
            let op = now >> (8 * (j - 1));
            (op, self.same[(op & 255) as usize])
        } else {
            (256, [0; 2])
        };
        let k = m(now + 1, GOLD).wrapping_add(m(j, M1));
        let kop = m(op + 1, M6).wrapping_add(m(j, M1));
        let x8 = ctx(k, op1 << 8 | w1 & 31, 9);
        let x17 = ctx(k, op1 << 24 | (w2 >> 24) << 16 | (self.w[2] >> 24) << 8 | self.w[3] >> 24, 18);
        let (x19, x22) = (ctx(kop, w1, 20), ctx(kop, same >> sh & 255, 23));
        let x24 = ctx(kop, (w1 >> sh & 255) << 8 | w2 >> sh & 255, 25);
        if FULL > 0 {
            h[0] = ctx(0, c4 & 255 | j << 8, 35);
            h[1] = ctx(k, (w1 >> 21) << 11 | w2 >> 21, 13);
            h[2] = x24;
            h[3] = x8;
            h[4] = x19;
            h[5] = x17;
            h[6] = ctx(k, m(same2, M2) ^ same, 38);
            h[7] = k;
            h[8] = ctx(kop, (w1 & 31) << 5 | w2 & 31, 21);
            h[9] = x22;
            if FULL == 2 {
                h[10] = ctx(kop, w1 & 0x3ff | op1 << 16, 22);
                h[11] = ctx(kop, (same >> sh & 255) << 8 | same2 >> sh & 255, 24);
                h[12] = ctx(k, w2, 10);
                h[13] = ctx(k, w1 & 0xffe0_001f, 12);
            }
        } else {
            h[..6].copy_from_slice(&[x22, x19, x8, x17, k, x24]);
        }
        let near = if j > 0 { op } else { op1 };
        (j << 6 | near >> 2, near)
    }
}
