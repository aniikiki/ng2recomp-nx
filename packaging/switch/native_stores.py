"""Keep the same card updates in the hand-written TU3 replacement chains."""
from ppc_cards import FRAME, LOCAL_SIMD, STACK, STORE
import re


# The native chain generator keeps r1 in a local PPCRegister across calls.
# Match the register itself, never r10/r11 or an arbitrary indexed pointer.
SP_COPY = re.compile(rb'(?<![\w.])(?:local_r1|locr1|mat_r1|reg_r1|bank\.r1)(?=\.)')
TEMP = rb'((?:ctx\.r|r|locr|local_r|mat_r|reg_r|bank\.r)\d+)'
ADD_SP = re.compile(TEMP + rb'\.s64 = ctx\.r1\.s64 \+ (-?\d+);')
ALIGN = re.compile(rb'ea = \(' + TEMP + rb'\.u32\) & ~0xF;')
STATE_LEAF = re.compile(rb'.* void state_[0-9A-F]{8}\(PPCContext& ctx, StateBank& bank, uint8_t\* base\) \{')
DEVICE_WORD = re.compile(rb'bank\.r3\.u32 \+ (\d+)')


def stack_temp(code, prior):
    """Follow one fixed stack displacement across pure vector arithmetic."""
    add = ADD_SP.fullmatch(SP_COPY.sub(b'ctx.r1', code))
    if add and -32768 <= int(add[2]) < 32768:
        return add[1]
    if code.startswith(b'//') or code == b'ctx.fpscr.enableFlushModeUnconditional();':
        return prior
    if (LOCAL_SIMD.match(code) and code.count(b';') == 1 and code.endswith(b');')
            and not re.search(rb'=|\+\+|--|\b(?!simde_mm_)\w+\(', code)):
        return prior
    # In particular, discard proofs across labels, calls and partial GPR writes.
    return None


def native_stores(text):
    lines = ['#include "packaging/switch/asset_pages.h"']
    previous = b''
    temp = None
    vector_spill = False
    state_leaf = False
    for line in text.splitlines():
        code = line.strip().encode()
        if code == b'}':
            state_leaf = False
        elif STATE_LEAF.fullmatch(code):
            state_leaf = True
        match = STORE.match(code)
        if match:
            dest = match[1] or match[2]
            stack = STACK.fullmatch(SP_COPY.sub(b'ctx.r1', dest))
            if dest == b'ea':
                stack = (FRAME.fullmatch(SP_COPY.sub(b'ctx.r1', previous)) or
                         (vector_spill and code.startswith(b'simde_mm_store_si128(')))
            if not stack and not dest.startswith((b'sp - ', b'sp + ')):
                if (b'++' in dest or b'--' in dest or
                    not re.fullmatch(rb'[a-zA-Z0-9_. +&~-]+', dest) or not code.endswith(b';')):
                    raise ValueError(code)
                mark = f'ng2::nx::MarkGuestStore(base, {dest.decode()});'
                # Only physical aliases at or above 0xa0000000 are armed.
                # The inlined state dispatch proves this same bound once
                # per setter. Keep an explicit check here so even a direct
                # call remains safe. Indirect pointers retain their marks.
                member = DEVICE_WORD.fullmatch(dest) if state_leaf else None
                if member and int(member[1]) <= 0x4000 - 8 and code.startswith((b'REX_STORE_U32(', b'REX_STORE_U64(')):
                    mark = 'if (bank.r3.u32 > 0x9fffc000u) ' + mark
                # The TU3 event cursor is in the fixed 0x84... table.
                # Test the complete destination, including a page crossing,
                # so unrelated code with the same addressing stays covered.
                if dest == b'locr8.u32 + 20' and code.startswith(b'REX_STORE_U32('):
                    mark = 'if (locr8.u32 >= 0xa0000000u - 23u) ' + mark
                line = f'{{ {line.strip()} {mark} }}'
        elif b'REX_STORE_' in code or b'store_si128((simde__m128i*)REX_RAW_ADDR' in code:
            raise ValueError(code)
        lines.append(line)
        address = ALIGN.fullmatch(code)
        vector_spill = bool(address and temp == address[1])
        temp = stack_temp(code, temp)
        previous = code
    return '\n'.join(lines) + '\n'
