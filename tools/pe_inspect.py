"""Print a readable report of a PE32+ file: headers, sections, TLS, exports, imports.

Usage:  python tools/pe_inspect.py <game.exe> [report.txt]
"""
import math
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from pelib import PE, DD_NAMES  # noqa: E402


def entropy(data):
    if not data:
        return 0.0
    cnt = [0] * 256
    for x in data:
        cnt[x] += 1
    n = len(data)
    return -sum(c / n * math.log2(c / n) for c in cnt if c)


def main(path, out=None):
    pe = PE(path)
    L = []
    P = L.append
    P(f'file: {os.path.basename(path)}  ({len(pe.b) / 2**20:.1f} MB)')
    P(f'machine=0x{pe.machine:04X} timestamp=0x{pe.timestamp:08X} entry=0x{pe.entry:X} '
      f'imagebase=0x{pe.image_base:X} sizeofimage={pe.size_of_image / 2**20:.1f} MB')
    P(f'subsystem={pe.subsystem} dllchars=0x{pe.dll_characteristics:04X}')
    for i, (r, s) in enumerate(pe.dd):
        if s:
            P(f'  dd[{i:2}] {DD_NAMES[i] if i < 16 else i:<13} rva=0x{r:08X} size=0x{s:X}')
    P('sections:')
    for s in pe.sections:
        raw = pe.b[s['rawptr']:s['rawptr'] + min(s['rawsize'], 1 << 20)]
        P(f"  {s['name']:<10} va=0x{s['va']:08X} vsize={s['vsize'] / 2**20:8.2f}MB "
          f"raw={s['rawsize'] / 2**20:8.2f}MB chars=0x{s['chars']:08X} entropy={entropy(raw):.2f}")
    t = pe.tls()
    if t:
        P(f"tls: size={t['size']} bytes, index@0x{t['index_addr']:X}, callbacks={[hex(c) for c in t['callbacks']]}")
    P(f'exports: {pe.exports()}')
    imps = pe.imports()
    P(f'imports: {len(imps)} DLLs, {sum(len(i["functions"]) for i in imps)} functions')
    for i in imps:
        P(f"[{i['dll']}{' (delay)' if i['delay'] else ''}] {len(i['functions'])}")
        for f in i['functions']:
            P('    ' + f.get('name', f"#ord{f.get('ordinal')}"))
    text = '\n'.join(L)
    if out:
        open(out, 'w', encoding='utf-8').write(text)
    print(text)


if __name__ == '__main__':
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    main(sys.argv[1], sys.argv[2] if len(sys.argv) > 2 else None)
