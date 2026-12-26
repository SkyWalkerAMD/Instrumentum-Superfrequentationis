from pathlib import Path
from zipfile import ZipFile
import struct
def cstring(data, at):
    return data[at:data.index(b'\0',at)].decode('utf-8','replace')
def symtab(blob):
    sh,n,count,ix = struct.unpack_from('<Q',blob,0x28)[0], *struct.unpack_from('<HHH',blob,0x3a)
    sections=[struct.unpack_from('<IIQQQQIIQQ',blob,sh+i*n) for i in range(count)]
    sec=next(s for s in sections if s[1]==2); strsec=sections[sec[6]]
    strings=blob[strsec[4]:strsec[4]+strsec[5]]
    result=[]
    for off in range(sec[4],sec[4]+sec[5],sec[9]):
        name,info,_,section,va,size=struct.unpack_from('<IBBHQQ',blob,off)
        if name and va: result.append((va,size,cstring(strings,name),info,section))
    return sorted(result)
def load():
    return ZipFile(Path('dist/octool-linux.zip')).read('octool-linux/octool')
if __name__=='__main__':
    for va,size,name,*other in symtab(load()):
        if ('7w790_mb' in name or '15w790_vrm_module' in name or 'W790_MB' in name or 'VRM_Module' in name) and size:
            print(hex(va),hex(size),name)
