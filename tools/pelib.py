"""Small PE32+ reader shared by the Lockhart tools. Pure Python, no dependencies."""
import struct

DD_NAMES = ['EXPORT', 'IMPORT', 'RESOURCE', 'EXCEPTION', 'SECURITY', 'BASERELOC', 'DEBUG', 'ARCH',
            'GLOBALPTR', 'TLS', 'LOAD_CONFIG', 'BOUND_IMPORT', 'IAT', 'DELAY_IMPORT', 'CLR', 'RESERVED']


class PE:
    def __init__(self, path):
        self.path = path
        self.b = b = open(path, 'rb').read()
        if b[:2] != b'MZ':
            raise ValueError('no MZ header (encrypted or not a PE)')
        pe = struct.unpack_from('<I', b, 0x3C)[0]
        if b[pe:pe + 4] != b'PE\0\0':
            raise ValueError('no PE signature (likely still encrypted)')
        self.machine, nsec, self.timestamp, _, _, optsz, self.characteristics = struct.unpack_from('<HHIIIHH', b, pe + 4)
        opt = pe + 24
        self.magic = struct.unpack_from('<H', b, opt)[0]
        if self.magic != 0x20B:
            raise ValueError('not PE32+')
        self.entry = struct.unpack_from('<I', b, opt + 16)[0]
        self.image_base = struct.unpack_from('<Q', b, opt + 24)[0]
        self.size_of_image = struct.unpack_from('<I', b, opt + 56)[0]
        self.subsystem, self.dll_characteristics = struct.unpack_from('<HH', b, opt + 68)
        ndd = struct.unpack_from('<I', b, opt + 108)[0]
        self.dd = [struct.unpack_from('<II', b, opt + 112 + 8 * i) for i in range(ndd)]
        self.sections = []
        st = opt + optsz
        for i in range(nsec):
            name, vs, va, rs, rp = struct.unpack_from('<8sIIII', b, st + 40 * i)
            ch = struct.unpack_from('<I', b, st + 40 * i + 36)[0]
            self.sections.append(dict(name=name.rstrip(b'\0').decode('latin1'), vsize=vs, va=va,
                                      rawsize=rs, rawptr=rp, chars=ch))

    def off(self, rva):
        for s in self.sections:
            if s['va'] <= rva < s['va'] + max(s['vsize'], s['rawsize']):
                o = rva - s['va']
                return s['rawptr'] + o if o < s['rawsize'] else None
        return None

    def cstr(self, o):
        return self.b[o:self.b.index(b'\0', o)].decode('latin1')

    def _thunks(self, rva):
        out, t = [], self.off(rva)
        while t is not None:
            v = struct.unpack_from('<Q', self.b, t)[0]
            if v == 0:
                break
            if v >> 63:
                out.append({'ordinal': v & 0xFFFF})
            else:
                ho = self.off(v & 0x7FFFFFFF)
                out.append({'name': self.cstr(ho + 2) if ho is not None else '?'})
            t += 8
        return out

    def imports(self):
        """[{dll, delay, functions:[{name}|{ordinal}]}] in table order."""
        res = []
        rva = self.dd[1][0]
        o = self.off(rva) if rva else None
        while o is not None:
            oft, _, _, nm, ft = struct.unpack_from('<IIIII', self.b, o)
            if nm == 0 and ft == 0:
                break
            res.append(dict(dll=self.cstr(self.off(nm)), delay=False, functions=self._thunks(oft or ft)))
            o += 20
        if len(self.dd) > 13 and self.dd[13][0]:
            o = self.off(self.dd[13][0])
            while o is not None:
                _, nm, _, _, intr = struct.unpack_from('<IIIII', self.b, o)
                if nm == 0:
                    break
                res.append(dict(dll=self.cstr(self.off(nm)), delay=True, functions=self._thunks(intr)))
                o += 32
        return res

    def exports(self):
        rva = self.dd[0][0]
        if not rva:
            return []
        ex = self.off(rva)
        n = struct.unpack_from('<I', self.b, ex + 24)[0]
        names = struct.unpack_from('<I', self.b, ex + 32)[0]
        return [self.cstr(self.off(struct.unpack_from('<I', self.b, self.off(names) + 4 * i)[0])) for i in range(n)]

    def tls(self):
        rva = self.dd[9][0] if len(self.dd) > 9 else 0
        if not rva:
            return None
        s, e, idx, cb, zf, ch = struct.unpack_from('<QQQQII', self.b, self.off(rva))
        cbs, o = [], self.off(cb - self.image_base) if cb else None
        while o is not None:
            v = struct.unpack_from('<Q', self.b, o)[0]
            if not v:
                break
            cbs.append(v)
            o += 8
        return dict(start=s, end=e, index_addr=idx, zero_fill=zf, size=e - s + zf, callbacks=cbs)
