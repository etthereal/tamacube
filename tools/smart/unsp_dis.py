"""u'nSP 2.0 disassembler. Decoding rules follow MAME's unspdasm_*.cpp (GPL-2.0+, Segher Boessenkool / David Haywood)."""
REGS = ['sp', 'r1', 'r2', 'r3', 'r4', 'bp', 'sr', 'pc']
EREGS = ['r8', 'r9', 'r10', 'r11', 'r12', 'r13', 'r14', 'r15']
ALU = ['add', 'adc', 'sub', 'sbc', 'cmp', None, 'neg', None, 'xor', 'load', 'or', 'and', 'test', 'store', None, None]
BITOPS = ['tstb', 'setb', 'clrb', 'invb']
FORMS = ['[%s]', '[%s--]', '[%s++]', '[++%s]']
SIGN = ['uu', 'us', 'su', 'ss']


def reg16(i):
    return EREGS[i & 7] if i & 8 else REGS[i & 7]


def alu_start(op0, a):
    r = REGS[a]
    return {0: r + ' += ', 1: r + ' += ', 2: r + ' -= ', 3: r + ' -= ', 4: 'cmp ' + r + ', ', 6: r + ' = -', 8: r + ' ^= ',
            9: r + ' = ', 10: r + ' |= ', 11: r + ' &= ', 12: 'test ' + r + ', '}[op0]


def alu_end(op0):
    return ', carry' if op0 in (1, 3) else ''


def alu_op3(op0, b):
    return {0: REGS[b] + ' + ', 1: REGS[b] + ' + ', 2: REGS[b] + ' - ', 3: REGS[b] + ' - ', 4: REGS[b] + ', ', 6: '-', 8: REGS[b] + ' ^ ',
            9: '', 10: REGS[b] + ' | ', 11: REGS[b] + ' & ', 12: REGS[b] + ', '}[op0]


def indirect(opN, opB):
    return ('ds:' if opN & 4 else '') + FORMS[opN & 3] % REGS[opB]


def mul(op):
    rs = op & 7
    srd = (op >> 8) & 1
    rd = (op >> 9) & 7
    srs = (op >> 12) & 1
    return 'MR = %s*%s, %s' % (REGS[rd], REGS[rs], SIGN[(srd << 1) | srs])


def muls(op):
    rs = op & 7
    size = (op >> 3) & 15
    srd = (op >> 8) & 1
    rd = (op >> 9) & 7
    srs = (op >> 12) & 1
    if size == 0:
        size = 16
    return 'MR = [%s]*[%s], %s, %d' % (REGS[rd], REGS[rs], SIGN[(srd << 1) | srs], size)


BAD = {0x05, 0x15, 0x25, 0x35, 0x45, 0x55, 0x65, 0x75, 0x85, 0x95, 0xa5, 0xb5, 0xc5, 0xd5, 0x07, 0x17, 0x27, 0x37, 0x47, 0x57, 0x67, 0x77, 0x87,
       0x97, 0xa7, 0xb7, 0xc7, 0xd7, 0x1d, 0x5d, 0x6d, 0x20, 0x21, 0x22, 0x23, 0x24, 0x26, 0x28, 0x2a, 0x2b, 0x2c}
ALUOK = (0, 1, 2, 3, 4, 6, 8, 9, 10, 11, 12)
JNAMES = ['jb', 'jae', 'jge', 'jl', 'jne', 'je', 'jpl', 'jmi', 'jbe', 'ja', 'jle', 'jg', 'jvc', 'jvs', 'jmp']


def remaining(w):
    op = w[0]
    x = w[1] if len(w) > 1 else 0
    op0 = op >> 12
    opA = (op >> 9) & 7
    op1 = (op >> 6) & 7
    opN = (op >> 3) & 7
    opB = op & 7
    imm = op & 63
    key = (op1 << 4) | op0
    if key in BAD:
        return 1, '<BAD>'
    alu = op0 in ALUOK
    if op1 == 0:
        if alu:
            return 1, alu_start(op0, opA) + '[bp+%02x]' % imm + alu_end(op0)
        if op0 == 13:
            return 1, '[bp+%02x] = %s' % (imm, REGS[opA])
    if op1 == 1 and alu:
        return 1, alu_start(op0, opA) + '%02x' % imm + alu_end(op0)
    if key == 0x29:
        if op == 0x9a90:
            return 1, 'retf'
        if op == 0x9a98:
            return 1, 'reti'
        if opA + 1 < 8 and opA + opN < 8:
            return 1, 'pop %s, %s from [%s]' % (REGS[opA + 1], REGS[opA + opN], REGS[opB])
        return 1, '<BAD>'
    if key == 0x2d:
        if opA + 1 >= opN and opA < opN + 7:
            return 1, 'push %s, %s to [%s]' % (REGS[opA + 1 - opN], REGS[opA], REGS[opB])
        return 1, '<BAD>'
    if op1 == 3:
        if alu:
            return 1, alu_start(op0, opA) + indirect(opN, opB) + alu_end(op0)
        if op0 == 13:
            return 1, indirect(opN, opB) + ' = ' + REGS[opA]
    if op1 == 4:
        if alu:
            if opN == 0:
                return 1, alu_start(op0, opA) + REGS[opB] + alu_end(op0)
            if opN in (1, 2):
                if op0 in (4, 12, 6) and opA != opB:
                    return 1, '<BAD>'
                s = '' if op0 in (4, 12) else REGS[opA] + ' = '
                return 2, s + alu_op3(op0, opB) + ('%04x' % x if opN == 1 else '[%04x]' % x) + alu_end(op0)
            if opN == 3:
                if op0 in (4, 12):
                    return 1, '<BAD>'
                if op0 in (6, 9) and opA != opB:
                    return 1, '<BAD>'
                return 2, '[%04x] = ' % x + alu_op3(op0, opB) + REGS[opA] + alu_end(op0)
            return 1, alu_start(op0, opA) + '%s asr %x' % (REGS[opB], (opN & 3) + 1) + alu_end(op0)
        if op0 == 13:
            if opN == 3 and opA == opB:
                return 2, '[%04x] = %s' % (x, REGS[opB])
            return 1, '<BAD>'
    if op1 == 5 and alu:
        return 1, alu_start(op0, opA) + '%s %s %x' % (REGS[opB], 'lsl' if (opN & 4) == 0 else 'lsr', (opN & 3) + 1) + alu_end(op0)
    if op1 == 6 and alu:
        return 1, alu_start(op0, opA) + '%s %s %x' % (REGS[opB], 'rol' if (opN & 4) == 0 else 'ror', (opN & 3) + 1) + alu_end(op0)
    if op1 == 7:
        if alu:
            return 1, alu_start(op0, opA) + '[%02x]' % imm + alu_end(op0)
        if op0 == 13:
            return 1, '[%02x] = %s' % (imm, REGS[opA])
    return 1, '<UNHANDLED>'


F5A = {0: 'int off', 1: 'int irq', 2: 'int fiq', 3: 'int fiq,irq', 4: 'fir_mov on', 5: 'fir_mov off', 6: 'fraction off', 7: 'fraction on',
       8: 'irq off', 9: 'irq on', 10: 'secbank off', 11: 'secbank on', 12: 'fiq off', 13: 'irqnest off', 14: 'fiq on', 15: 'irqnest on'}
F5B = {0: 'break', 1: 'call mr', 2: 'divs mr, r2', 3: 'divq mr, r2', 4: 'r2 = exp r4', 5: 'nop'}


def fxxx(w):
    op = w[0]
    x = w[1] if len(w) > 1 else 0
    g = (op >> 6) & 7
    if g == 0:
        if (op & 0xffc0) == 0xfe00:
            return 1, 'ds = %02x' % (op & 63)
        if (op & 0xf1f8) == 0xf020:
            return 1, '%s = ds' % REGS[op & 7]
        if (op & 0xf1f8) == 0xf028:
            return 1, 'ds = %s' % REGS[op & 7]
        if (op & 0xf1f8) == 0xf030:
            return 1, '%s = fr' % REGS[op & 7]
        if (op & 0xf1f8) == 0xf038:
            return 1, 'fr = %s' % REGS[op & 7]
        return 1, mul(op)
    if g == 1:
        if (op & 0xf3c0) == 0xf040:
            return 2, 'call %06x' % (((op & 63) << 16) | x)
        if (op & 0xf3c0) == 0xf240:
            return 2, '%s %s[%04x],%d' % (BITOPS[(op >> 4) & 3], 'ds:' if op & 0x400 else '', x, op & 15)
        return 1, '<DUNNO>'
    if g == 2:
        if (op & 0xffc0) == 0xfe80:
            return 2, 'goto %06x' % (((op & 63) << 16) | x)
        return 1, muls(op)
    if g == 3:
        if (op & 0xffc0) == 0xfec0:
            return 1, 'goto mr'
        return 1, muls(op)
    if g == 4:
        if (op & 0xf1f8) == 0xf108:
            return 1, mul(op)
        return 1, '<DUNNO>'
    if g == 5:
        if (op & 0x30) == 0x00 or (op & 0x70) == 0x40:       # f140..f14f : 0100 xxxx (bits 6-8 = 101 -> 0x140)
            pass
        low = op & 0x7f
        if (low & 0x70) == 0x40:
            n = F5A.get(low & 0xf)
            return 1, n or '<UNDEFINED>'
        if (low & 0x70) == 0x60 or (low & 0x70) == 0x70:
            n = F5B.get(low & 7)
            return 1, n or '<UNDEFINED>'
        return 1, '<UNDEFINED>'
    if g == 6:
        if op == 0xff80:
            return ext(w)
        return 1, muls(op)
    return 1, muls(op)


def ext(w):
    ximm = w[1] if len(w) > 1 else 0
    im2 = w[2] if len(w) > 2 else 0
    aluop = ximm >> 12
    sel = (ximm >> 4) & 0x1f
    ra = ((ximm >> 9) & 7) | ((ximm >> 5) & 8)
    rb = ximm & 15
    A, B = reg16(ra), reg16(rb)
    nm = ALU[aluop] or '?'
    rx = (ximm >> 9) & 7
    ry = ximm & 7
    form = (ximm >> 3) & 3
    if sel in (0x00, 0x10):
        return 2, '(ext0) %s %s, %s' % (nm, A, B)
    if sel == 0x02:
        size = ((ximm >> 12) & 7) or 8
        if ximm & 0x8000:
            return 2, '(ext) push r%d..r%d to [%s]' % (8 + rx, 8 + ((rx - (size - 1)) & 7), B)
        return 2, '(ext) pop r%d..r%d from [%s]' % (8 + ((rx + 1) & 7), 8 + (((rx + 1) + size - 1) & 7), B)
    if sel in (0x04, 0x14):
        return 3, '(ext1) %s %s = %s op #%04x' % (nm, A, B, im2)
    if sel in (0x06, 0x16):
        return 3, '(ext2) %s %s = %s op [%04x]' % (nm, A, B, im2)
    if sel in (0x07, 0x17):
        return 3, '(ext3) %s [%04x] = %s op %s' % (nm, im2, A, B)
    if sel in (0x08, 0x09):
        return 2, '(ext4) %s %s, %s' % (nm, EREGS[rx], FORMS[form] % EREGS[ry])
    if sel in (0x0a, 0x0b):
        return 2, '(ext5) %s %s, ds:%s' % (nm, EREGS[rx], FORMS[form] % EREGS[ry])
    if sel in (0x18, 0x19, 0x1a, 0x1b):
        return 2, '(ext6) %s %s, #%02x' % (nm, EREGS[rx], ximm & 63)
    if sel in (0x0c, 0x0d, 0x0e, 0x0f):
        return 2, '(ext7) %s %s, [bp+%02x]' % (nm, EREGS[rx], ximm & 63)
    if sel in (0x1c, 0x1d, 0x1e, 0x1f):
        return 2, '(ext8) %s %s, [%02x]' % (nm, EREGS[rx], ximm & 63)
    return 2, '<UNKNOWN EXTENDED>'


def exxx(w):
    op = w[0]
    b = BITOPS[(op >> 4) & 3]
    rd = REGS[(op >> 9) & 7]
    if (op & 0xf1c8) == 0xe000:
        return 1, '%s %s, %s' % (b, rd, REGS[op & 7])
    if (op & 0xf1c0) == 0xe040:
        return 1, '%s %s, %d' % (b, rd, op & 15)
    if (op & 0xf1c0) == 0xe180:
        return 1, '%s [%s], %d' % (b, rd, op & 15)
    if (op & 0xf1c0) == 0xe1c0:
        return 1, '%s ds:[%s], %d' % (b, rd, op & 15)
    if (op & 0xf1c8) == 0xe100:
        return 1, '%s [%s], %s' % (b, rd, REGS[op & 7])
    if (op & 0xf1c8) == 0xe140:
        return 1, '%s ds:[%s], %s' % (b, rd, REGS[op & 7])
    if (op & 0xf1f8) == 0xe008:
        return 1, mul(op)
    if (op & 0xf180) == 0xe080:
        return 1, muls(op)
    if (op & 0xf188) == 0xe108:
        sh = ['asr', 'asror', 'lsl', 'lslor', 'lsr', 'lsror', 'rol', 'ror'][(op >> 4) & 7]
        return 1, '%s = %s %s %s' % (rd, rd, sh, REGS[op & 7])
    return 1, '<DUNNO e>'


def dis(w, pc):
    """w = words starting at pc (word address). returns (length, text)"""
    op = w[0]
    if op == 0 or op == 0xffff:
        return 1, '--'
    op0 = op >> 12
    opA = (op >> 9) & 7
    op1 = (op >> 6) & 7
    imm = op & 63
    if op0 == 0xf:
        return fxxx(w)
    if op0 < 15 and opA == 7 and op1 < 2:
        tgt = (pc + 1 + (imm if op1 == 0 else -imm)) & 0xffff
        return 1, '%s %04x' % (JNAMES[op0], tgt)
    if op0 == 0xe:
        return exxx(w)
    return remaining(w)


if __name__ == '__main__':
    import sys, struct
    data = open(sys.argv[1], 'rb').read()
    start = int(sys.argv[2], 0)          # byte offset in the file
    n = int(sys.argv[3], 0)
    words = struct.unpack('<%dH' % (len(data) // 2), data[:len(data) // 2 * 2])
    i = start // 2
    for _ in range(n):
        ln, t = dis(words[i:i + 3], i)
        print('%06x  %-14s %s' % (i, ' '.join('%04x' % x for x in words[i:i + ln]), t))
        i += ln
