"""Keep the same card updates in the hand-written TU3 replacement chains."""
from ppc_cards import FRAME, STACK, STORE
import re


def native_stores(text):
    lines = ['#include "packaging/switch/asset_pages.h"']
    previous = b''
    for line in text.splitlines():
        code = line.strip().encode()
        match = STORE.match(code)
        if match:
            dest = match[1] or match[2]
            stack = STACK.fullmatch(dest) or (dest == b'ea' and FRAME.fullmatch(previous))
            if not stack and not dest.startswith((b'sp - ', b'sp + ', b'reg_r1.u32 ', b'bank.r1.u32 ')):
                if (b'++' in dest or b'--' in dest or
                    not re.fullmatch(rb'[a-zA-Z0-9_. +&~-]+', dest) or not code.endswith(b';')):
                    raise ValueError(code)
                line = f'{{ {line.strip()} ng2::nx::MarkGuestStore(base, {dest.decode()}); }}'
        elif b'REX_STORE_' in code or b'store_si128((simde__m128i*)REX_RAW_ADDR' in code:
            raise ValueError(code)
        lines.append(line)
        previous = code
    return '\n'.join(lines) + '\n'
