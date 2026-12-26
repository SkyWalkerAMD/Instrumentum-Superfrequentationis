"""Read selected, hash-pinned 1.5.06 ELF and PE records without loading either application."""
import struct
import zipfile
import hashlib
from pathlib import Path

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
import pefile

ROOT = Path(__file__).resolve().parents[4]
ELF_HASH = '44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10'
PE_HASH = '04a6a6043b9b653737a3e7030ded0cd3f67289575f6959ef8096b0b1a2a1c609'

def sha(buf):
    return hashlib.sha256(buf).hexdigest()

class Images:
    def __init__(self):
        with zipfile.ZipFile(ROOT / 'dist/octool-linux.zip') as stream:
            self.elf = stream.read('octool-linux/octool')
        self.pe = (ROOT.parent / 'octool-windows/Tool.exe').read_bytes()
        assert sha(self.elf) == ELF_HASH and sha(self.pe) == PE_HASH
        phoff,shoff = struct.unpack_from('<QQ', self.elf,32)
        phsize,phcount,shsize,shcount = struct.unpack_from('<HHHH', self.elf,54)
        self.esegs = []
        for n in range(phcount):
            typ,_,off,va,_,filesz,_,_ = struct.unpack_from('<II6Q',self.elf,phoff+n*phsize)
            if typ==1:
                self.esegs.append((va,off,filesz))
        sections = [struct.unpack_from('<II4QII2Q',self.elf,shoff+n*shsize) for n in range(shcount)]
        table = next(s for s in sections if s[1]==2)
        strtab = sections[table[6]]
        strings = self.elf[strtab[4]:strtab[4]+strtab[5]]
        self.syms, self.byaddr = {}, {}
        for n, typ, _, sec, add, size in struct.iter_unpack('<IBBHQQ', self.elf[table[4]:table[4]+table[5]]):
            if not n or not sec or not add:
                continue
            name = strings[n:strings.index(b'\0', n)].decode('utf-8')
            self.syms[name] = (add,size)
            if (typ & 15)==2:
                self.byaddr.setdefault(add,[]).append(name)
        self.exe = pefile.PE(data=self.pe,fast_load=True)
        self.psegs = [(s.VirtualAddress,s.PointerToRawData,s.SizeOfRawData) for s in self.exe.sections]
        self.base = self.exe.OPTIONAL_HEADER.ImageBase
        pdata = next(s for s in self.exe.sections if s.Name.rstrip(b'\0') == b'.pdata')
        self.runtime = [(a,b) for a,b,c in struct.iter_unpack('<III',pdata.get_data()[:pdata.Misc_VirtualSize]) if a and b]
        self.dis = Cs(CS_ARCH_X86,CS_MODE_64)
        self.dis.detail = True

    def raw(self, kind, at, count):
        buf, segments = (self.elf,self.esegs) if kind=='elf' else (self.pe,self.psegs)
        for va, off, n in segments:
            if va <= at and at + count <= va + n:
                return buf[off+at-va:off+at-va+count]
        raise ValueError((kind,hex(at),count))

    def p_rva(self, offset):
        return self.exe.get_rva_from_offset(offset)

    def pe_fn(self, pc):
        return next((a,b) for a,b in self.runtime if a<=pc<b)

    def symbols(self, cls, snippet=''):
        return [(name,at,size) for name,(at,size) in self.syms.items() if name.startswith('_ZN'+str(len(cls))+cls) and snippet in name]

def occurrences(data, needle):
    last = 0
    while True:
        pos = data.find(needle,last)
        if pos < 0:
            return
        yield pos
        last = pos+1

def qstrings(data,start):
    n = struct.unpack_from('<q',data,start+16)[0]//24
    result = []
    for i in range(n):
        ptr = start+i*24
        ref,length,alloc,pad,off = struct.unpack_from('<iIIIq',data,ptr)
        assert (ref,alloc,pad)==(-1,0,0)
        assert data[ptr+off+length]==0
        result.append(data[ptr+off:ptr+off+length].decode())
    return result

def pe_moc(images, cls):
    data = images.pe
    needle = cls.encode()+b'\0'
    for s in occurrences(data,needle):
        for n in range(1,150):
            start = s-24*n
            if start<0 or start%8 or data[start:start+4]!=b'\xff'*4:
                continue
            ref,length,alloc,pad,off = struct.unpack_from('<iIIIq',data,start)
            if not (length==len(cls) and alloc==pad==0 and off==24*n):
                continue
            strings = qstrings(data,start)
            assert strings[0]==cls
            va = images.base+images.p_rva(start)
            for p in occurrences(data,struct.pack('<Q',va)):
                meta, router = struct.unpack_from('<QQ',data,p+8)
                if meta<images.base or router<images.base:
                    continue
                mrva = meta-images.base
                h = struct.unpack('<14I',images.raw('pe',mrva,56))
                if h[0] not in (7,8) or h[1]!=0:
                    continue
                method_bytes = images.raw('pe',mrva+h[5]*4,h[4]*20)
                methods = [(strings[name],argc) for name,argc,_,_,_ in struct.iter_unpack('<5I',method_bytes)]
                return dict(strings=strings,methods=methods,header_rva=mrva,stringdata_rva=va-images.base,metacall_rva=router-images.base,instance_rva=images.p_rva(p-8))
    raise ValueError('No Qt5 metaobject for '+cls)

if __name__ == '__main__':
    import sys
    i = Images()
    for cls in ('intel_ctl','intel_memtime','adl_timings','intel_vf_curve','intel_mainstream','MainWindow','cpufunctions'):
        try:
            meta = pe_moc(i,cls)
            print(cls,hex(meta['metacall_rva']),len(meta['methods']),meta['methods'] if cls not in ('MainWindow','cpufunctions') else [x for x in meta['methods'] if any(k in x[0].lower() for k in ('intel','timing','vf','ratio'))])
            lo,hi=i.pe_fn(meta['metacall_rva'])
            print('dispatch',hex(lo),hex(hi),list(i.dis.disasm_lite(i.raw('pe',lo,min(hi-lo,65)),lo)))
        except Exception as err:
            print(type(err).__name__,str(err))
    for cls in ('intel_ctl','intel_memtime','adl_timings','intel_adl_memtime','intel_vf_curve','intel_mainstream'):
        print(cls,[(n,hex(a),s) for n,a,s in i.symbols(cls) if not ('qt_' in n or 'staticMeta' in n or 'C1E' in n or 'D1' in n or 'D0' in n)])
