"""Inline C++ for common ARM9 instructions, for tools/recomp.py.

Layer 3 Turbo emission:
- APSR inline flag helpers + backward dead-flag (NZCV) liveness elimination
- Fused memory + cycle helpers (rc_dr*_cdi{1,3,''}, rc_dw*_cd{1,3,''}) with no &v stack spills
- Inline PC-relative literal pool loads (MainRAM & ITCM) as PURE instructions
- Burst LDM/STM/PUSH/POP helpers (rc_ldm_cdi*, rc_stm_cd*, rc_ldm_only)
- Direct & indirect tail-call chunk chaining (rc_chain_direct, rc_chain_indirect*)
- Inline system/IRQ ops (A_LDR Rd=15, A_MSR, A_MRS, A_MRC p15, A_ALU_S Rd=15, A_BLX_IMM, T_MOV_HIREG Rd=15)
"""
import re

ALU_OPS = ('AND', 'EOR', 'SUB', 'RSB', 'ADD', 'ADC', 'SBC', 'RSC',
           'TST', 'TEQ', 'CMP', 'CMN', 'ORR', 'MOV', 'BIC', 'MVN')
LOGICAL = {'AND', 'EOR', 'TST', 'TEQ', 'ORR', 'MOV', 'BIC', 'MVN'}
TESTS = {'TST', 'TEQ', 'CMP', 'CMN'}
ARM_ALU = re.compile(r'A_(' + '|'.join(ALU_OPS) + r')_(IMM|REG_(LSL|LSR|ASR|ROR)_(IMM|REG))(_S)?$')

ARM_MEM = re.compile(r'A_(STR|LDR|STRB|LDRB|STRH|LDRH)(_POST)?_IMM$')
ARM_MEM_REG = re.compile(r'A_(STR|LDR|STRB|LDRB)(_POST)?_REG_(LSL|LSR|ASR|ROR)$')
ARM_HD = re.compile(r'A_(STRH|LDRH|LDRSB|LDRSH)(_POST)?_(IMM|REG)$')
ARM_COND = ['EQ', 'NE', 'CS', 'CC', 'MI', 'PL', 'VS', 'VC', 'HI', 'LS', 'GE', 'LT', 'GT', 'LE']

# 4-bit CPSR flag masks: N=8, Z=4, C=2, V=1
FL_NONE = 0x0
FL_V = 0x1
FL_C = 0x2
FL_Z = 0x4
FL_N = 0x8
FL_NZ = 0xC
FL_NZC = 0xE
FL_NZCV = 0xF

COND_READS = {
    'EQ': FL_Z, 'NE': FL_Z,
    'CS': FL_C, 'CC': FL_C,
    'MI': FL_N, 'PL': FL_N,
    'VS': FL_V, 'VC': FL_V,
    'HI': FL_C | FL_Z, 'LS': FL_C | FL_Z,
    'GE': FL_N | FL_V, 'LT': FL_N | FL_V,
    'GT': FL_Z | FL_N | FL_V, 'LE': FL_Z | FL_N | FL_V,
}


def ror(x, s):
    s &= 31
    return ((x >> s) | (x << (32 - s))) & 0xFFFFFFFF if s else x


def reg_read(r, r15, add4=False):
    if r == 15:
        v = (r15 + (4 if add4 else 0)) & 0xFFFFFFFF
        return f'0x{v:08X}u'
    return f'cpu->R[{r}]'


def try_lit_load(ad, rd, code_cyc, lit_ctx):
    """Inline word-aligned PC-relative literal pool loads in the chunk's own MainRAM/ITCM page."""
    if lit_ctx is None or code_cyc is None or (ad & 3) != 0:
        return None
    sec_base, p0, p1 = lit_ctx
    ad_p = ad >> 12
    if ad_p != p0 and ad_p != p1:
        return None
    if 0x02000000 <= sec_base < 0x02400000 and 0x02000000 <= ad < 0x02400000:
        off = ad - 0x02000000
        extra = 3 - code_cyc
        return (f'{{ cpu->R[{rd}] = *(const uint32_t*)(cpu->RcMainRAM + 0x{off:X}u); }}', 'PURE', extra)
    if sec_base < 0x02000000 and ad < 0x02000000:
        off = ad & 0x7FFF
        extra = 1 - code_cyc
        return (f'{{ cpu->R[{rd}] = *(const uint32_t*)(cpu->ITCM + 0x{off:X}u); }}', 'PURE', extra)
    return None


def shift_imm(kind, s, setc):
    """A_CALC_OP2_REG_SHIFT_IMM with LSL_IMM, LSR_IMM, ... applied to local b."""
    if kind == 'LSL':
        if s == 0:
            return ''
        return (f'rc_setc(cpu, b & 0x{1 << (32 - s):X}u); ' if setc else '') + f'b <<= {s};'
    if kind == 'LSR':
        if s == 0:
            return ('rc_setc(cpu, b & 0x80000000u); ' if setc else '') + 'b = 0;'
        return (f'rc_setc(cpu, b & 0x{1 << (s - 1):X}u); ' if setc else '') + f'b >>= {s};'
    if kind == 'ASR':
        n = 31 if s == 0 else s
        bit = 0x80000000 if s == 0 else 1 << (s - 1)
        return (f'rc_setc(cpu, b & 0x{bit:X}u); ' if setc else '') + f'b = (uint32_t)((int32_t)b >> {n});'
    if s == 0:
        if setc:
            return 'uint32_t nc = b & 1; b = (b >> 1) | ((cpu->CPSR & 0x20000000u) << 2); rc_setc(cpu, nc);'
        return 'b = (b >> 1) | ((cpu->CPSR & 0x20000000u) << 2);'
    return (f'rc_setc(cpu, b & 0x{1 << (s - 1):X}u); ' if setc else '') + f'b = (b >> {s}) | (b << {32 - s});'


def shift_reg(kind, rs_expr, setc):
    """A_CALC_OP2_REG_SHIFT_REG applied to local b using shift count in rs_expr."""
    pre = f'uint32_t s = {rs_expr} & 0xFFu;'
    if kind == 'LSL':
        if setc:
            return f'{pre} if (s > 31u) {{ rc_setc(cpu, s > 32u ? 0 : (b & 1u)); b = 0; }} else if (s > 0u) {{ rc_setc(cpu, b & (1u << (32u - s))); b <<= s; }}'
        return f'{pre} b = (s > 31u) ? 0u : (b << s);'
    if kind == 'LSR':
        if setc:
            return f'{pre} if (s > 31u) {{ rc_setc(cpu, s > 32u ? 0 : (b & 0x80000000u)); b = 0; }} else if (s > 0u) {{ rc_setc(cpu, b & (1u << (s - 1u))); b >>= s; }}'
        return f'{pre} b = (s > 31u) ? 0u : (b >> s);'
    if kind == 'ASR':
        if setc:
            return f'{pre} if (s > 31u) {{ rc_setc(cpu, b & 0x80000000u); b = (uint32_t)((int32_t)b >> 31); }} else if (s > 0u) {{ rc_setc(cpu, b & (1u << (s - 1u))); b = (uint32_t)((int32_t)b >> s); }}'
        return f'{pre} b = (uint32_t)((int32_t)b >> (s > 31u ? 31u : s));'
    # ROR
    if setc:
        return f'{pre} if (s > 0u) rc_setc(cpu, b & (1u << ((s - 1u) & 31u))); b = rc_ror(b, s & 0x1Fu);'
    return f'{pre} b = rc_ror(b, s & 0x1Fu);'


def _mem_read_call(size, ror32, sfx, ad_expr):
    if size == '32':
        fn = 'rc_dr32_ror_cdi' if ror32 else 'rc_dr32_cdi'
    elif size == '16':
        fn = 'rc_dr16_cdi'
    else:
        fn = 'rc_dr8_cdi'
    return f'{fn}{sfx}(cpu, {ad_expr})'


def _mem_write_call(size, sfx, ad_expr, val_expr):
    return f'rc_dw{size}_cd{sfx}(cpu, {ad_expr}, {val_expr});'


def arm_mem(m, opc, r15, sfx, static_code=None, lit_ctx=None):
    op, post = m.group(1), bool(m.group(2))
    rn, rd = (opc >> 16) & 0xF, (opc >> 12) & 0xF
    wb = bool(opc & (1 << 21))
    if (post or wb) and rn == 15:
        return None
    if rd == 15 and op.startswith('LDR') and op != 'LDR':
        return None
    half = op.endswith('H')
    off = ((opc & 0xF) | ((opc >> 4) & 0xF0)) if half else (opc & 0xFFF)
    if not opc & (1 << 23):
        off = -off & 0xFFFFFFFF
    size = '16' if half else '8' if op.endswith('B') else '32'
    if op == 'LDR' and not post and not wb and rn == 15 and rd != 15:
        lit = try_lit_load((r15 + off) & 0xFFFFFFFF, rd, static_code, lit_ctx)
        if lit is not None:
            return lit
    rn_e = reg_read(rn, r15)
    if op.startswith('STR'):
        val = reg_read(rd, r15, add4=(size == '32'))
        if post:
            return (f'{{ uint32_t ad = {rn_e}; {_mem_write_call(size, sfx, "ad", val)} '
                    f'cpu->R[{rn}] += 0x{off:X}u; }}', 'MEM', None)
        return (f'{{ uint32_t ad = 0x{off:X}u + {rn_e}; {_mem_write_call(size, sfx, "ad", val)}'
                + (f' cpu->R[{rn}] = ad;' if wb else '') + ' }', 'MEM', None)
    ror32 = (size == '32')
    rd_call = _mem_read_call(size, ror32, sfx, 'ad')
    if rd == 15:
        if post:
            return (f'{{ uint32_t ad = {rn_e}; uint32_t v = {rd_call}; '
                    f'cpu->R[{rn}] += 0x{off:X}u; rc_chain_indirect(cpu, v); }}', 'JUMP', None)
        wb_stmt = f' cpu->R[{rn}] = ad;' if wb else ''
        return (f'{{ uint32_t ad = 0x{off:X}u + {rn_e}; uint32_t v = {rd_call};{wb_stmt} rc_chain_indirect(cpu, v); }}', 'JUMP', None)
    if post:
        return (f'{{ uint32_t ad = {rn_e}; uint32_t v = {rd_call}; '
                f'cpu->R[{rn}] += 0x{off:X}u; cpu->R[{rd}] = v; }}', 'MEM', None)
    wb_stmt = f' cpu->R[{rn}] = ad;' if wb else ''
    return (f'{{ uint32_t ad = 0x{off:X}u + {rn_e}; uint32_t v = {rd_call};{wb_stmt} cpu->R[{rd}] = v; }}', 'MEM', None)


def arm_mem_reg(m, opc, r15, sfx):
    op, post, kind = m.group(1), bool(m.group(2)), m.group(3)
    rn, rd, rm = (opc >> 16) & 0xF, (opc >> 12) & 0xF, opc & 0xF
    wb = bool(opc & (1 << 21))
    if (post or wb) and rn == 15:
        return None
    if rd == 15 and op.startswith('LDR') and op != 'LDR':
        return None
    off = f'uint32_t b = {reg_read(rm, r15)}; ' + shift_imm(kind, (opc >> 7) & 0x1F, False)
    if not opc & (1 << 23):
        off += ' b = 0u - b;'
    size = '8' if op.endswith('B') else '32'
    rn_e = reg_read(rn, r15)
    if op.startswith('STR'):
        val = reg_read(rd, r15, add4=(size == '32'))
        if post:
            return (f'{{ {off} uint32_t ad = {rn_e}; {_mem_write_call(size, sfx, "ad", val)} '
                    f'cpu->R[{rn}] += b; }}', 'MEM', None)
        return (f'{{ {off} uint32_t ad = b + {rn_e}; {_mem_write_call(size, sfx, "ad", val)}'
                + (f' cpu->R[{rn}] = ad;' if wb else '') + ' }', 'MEM', None)
    rd_call = _mem_read_call(size, (size == '32'), sfx, 'ad')
    if rd == 15:
        if post:
            return (f'{{ {off} uint32_t ad = {rn_e}; uint32_t v = {rd_call}; '
                    f'cpu->R[{rn}] += b; rc_chain_indirect(cpu, v); }}', 'JUMP', None)
        wb_stmt = f' cpu->R[{rn}] = ad;' if wb else ''
        return (f'{{ {off} uint32_t ad = b + {rn_e}; uint32_t v = {rd_call};{wb_stmt} rc_chain_indirect(cpu, v); }}', 'JUMP', None)
    if post:
        return (f'{{ {off} uint32_t ad = {rn_e}; uint32_t v = {rd_call}; '
                f'cpu->R[{rn}] += b; cpu->R[{rd}] = v; }}', 'MEM', None)
    wb_stmt = f' cpu->R[{rn}] = ad;' if wb else ''
    return (f'{{ {off} uint32_t ad = b + {rn_e}; uint32_t v = {rd_call};{wb_stmt} cpu->R[{rd}] = v; }}', 'MEM', None)


def arm_hd(m, opc, r15, sfx):
    op, post, form = m.group(1), bool(m.group(2)), m.group(3)
    rn, rd, rm = (opc >> 16) & 0xF, (opc >> 12) & 0xF, opc & 0xF
    wb = bool(opc & (1 << 21))
    if rd == 15 and op != 'STRH':
        return None
    if (post or wb) and rn == 15:
        return None
    if form == 'IMM':
        off = ((opc & 0xF) | ((opc >> 4) & 0xF0))
        if not opc & (1 << 23):
            off = -off & 0xFFFFFFFF
        pre, b = '', f'0x{off:X}u'
    else:
        pre = f'uint32_t b = {reg_read(rm, r15)};' + ('' if opc & (1 << 23) else ' b = 0u - b;') + ' '
        b = 'b'
    rn_e = reg_read(rn, r15)
    if op == 'STRH':
        val = reg_read(rd, r15)
        if post:
            return (f'{{ {pre}uint32_t ad = {rn_e}; {_mem_write_call("16", sfx, "ad", val)} '
                    f'cpu->R[{rn}] += {b}; }}', 'MEM', None)
        return (f'{{ {pre}uint32_t ad = {b} + {rn_e}; {_mem_write_call("16", sfx, "ad", val)}'
                + (f' cpu->R[{rn}] = ad;' if wb else '') + ' }', 'MEM', None)
    size = '8' if op == 'LDRSB' else '16'
    ext = {'LDRH': 'v', 'LDRSB': '(uint32_t)(int32_t)(int8_t)v',
           'LDRSH': '(uint32_t)(int32_t)(int16_t)v'}[op]
    rd_call = _mem_read_call(size, False, sfx, 'ad')
    if post:
        return (f'{{ {pre}uint32_t ad = {rn_e}; uint32_t v = {rd_call}; '
                f'cpu->R[{rn}] += {b}; cpu->R[{rd}] = {ext}; }}', 'MEM', None)
    wb_stmt = f' cpu->R[{rn}] = ad;' if wb else ''
    return (f'{{ {pre}uint32_t ad = {b} + {rn_e}; uint32_t v = {rd_call};{wb_stmt} cpu->R[{rd}] = {ext}; }}', 'MEM', None)


def arm_mul(handler, opc, r15, live_flags=FL_NZCV):
    s = bool(opc & (1 << 20))
    need_nz = s and bool(live_flags & FL_NZ)
    rm, rs, rlo, rhi = opc & 0xF, (opc >> 8) & 0xF, (opc >> 12) & 0xF, (opc >> 16) & 0xF
    extra = 3 if s else 1
    if handler in ('A_MUL', 'A_MLA'):
        if rhi == 15:
            return None
        add = f' + {reg_read(rlo, r15)}' if handler == 'A_MLA' else ''
        return (f'{{ uint32_t r = {reg_read(rm, r15)} * {reg_read(rs, r15)}{add}; cpu->R[{rhi}] = r;'
                + (' rc_nz(cpu, r);' if need_nz else '') + ' }', 'PURE', extra)
    if rlo == 15 or rhi == 15:
        return None
    if handler.startswith('A_U'):
        mul = f'uint64_t r = (uint64_t){reg_read(rm, r15)} * (uint64_t){reg_read(rs, r15)};'
    else:
        mul = f'uint64_t r = (uint64_t)((int64_t)(int32_t){reg_read(rm, r15)} * (int64_t)(int32_t){reg_read(rs, r15)});'
    if handler.endswith('LAL'):
        mul += f' r += (uint64_t)cpu->R[{rlo}] | ((uint64_t)cpu->R[{rhi}] << 32);'
    flags = (' cpu->CPSR = (cpu->CPSR & ~0xC0000000u) | ((uint32_t)(r >> 32) & 0x80000000u) | (r ? 0 : 0x40000000u);'
             if need_nz else '')
    return (f'{{ {mul} cpu->R[{rlo}] = (uint32_t)r; cpu->R[{rhi}] = (uint32_t)(r >> 32);{flags} }}', 'PURE', extra)


def ldm_stm(load, opc, r15, sfx, cc_arg='0xFFu'):
    user_bank = bool(opc & (1 << 22))
    rn, rlist = (opc >> 16) & 0xF, opc & 0xFFFF
    up, wb, preinc = bool(opc & (1 << 23)), bool(opc & (1 << 21)), bool(opc & (1 << 24))
    n = bin(rlist).count('1')
    if n == 0 or (wb and rn == 15):
        return None
    if user_bank and ((rlist & 0x8000) or (load and wb)):
        return None
    if not load and ((wb and (rlist & (1 << rn))) or (rlist & 0x8000)):
        return None
    base_e = reg_read(rn, r15)
    if up:
        st_expr = f'base + 4u' if preinc else 'base'
        wb_expr = f'base + {4 * n}u'
    else:
        wb_expr = f'base - {4 * n}u'
        st_expr = f'wbv + 4u' if not preinc else 'wbv'
        if not wb:
            st_expr = f'base - {4 * n - 4}u' if not preinc else f'base - {4 * n}u'
    out = [f'uint32_t base = {base_e};']
    if not load:
        if not up and wb:
            out.append(f'uint32_t wbv = {wb_expr}; uint32_t st = {st_expr};')
            if user_bank:
                out.append(f'cpu->R[{rn}] = wbv;')
        else:
            out.append(f'uint32_t st = {st_expr};')
        if user_bank:
            out.append(f'rc_stm_user(cpu, st, 0x{rlist:X}u, {cc_arg});')
            if up and wb:
                out.append(f'cpu->R[{rn}] = {wb_expr};')
        else:
            if n == 1:
                idx = rlist.bit_length() - 1
                out.append(f'rc_dw32_cd{sfx}(cpu, st, cpu->R[{idx}]);')
            else:
                out.append(f'rc_stm_cd{sfx}(cpu, st, 0x{rlist:X}u);')
            if wb:
                out.append(f'cpu->R[{rn}] = {"wbv" if not up else wb_expr};')
        return ('{ ' + ' '.join(out) + ' }', 'MEM', None)

    others = rlist & ~(1 << rn)
    above = rlist & ~((2 << rn) - 1)
    do_wb = wb and (not (rlist & (1 << rn)) or not others or above)
    if not up:
        out.append(f'uint32_t wbv = {wb_expr}; uint32_t st = {st_expr};')
    else:
        if do_wb:
            out.append(f'uint32_t wbv = {wb_expr}; uint32_t st = {st_expr};')
        else:
            out.append(f'uint32_t st = {st_expr};')
    has_pc = bool(rlist & 0x8000)
    if has_pc:
        out.append(f'uint32_t pc = rc_ldm_only(cpu, st, 0x{rlist:X}u);')
        if do_wb:
            out.append(f'cpu->R[{rn}] = wbv;')
        out.append('rc_chain_indirect_cdi(cpu, pc);')
        return ('{ ' + ' '.join(out) + ' }', 'JUMP', None)
    if user_bank:
        out.append(f'rc_ldm_user(cpu, st, 0x{rlist:X}u, {cc_arg});')
    elif n == 1:
        idx = rlist.bit_length() - 1
        out.append(f'uint32_t v = rc_dr32_cdi{sfx}(cpu, st); cpu->R[{idx}] = v;')
    else:
        out.append(f'rc_ldm_cdi{sfx}(cpu, st, 0x{rlist:X}u);')
    if do_wb:
        out.append(f'cpu->R[{rn}] = wbv;')
    return ('{ ' + ' '.join(out) + ' }', 'MEM', None)


def _alu_body(op, flags, a_needed, calc_extra, pre, a_expr, b_expr, rd, jump, code_c_expr, restore_cpsr=False, cc_arg='0xFFu'):
    if op in ('AND', 'TST'):
        calc = '' if op == 'TST' else f'uint32_t r = {a_expr} & {b_expr};'
        f = f'rc_tst_nz(cpu, {a_expr}, {b_expr});' if op == 'TST' else 'rc_nz(cpu, r);'
    elif op in ('EOR', 'TEQ'):
        calc = '' if op == 'TEQ' else f'uint32_t r = {a_expr} ^ {b_expr};'
        f = f'rc_teq_nz(cpu, {a_expr}, {b_expr});' if op == 'TEQ' else 'rc_nz(cpu, r);'
    elif op == 'ORR':
        calc, f = f'uint32_t r = {a_expr} | {b_expr};', 'rc_nz(cpu, r);'
    elif op == 'BIC':
        calc, f = f'uint32_t r = {a_expr} & ~{b_expr};', 'rc_nz(cpu, r);'
    elif op == 'MOV':
        calc, f = f'uint32_t r = {b_expr};', 'rc_nz(cpu, r);'
    elif op == 'MVN':
        calc, f = f'uint32_t r = ~{b_expr};', 'rc_nz(cpu, r);'
    elif op in ('SUB', 'CMP'):
        if op == 'CMP':
            calc, f = '', f'rc_cmp_nzcv(cpu, {a_expr}, {b_expr});'
        elif flags:
            calc, f = f'uint32_t r = rc_sub_nzcv(cpu, {a_expr}, {b_expr});', ''
        else:
            calc, f = f'uint32_t r = {a_expr} - {b_expr};', ''
    elif op == 'RSB':
        if flags:
            calc, f = f'uint32_t r = rc_sub_nzcv(cpu, {b_expr}, {a_expr});', ''
        else:
            calc, f = f'uint32_t r = {b_expr} - {a_expr};', ''
    elif op in ('ADD', 'CMN'):
        if op == 'CMN':
            calc, f = '', f'rc_cmn_nzcv(cpu, {a_expr}, {b_expr});'
        elif flags:
            calc, f = f'uint32_t r = rc_add_nzcv(cpu, {a_expr}, {b_expr});', ''
        else:
            calc, f = f'uint32_t r = {a_expr} + {b_expr};', ''
    elif op == 'ADC':
        carry_in = '(cpu->CPSR & 0x20000000u ? 1u : 0u)'
        if flags:
            calc = f'uint32_t t = {a_expr} + {b_expr}; uint32_t c = {carry_in}; uint32_t r = t + c;'
            f = f'rc_nzcv(cpu, r, rc_carry_add({a_expr}, {b_expr}) | rc_carry_add(t, c), rc_overflow_adc({a_expr}, {b_expr}, c));'
        else:
            calc, f = f'uint32_t r = {a_expr} + {b_expr} + {carry_in};', ''
    elif op == 'SBC':
        borrow = '(cpu->CPSR & 0x20000000u ? 0u : 1u)'
        if flags:
            calc = f'uint32_t t = {a_expr} - {b_expr}; uint32_t c = {borrow}; uint32_t r = t - c;'
            f = f'rc_nzcv(cpu, r, rc_carry_sub({a_expr}, {b_expr}) & rc_carry_sub(t, c), rc_overflow_sbc({a_expr}, {b_expr}, c));'
        else:
            calc, f = f'uint32_t r = {a_expr} - {b_expr} - {borrow};', ''
    else:  # RSC
        borrow = '(cpu->CPSR & 0x20000000u ? 0u : 1u)'
        if flags:
            calc = f'uint32_t t = {b_expr} - {a_expr}; uint32_t c = {borrow}; uint32_t r = t - c;'
            f = f'rc_nzcv(cpu, r, rc_carry_sub({b_expr}, {a_expr}) & rc_carry_sub(t, c), rc_overflow_sbc({b_expr}, {a_expr}, c));'
        else:
            calc, f = f'uint32_t r = {b_expr} - {a_expr} - {borrow};', ''
    if not flags:
        f = ''
    if jump:
        body = ' '.join(x for x in (pre, a_needed, calc) if x)
        if restore_cpsr:
            return ('{ ' + body + f' rc_alu_pc_s(cpu, r, {cc_arg}); }}', 'JUMP', None)
        return ('{ ' + body + f' rc_chain_indirect_extra(cpu, r & ~1u, {code_c_expr}); }}', 'JUMP', None)
    store = '' if op in TESTS else f'cpu->R[{rd}] = r;'
    if op in TESTS and not f:
        if 'rc_setc' in pre:
            return ('{ ' + pre + ' }', 'PURE', calc_extra)
        return ('', 'PURE', calc_extra)
    body = ' '.join(x for x in (pre, a_needed, calc, f, store) if x)
    return ('{ ' + body + ' }', 'PURE', calc_extra)


def arm_flag_info(handler, opc):
    """Returns (reads_mask, kills_mask) for a PURE ARM instruction (unconditional kills)."""
    if handler == 'A_CLZ':
        return (FL_NONE, FL_NONE)
    if handler in ('A_MUL', 'A_MLA', 'A_UMULL', 'A_UMLAL', 'A_SMULL', 'A_SMLAL'):
        return (FL_NONE, FL_NZ if (opc & (1 << 20)) else FL_NONE)
    if handler == 'A_MOV_REG_LSL_IMM_DBG' and opc != 0xE1A0C00C:
        handler = 'A_MOV_REG_LSL_IMM'
    m = ARM_ALU.match(handler)
    if not m:
        return (FL_NONE, FL_NONE)
    op, form, kind, shift_kind, s_suffix = m.group(1), m.group(2), m.group(3), m.group(4), bool(m.group(5))
    flags = s_suffix or op in TESTS
    reads = FL_NONE
    if op in ('ADC', 'SBC', 'RSC'):
        reads |= FL_C
    if form != 'IMM' and shift_kind == 'IMM' and kind == 'ROR' and ((opc >> 7) & 0x1F) == 0:
        reads |= FL_C
    if not flags:
        return (reads, FL_NONE)
    if op not in LOGICAL:
        return (reads, FL_NZCV)
    kills = FL_NZ
    if form == 'IMM':
        if (opc >> 7) & 0x1E:
            kills |= FL_C
    elif shift_kind == 'IMM':
        if not (kind == 'LSL' and ((opc >> 7) & 0x1F) == 0):
            kills |= FL_C
    return (reads, kills)


def thumb_flag_info(handler, opc):
    """Returns (reads_mask, kills_mask) for a PURE Thumb instruction."""
    if handler in ('T_LSL_IMM', 'T_LSR_IMM', 'T_ASR_IMM'):
        imm5 = (opc >> 6) & 0x1F
        if handler == 'T_LSL_IMM' and imm5 == 0:
            return (FL_NONE, FL_NZ)
        return (FL_NONE, FL_NZC)
    if handler in ('T_ADD_REG_', 'T_SUB_REG_', 'T_ADD_IMM_', 'T_SUB_IMM_',
                   'T_CMP_IMM', 'T_ADD_IMM', 'T_SUB_IMM', 'T_NEG_REG',
                   'T_CMP_REG', 'T_CMN_REG', 'T_CMP_HIREG'):
        return (FL_NONE, FL_NZCV)
    if handler in ('T_ADC_REG', 'T_SBC_REG'):
        return (FL_C, FL_NZCV)
    if handler in ('T_MOV_IMM', 'T_AND_REG', 'T_EOR_REG', 'T_ORR_REG', 'T_BIC_REG',
                   'T_TST_REG', 'T_MVN_REG', 'T_MUL_REG',
                   'T_LSL_REG', 'T_LSR_REG', 'T_ASR_REG', 'T_ROR_REG'):
        return (FL_NONE, FL_NZ)
    return (FL_NONE, FL_NONE)


def arm_op(handler, opc, addr, sfx='1', static_code=None, lit_ctx=None, live_flags=FL_NZCV):
    """Returns (code_str, kind, meta) or None."""
    r15 = addr + 8
    code_c_expr = str(static_code) if static_code is not None else 'cpu->CodeCycles'
    cc_arg = str(static_code) if static_code is not None else '0xFFu'
    sext24 = (opc & 0xFFFFFF) - (0x1000000 if opc & 0x800000 else 0)
    if handler == 'A_B':
        tgt = (r15 + (sext24 << 2)) & 0xFFFFFFFF
        return (f'rc_chain_indirect(cpu, 0x{tgt:08X}u);', 'JUMP', tgt)
    if handler == 'A_BL':
        tgt = (r15 + (sext24 << 2)) & 0xFFFFFFFF
        return (f'{{ cpu->R[14] = 0x{r15 - 4:08X}u; rc_chain_indirect(cpu, 0x{tgt:08X}u); }}', 'JUMP', ('BL', r15 - 4, tgt))
    if handler in ('A_LDM', 'A_STM'):
        return ldm_stm(handler == 'A_LDM', opc, r15, sfx, cc_arg)
    if handler == 'A_BX':
        rm = opc & 0xF
        return (f'rc_chain_indirect(cpu, {reg_read(rm, r15)});', 'JUMP', None)
    if handler == 'A_BLX_REG':
        rm = opc & 0xF
        return (f'{{ uint32_t t = {reg_read(rm, r15)}; cpu->R[14] = 0x{r15 - 4:08X}u; rc_chain_indirect(cpu, t); }}', 'JUMP', None)
    if handler == 'A_MSR_IMM':
        rot = (opc >> 7) & 0x1E
        val = ror(opc & 0xFF, rot)
        return (f'rc_msr_op(cpu, 0x{opc:08X}u, 0x{val:08X}u, {cc_arg});', 'MEM', None)
    if handler == 'A_MSR_REG':
        rm = opc & 0xF
        return (f'rc_msr_op(cpu, 0x{opc:08X}u, {reg_read(rm, r15)}, {cc_arg});', 'MEM', None)
    if handler == 'A_MRS':
        rd = (opc >> 12) & 0xF
        if rd == 15:
            return None
        return (f'rc_mrs_op(cpu, 0x{opc:08X}u, {cc_arg});', 'MEM', None)
    if handler == 'A_MRC':
        cp = (opc >> 8) & 0xF
        rd = (opc >> 12) & 0xF
        if cp == 15 and rd != 15:
            cn = (opc >> 16) & 0xF
            cm = opc & 0xF
            cpinfo = (opc >> 5) & 0x7
            reg_id = (cn << 8) | (cm << 4) | cpinfo
            return (f'{{ if (RC_LIKELY((cpu->CPSR & 0x1Fu) != 0x10u)) {{ rc_mrc_p15(cpu, 0x{reg_id:X}u, {rd}, {cc_arg}); }} '
                    f'else {{ rc_sync_enter_slow(cpu, 0x{addr:08X}u, false); A_MRC(cpu); rc_exit_slow_call(cpu); return; }} }}', 'MEM', None)
        return None
    if handler == 'A_MCR':
        cp = (opc >> 8) & 0xF
        rd = (opc >> 12) & 0xF
        if cp == 15 and rd != 15:
            cn = (opc >> 16) & 0xF
            cm = opc & 0xF
            cpinfo = (opc >> 5) & 0x7
            reg_id = (cn << 8) | (cm << 4) | cpinfo
            if reg_id in (0x761, 0x762, 0x7A1, 0x7A2, 0x7A4, 0x7E1, 0x7E2):
                cyc_expr = f'{static_code + 2}' if static_code is not None else '(cpu->CodeCycles + 2)'
                return (f'{{ if (RC_LIKELY((cpu->CPSR & 0x1Fu) != 0x10u)) {{ cpu->RcLeft -= {cyc_expr}; }} '
                        f'else {{ rc_sync_enter_slow(cpu, 0x{addr:08X}u, false); A_MCR(cpu); rc_exit_slow_call(cpu); return; }} }}', 'MEM', None)
            return (f'{{ if (RC_LIKELY((cpu->CPSR & 0x1Fu) != 0x10u)) {{ rc_mcr_p15(cpu, 0x{reg_id:X}u, {reg_read(rd, r15)}, {cc_arg}); }} '
                    f'else {{ rc_sync_enter_slow(cpu, 0x{addr:08X}u, false); A_MCR(cpu); rc_exit_slow_call(cpu); return; }} }}', 'MEM', None)
        return None
    if handler == 'A_CLZ':
        rd, rm = (opc >> 12) & 0xF, opc & 0xF
        if rd == 15 or rm == 15:
            return None
        return (f'{{ cpu->R[{rd}] = rc_clz(cpu->R[{rm}]); }}', 'PURE', 0)
    if handler in ('A_MUL', 'A_MLA', 'A_UMULL', 'A_UMLAL', 'A_SMULL', 'A_SMLAL'):
        return arm_mul(handler, opc, r15, live_flags)
    mr = ARM_MEM_REG.match(handler)
    if mr:
        return arm_mem_reg(mr, opc, r15, sfx)
    if handler == 'A_MOV_REG_LSL_IMM_DBG' and opc != 0xE1A0C00C:
        handler = 'A_MOV_REG_LSL_IMM'
    mm = ARM_MEM.match(handler)
    if mm:
        return arm_mem(mm, opc, r15, sfx, static_code, lit_ctx)
    mh = ARM_HD.match(handler)
    if mh:
        return arm_hd(mh, opc, r15, sfx)
    m = ARM_ALU.match(handler)
    if not m:
        return None
    op, form, kind, shift_kind, s_suffix = m.group(1), m.group(2), m.group(3), m.group(4), bool(m.group(5))
    rd, rn = (opc >> 12) & 0xF, (opc >> 16) & 0xF
    flags = s_suffix or op in TESTS
    jump = rd == 15 and op not in TESTS
    restore_cpsr = jump and s_suffix
    if op in LOGICAL:
        eff_flags = flags and (not restore_cpsr) and bool(live_flags & FL_NZ)
        setc = flags and (not restore_cpsr) and bool(live_flags & FL_C)
    else:
        eff_flags = flags and (not restore_cpsr) and bool(live_flags & FL_NZCV)
        setc = False
    extra = 0
    if form == 'IMM':
        rot = (opc >> 7) & 0x1E
        b = ror(opc & 0xFF, rot)
        pre = f'uint32_t b = 0x{b:X}u;'
        if setc and rot:
            pre += f' rc_setc(cpu, {1 if b & 0x80000000 else 0});'
    elif shift_kind == 'IMM':
        rm = opc & 0xF
        pre = f'uint32_t b = {reg_read(rm, r15)}; ' + shift_imm(kind, (opc >> 7) & 0x1F, setc)
    else:  # REG
        rm, rs = opc & 0xF, (opc >> 8) & 0xF
        if rm == 15 or rs == 15 or rn == 15 or rd == 15:
            return None
        extra = 1
        pre = f'uint32_t b = cpu->R[{rm}]; ' + shift_reg(kind, f'cpu->R[{rs}]', setc)
    if extra and jump:
        if restore_cpsr:
            return None
        code_c_expr = f'({code_c_expr} + {extra})'
    a_stmt = f'uint32_t a = {reg_read(rn, r15)};' if op not in ('MOV', 'MVN') else ''
    return _alu_body(op, eff_flags, a_stmt, extra, pre, 'a', 'b', rd, jump, code_c_expr, restore_cpsr, cc_arg)


def thumb_op(handler, opc, addr, sfx='1', static_code=None, lit_ctx=None, live_flags=FL_NZCV):
    """Returns (code_str, kind, meta) or None."""
    r15 = addr + 4
    code_c_expr = str(static_code) if static_code is not None else ('0' if (addr & 2) else 'cpu->CodeCycles')
    if handler == 'T_B':
        off = ((opc & 0x7FF) ^ 0x400) - 0x400
        tgt = (r15 + (off << 1)) & 0xFFFFFFFF
        return (f'rc_chain_indirect(cpu, 0x{(tgt | 1):08X}u);', 'JUMP', tgt)
    if handler == 'T_BCOND' and ((opc >> 8) & 0xF) < 14:
        off = ((opc & 0xFF) ^ 0x80) - 0x80
        tgt = (r15 + (off << 1)) & 0xFFFFFFFF
        cc = ARM_COND[(opc >> 8) & 0xF]
        return ((cc, tgt), 'BCOND', tgt)
    if handler == 'T_BL_LONG_1':
        off = (((opc & 0x7FF) ^ 0x400) - 0x400) << 12
        return (f'{{ cpu->R[14] = 0x{(r15 + off) & 0xFFFFFFFF:08X}u; }}', 'PURE', 0)
    if handler == 'T_BL_LONG_2' and (opc & (1 << 12) or not opc & 1):
        fix = 'pc |= 1;' if opc & (1 << 12) else 'pc &= ~3u;'
        return (f'{{ uint32_t pc = cpu->R[14] + {(opc & 0x7FF) << 1}u; {fix} '
                f'cpu->R[14] = 0x{(r15 - 2) | 1:08X}u; rc_chain_indirect(cpu, pc); }}', 'JUMP', None)
    if handler == 'T_PUSH':
        rlist = (opc & 0xFF) | (0x4000 if (opc & 0x100) else 0)
        n = bin(rlist).count('1')
        if n == 0:
            return None
        if n == 1:
            idx = rlist.bit_length() - 1
            return (f'{{ uint32_t base = cpu->R[13] - 4u; cpu->R[13] = base; rc_dw32_cd{sfx}(cpu, base, cpu->R[{idx}]); }}', 'MEM', None)
        return (f'{{ uint32_t base = cpu->R[13] - {4 * n}u; cpu->R[13] = base; rc_stm_cd{sfx}(cpu, base, 0x{rlist:X}u); }}', 'MEM', None)
    if handler == 'T_POP':
        rlist = (opc & 0xFF) | (0x8000 if (opc & 0x100) else 0)
        n = bin(rlist).count('1')
        if n == 0:
            return None
        if rlist & 0x8000:
            return (f'{{ uint32_t base = cpu->R[13]; uint32_t pc = rc_ldm_only(cpu, base, 0x{rlist:X}u); '
                    f'cpu->R[13] = base + {4 * n}u; rc_chain_indirect_cdi(cpu, pc); }}', 'JUMP', None)
        if n == 1:
            idx = rlist.bit_length() - 1
            return (f'{{ uint32_t base = cpu->R[13]; uint32_t v = rc_dr32_cdi{sfx}(cpu, base); '
                    f'cpu->R[13] = base + 4u; cpu->R[{idx}] = v; }}', 'MEM', None)
        return (f'{{ uint32_t base = cpu->R[13]; rc_ldm_cdi{sfx}(cpu, base, 0x{rlist:X}u); cpu->R[13] = base + {4 * n}u; }}', 'MEM', None)
    rd_, rb_ = opc & 7, (opc >> 3) & 7
    if handler in ('T_STR_IMM', 'T_LDR_IMM'):
        o = (opc >> 4) & 0x7C
        if handler == 'T_STR_IMM':
            return (f'{{ uint32_t ad = {o}u + cpu->R[{rb_}]; rc_dw32_cd{sfx}(cpu, ad, cpu->R[{rd_}]); }}', 'MEM', None)
        return (f'{{ uint32_t ad = {o}u + cpu->R[{rb_}]; cpu->R[{rd_}] = rc_dr32_ror_cdi{sfx}(cpu, ad); }}', 'MEM', None)
    if handler in ('T_STRB_IMM', 'T_LDRB_IMM', 'T_STRH_IMM', 'T_LDRH_IMM'):
        size = '8' if 'B_' in handler else '16'
        o = ((opc >> 6) & 0x1F) if size == '8' else ((opc >> 5) & 0x3E)
        if handler.startswith('T_STR'):
            return (f'{{ uint32_t ad = {o}u + cpu->R[{rb_}]; rc_dw{size}_cd{sfx}(cpu, ad, cpu->R[{rd_}]); }}', 'MEM', None)
        return (f'{{ uint32_t ad = {o}u + cpu->R[{rb_}]; cpu->R[{rd_}] = rc_dr{size}_cdi{sfx}(cpu, ad); }}', 'MEM', None)
    if handler in ('T_STR_SPREL', 'T_LDR_SPREL'):
        o, r = (opc << 2) & 0x3FC, (opc >> 8) & 7
        if handler == 'T_STR_SPREL':
            return (f'{{ uint32_t ad = {o}u + cpu->R[13]; rc_dw32_cd{sfx}(cpu, ad, cpu->R[{r}]); }}', 'MEM', None)
        return (f'{{ uint32_t ad = {o}u + cpu->R[13]; cpu->R[{r}] = rc_dr32_cdi{sfx}(cpu, ad); }}', 'MEM', None)
    if handler == 'T_LDR_PCREL':
        r = (opc >> 8) & 7
        ad = ((r15 & ~2) + ((opc & 0xFF) << 2)) & 0xFFFFFFFF
        lit = try_lit_load(ad, r, static_code, lit_ctx)
        if lit is not None:
            return lit
        return (f'{{ cpu->R[{r}] = rc_dr32_cdi{sfx}(cpu, 0x{ad:08X}u); }}', 'MEM', None)
    if handler == 'T_BX':
        hs = (opc >> 3) & 0xF
        return (f'rc_chain_indirect(cpu, {reg_read(hs, r15)});', 'JUMP', None)
    if handler == 'T_BLX_REG':
        hs = (opc >> 3) & 0xF
        return (f'{{ uint32_t t = {reg_read(hs, r15)}; cpu->R[14] = 0x{r15 - 1:08X}u; rc_chain_indirect(cpu, t); }}', 'JUMP', None)
    if handler in ('T_STRB_REG', 'T_STRH_REG', 'T_LDRB_REG', 'T_LDRH_REG', 'T_LDRSB_REG', 'T_LDRSH_REG'):
        ro = (opc >> 6) & 7
        size = '8' if 'B_' in handler else '16'
        ad = f'uint32_t ad = cpu->R[{rb_}] + cpu->R[{ro}];'
        if handler.startswith('T_STR'):
            return (f'{{ {ad} rc_dw{size}_cd{sfx}(cpu, ad, cpu->R[{rd_}]); }}', 'MEM', None)
        if handler == 'T_LDRSB_REG':
            return (f'{{ {ad} cpu->R[{rd_}] = (uint32_t)(int32_t)(int8_t)rc_dr8_cdi{sfx}(cpu, ad); }}', 'MEM', None)
        if handler == 'T_LDRSH_REG':
            return (f'{{ {ad} cpu->R[{rd_}] = (uint32_t)(int32_t)(int16_t)rc_dr16_cdi{sfx}(cpu, ad); }}', 'MEM', None)
        return (f'{{ {ad} cpu->R[{rd_}] = rc_dr{size}_cdi{sfx}(cpu, ad); }}', 'MEM', None)
    if handler in ('T_STMIA', 'T_LDMIA') and opc & 0xFF:
        rb = (opc >> 8) & 7
        rlist = opc & 0xFF
        n = bin(rlist).count('1')
        load = handler == 'T_LDMIA'
        if load:
            wb_s = '' if (rlist & (1 << rb)) else f' cpu->R[{rb}] = base + {4 * n}u;'
            if n == 1:
                idx = rlist.bit_length() - 1
                return (f'{{ uint32_t base = cpu->R[{rb}]; uint32_t v = rc_dr32_cdi{sfx}(cpu, base); cpu->R[{idx}] = v;{wb_s} }}', 'MEM', None)
            return (f'{{ uint32_t base = cpu->R[{rb}]; rc_ldm_cdi{sfx}(cpu, base, 0x{rlist:X}u);{wb_s} }}', 'MEM', None)
        if n == 1:
            idx = rlist.bit_length() - 1
            return (f'{{ uint32_t base = cpu->R[{rb}]; rc_dw32_cd{sfx}(cpu, base, cpu->R[{idx}]); cpu->R[{rb}] = base + 4u; }}', 'MEM', None)
        return (f'{{ uint32_t base = cpu->R[{rb}]; rc_stm_cd{sfx}(cpu, base, 0x{rlist:X}u); cpu->R[{rb}] = base + {4 * n}u; }}', 'MEM', None)
    if handler in ('T_STR_REG', 'T_LDR_REG'):
        ro = (opc >> 6) & 7
        if handler == 'T_STR_REG':
            return (f'{{ uint32_t ad = cpu->R[{rb_}] + cpu->R[{ro}]; rc_dw32_cd{sfx}(cpu, ad, cpu->R[{rd_}]); }}', 'MEM', None)
        return (f'{{ uint32_t ad = cpu->R[{rb_}] + cpu->R[{ro}]; cpu->R[{rd_}] = rc_dr32_ror_cdi{sfx}(cpu, ad); }}', 'MEM', None)
    rd, rs, rn = opc & 7, (opc >> 3) & 7, (opc >> 6) & 7
    imm5, rd8, imm8 = (opc >> 6) & 0x1F, (opc >> 8) & 7, opc & 0xFF
    need_nz = bool(live_flags & FL_NZ)
    need_c = bool(live_flags & FL_C)
    need_nzcv = bool(live_flags & FL_NZCV)
    if handler in ('T_LSL_IMM', 'T_LSR_IMM', 'T_ASR_IMM'):
        kind = handler[2:5]
        sh = shift_imm(kind, imm5, need_c)
        nz = ' rc_nz(cpu, b);' if need_nz else ''
        if not sh and not nz:
            return (f'{{ cpu->R[{rd}] = cpu->R[{rs}]; }}', 'PURE', 0)
        return (f'{{ uint32_t b = cpu->R[{rs}]; {sh} cpu->R[{rd}] = b;{nz} }}', 'PURE', 0)
    if handler in ('T_ADD_REG_', 'T_SUB_REG_', 'T_ADD_IMM_', 'T_SUB_IMM_'):
        b = f'cpu->R[{rn}]' if 'REG' in handler else f'{rn}u'
        plus = handler.startswith('T_ADD')
        if not need_nzcv:
            op_sym = '+' if plus else '-'
            return (f'{{ cpu->R[{rd}] = cpu->R[{rs}] {op_sym} {b}; }}', 'PURE', 0)
        fn = 'rc_add_nzcv' if plus else 'rc_sub_nzcv'
        return (f'{{ cpu->R[{rd}] = {fn}(cpu, cpu->R[{rs}], {b}); }}', 'PURE', 0)
    if handler == 'T_MOV_IMM':
        if not need_nz:
            return (f'{{ cpu->R[{rd8}] = {imm8}u; }}', 'PURE', 0)
        return (f'{{ cpu->R[{rd8}] = {imm8}u; rc_nz(cpu, {imm8}u); }}', 'PURE', 0)
    if handler in ('T_CMP_IMM', 'T_ADD_IMM', 'T_SUB_IMM'):
        if handler == 'T_CMP_IMM':
            if not need_nzcv:
                return ('', 'PURE', 0)
            return (f'{{ rc_cmp_nzcv(cpu, cpu->R[{rd8}], {imm8}u); }}', 'PURE', 0)
        if not need_nzcv:
            op_sym = '+=' if handler == 'T_ADD_IMM' else '-='
            return (f'{{ cpu->R[{rd8}] {op_sym} {imm8}u; }}', 'PURE', 0)
        fn = 'rc_add_nzcv' if handler == 'T_ADD_IMM' else 'rc_sub_nzcv'
        return (f'{{ cpu->R[{rd8}] = {fn}(cpu, cpu->R[{rd8}], {imm8}u); }}', 'PURE', 0)
    logic = {'T_AND_REG': 'a & b', 'T_EOR_REG': 'a ^ b', 'T_ORR_REG': 'a | b', 'T_BIC_REG': 'a & ~b'}
    if handler in logic:
        nz = ' rc_nz(cpu, r);' if need_nz else ''
        return (f'{{ uint32_t a = cpu->R[{rd}]; uint32_t b = cpu->R[{rs}]; uint32_t r = {logic[handler]}; '
                f'cpu->R[{rd}] = r;{nz} }}', 'PURE', 0)
    if handler == 'T_TST_REG':
        if not need_nz:
            return ('', 'PURE', 0)
        return (f'{{ rc_tst_nz(cpu, cpu->R[{rd}], cpu->R[{rs}]); }}', 'PURE', 0)
    if handler == 'T_MVN_REG':
        if not need_nz:
            return (f'{{ cpu->R[{rd}] = ~cpu->R[{rs}]; }}', 'PURE', 0)
        return (f'{{ uint32_t r = ~cpu->R[{rs}]; cpu->R[{rd}] = r; rc_nz(cpu, r); }}', 'PURE', 0)
    if handler == 'T_NEG_REG':
        if not need_nzcv:
            return (f'{{ cpu->R[{rd}] = 0u - cpu->R[{rs}]; }}', 'PURE', 0)
        return (f'{{ cpu->R[{rd}] = rc_sub_nzcv(cpu, 0u, cpu->R[{rs}]); }}', 'PURE', 0)
    if handler in ('T_CMP_REG', 'T_CMN_REG'):
        if not need_nzcv:
            return ('', 'PURE', 0)
        fn = 'rc_cmn_nzcv' if handler == 'T_CMN_REG' else 'rc_cmp_nzcv'
        return (f'{{ {fn}(cpu, cpu->R[{rd}], cpu->R[{rs}]); }}', 'PURE', 0)
    if handler == 'T_ADC_REG':
        if not need_nzcv:
            return (f'{{ cpu->R[{rd}] = cpu->R[{rd}] + cpu->R[{rs}] + (cpu->CPSR & 0x20000000u ? 1u : 0u); }}', 'PURE', 0)
        return (f'{{ uint32_t a = cpu->R[{rd}]; uint32_t b = cpu->R[{rs}]; uint32_t t = a + b; '
                f'uint32_t k = (cpu->CPSR & 0x20000000u ? 1u : 0u); uint32_t r = t + k; cpu->R[{rd}] = r; '
                f'rc_nzcv(cpu, r, rc_carry_add(a, b) | rc_carry_add(t, k), rc_overflow_adc(a, b, k)); }}', 'PURE', 0)
    if handler == 'T_SBC_REG':
        if not need_nzcv:
            return (f'{{ cpu->R[{rd}] = cpu->R[{rd}] - cpu->R[{rs}] - (cpu->CPSR & 0x20000000u ? 0u : 1u); }}', 'PURE', 0)
        return (f'{{ uint32_t a = cpu->R[{rd}]; uint32_t b = cpu->R[{rs}]; uint32_t t = a - b; '
                f'uint32_t k = (cpu->CPSR & 0x20000000u ? 0u : 1u); uint32_t r = t - k; cpu->R[{rd}] = r; '
                f'rc_nzcv(cpu, r, rc_carry_sub(a, b) & rc_carry_sub(t, k), rc_overflow_sbc(a, b, k)); }}', 'PURE', 0)
    if handler in ('T_LSL_REG', 'T_LSR_REG', 'T_ASR_REG', 'T_ROR_REG'):
        if need_c:
            sh = {
                'T_LSL_REG': 'if (s > 31) { rc_setc(cpu, s > 32 ? 0 : (a & 1u)); a = 0; } '
                             'else if (s > 0) { rc_setc(cpu, a & (1u << (32 - s))); a <<= s; }',
                'T_LSR_REG': 'if (s > 31) { rc_setc(cpu, s > 32 ? 0 : (a & 0x80000000u)); a = 0; } '
                             'else if (s > 0) { rc_setc(cpu, a & (1u << (s - 1))); a >>= s; }',
                'T_ASR_REG': 'if (s > 31) { rc_setc(cpu, a & 0x80000000u); a = (uint32_t)((int32_t)a >> 31); } '
                             'else if (s > 0) { rc_setc(cpu, a & (1u << (s - 1))); a = (uint32_t)((int32_t)a >> s); }',
                'T_ROR_REG': 'if (s > 0) rc_setc(cpu, a & (1u << ((s - 1) & 31))); a = rc_ror(a, s & 0x1F);',
            }[handler]
        else:
            sh = {
                'T_LSL_REG': 'a = (s > 31u) ? 0u : (a << s);',
                'T_LSR_REG': 'a = (s > 31u) ? 0u : (a >> s);',
                'T_ASR_REG': 'a = (uint32_t)((int32_t)a >> (s > 31u ? 31u : s));',
                'T_ROR_REG': 'a = rc_ror(a, s & 0x1Fu);',
            }[handler]
        nz = ' rc_nz(cpu, a);' if need_nz else ''
        return (f'{{ uint32_t a = cpu->R[{rd}]; uint32_t s = cpu->R[{rs}] & 0xFFu; {sh} cpu->R[{rd}] = a;{nz} }}', 'PURE', 1)
    if handler == 'T_MUL_REG':
        if not need_nz:
            return (f'{{ cpu->R[{rd}] *= cpu->R[{rs}]; }}', 'PURE', 3)
        return (f'{{ uint32_t r = cpu->R[{rd}] * cpu->R[{rs}]; cpu->R[{rd}] = r; rc_nz(cpu, r); }}', 'PURE', 3)
    if handler in ('T_ADD_HIREG', 'T_CMP_HIREG', 'T_MOV_HIREG'):
        hd, hs = (opc & 7) | ((opc >> 4) & 8), (opc >> 3) & 0xF
        if handler == 'T_CMP_HIREG':
            if not need_nzcv:
                return ('', 'PURE', 0)
            return (f'{{ rc_cmp_nzcv(cpu, {reg_read(hd, r15)}, {reg_read(hs, r15)}); }}', 'PURE', 0)
        if hd == 15 and handler == 'T_ADD_HIREG':
            return (f'rc_chain_indirect_extra(cpu, (0x{r15:08X}u + {reg_read(hs, r15)}) | 1u, {code_c_expr});', 'JUMP', None)
        if handler == 'T_MOV_HIREG' and opc == 0x46E4:
            return None
        if hd == 15 and handler == 'T_MOV_HIREG':
            return (f'rc_chain_indirect_extra(cpu, {reg_read(hs, r15)} | 1u, {code_c_expr});', 'JUMP', None)
        hs_e = reg_read(hs, r15)
        val = f'{reg_read(hd, r15)} + {hs_e}' if handler == 'T_ADD_HIREG' else hs_e
        return (f'{{ cpu->R[{hd}] = {val}; }}', 'PURE', 0)
    if handler == 'T_ADD_PCREL':
        ad = ((r15 & ~2) + (imm8 << 2)) & 0xFFFFFFFF
        return (f'{{ cpu->R[{rd8}] = 0x{ad:08X}u; }}', 'PURE', 0)
    if handler == 'T_ADD_SPREL':
        return (f'{{ cpu->R[{rd8}] = cpu->R[13] + {imm8 << 2}u; }}', 'PURE', 0)
    if handler == 'T_ADD_SP':
        d = (opc & 0x7F) << 2
        return (f'{{ cpu->R[13] {"-" if opc & 0x80 else "+"}= {d}u; }}', 'PURE', 0)
    return None
