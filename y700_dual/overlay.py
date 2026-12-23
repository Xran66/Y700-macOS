#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build a v0.14.0-only driver overlay in the isolated WSL staging area."""
import hashlib, json, struct, subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
REPO = ROOT/'y700-macos'
SRC = REPO/'drivers/soc/power/Sm8750Power'
WORK = Path('/root/y700-combined')
def _kext():
    return WORK/'native-kexts'
def _power():
    return _kext()/'ErhaiPower'
def run(*args):
    subprocess.run(list(map(str,args)),check=True)

def change(s, before, after):
    assert s.count(before)==1, before
    return s.replace(before,after)

def prepare():
    _power().mkdir(parents=True, exist_ok=True)
    header = (SRC/'ChargeContract.h').read_text()
    key = 'static inline int sm8750_contract_receive('
    header = change(header, key,
        'static unsigned route_change(Sm8750ChargeContract *, unsigned);\n'
        'static int commit_selected(Sm8750ChargeContract *, uint64_t);\n'+key)
    key = 'payload = (cci >> 8) & 255u;'
    header = change(header, key, 'cci = route_change(c, cci);\n    '+key)
    header = change(header, 'sm8750_contract_publish(c, now_ms); return 2;', 'return commit_selected(c, now_ms);')
    (WORK/'Y700Contract.h').write_text(header)
    run('clang','-target','arm64e-apple-ios26.0','-O2','-ffreestanding',
        '-mbranch-protection=pac-ret+b-key','-mno-red-zone','-ffixed-x18','-fno-jump-tables',
        '-Wall','-Wextra','-Werror','-I',WORK,'-c',HERE/'dual.c','-o',_power()/'Y700Dual.o')

def commands(b):
    p=32
    assert struct.unpack_from('<I',b)[0]==0xfeedfacf
    for _ in range(struct.unpack_from('<I',b,16)[0]):
        cmd,size=struct.unpack_from('<II',b,p)
        yield cmd,p
        p+=size

def load(name,digest):
    data=bytearray((Path('/root/y700-build/native-kexts')/name).read_bytes())
    assert hashlib.sha256(data).hexdigest()==digest
    cmds=dict(commands(data))
    sec=cmds[0x19]+72
    assert data[sec:sec+7]==b'__text\0'
    base=struct.unpack_from('<I',data,sec+48)[0]
    return data,cmds,sec,base

def branch(src,dst):
    assert (dst-src)%4==0
    return 0x14000000|(((dst-src)//4)&0x3ffffff)

def host():
    name='Sm8750UsbHost/Sm8750UsbHost.o'
    b,_,_,base=load(name,'83bc6ff11f4a9182b8f93720c998321881df53b00032a6d78e950527662bed39')
    # Share the two identical invalid-snapshot paths. Admit exactly ID 1 or 2,
    # preserving validity, size, time and version checks plus the original ID.
    assert b[base+0x7fe4:base+0x7ff8]==b[base+0x8008:base+0x801c]
    for pc,inst in [(0x7fb0,0x54000000|((0x7fe8-0x7fb0)//4<<5)|1),
                    (0x7fe4,branch(0x7fe4,0x8008)),(0x7fe8,0x7100091f),
                    (0x7fec,0x54000000|(((0x7fb4-0x7fec)//4&0x7ffff)<<5)),
                    (0x7ff0,branch(0x7ff0,0x8008))]:
        struct.pack_into('<I',b,base+pc,inst)
    (_kext()/name).write_bytes(b)

def power():
    name='ErhaiPower/ErhaiPower.o'
    b,cmds,sec,base=load(name,'57f2d806f88096ac5c18dc7779fac5db9fbf58f4d439d1ff93b5b6abd8851838')
    sym=cmds[2]; dysym=cmds[11]
    sy,n,st,sz=struct.unpack_from('<4I',b,sym+8)
    assert sy+16*n==st and st+sz==len(b)
    # Append an undefined external, resolved by kc_native in this same bundle.
    b[st:st]=struct.pack('<IBBHQ',sz,1,0,0,0)
    b.extend(b'_y700_receive\0')
    b.extend(bytes(-len(b)%8))
    struct.pack_into('<III',b,sym+12,n+1,st+16,len(b)-st-16)
    count=struct.unpack_from('<I',b,dysym+28)[0]
    struct.pack_into('<I',b,dysym+28,count+1)
    offset,num=struct.unpack_from('<II',b,sec+56)
    rel=list(struct.iter_unpack('<II',b[offset:offset+8*num]))
    assert not any(0x2738<=addr<0x2760 for addr,_ in rel)
    # Reuse the session address relocations with the charge contract's offset.
    for addr,info in rel.copy():
        if addr in (0x2760,0x2764):
            if info>>28==10:
                assert info&0xffffff==0x335
                info=(info&0xff000000)|0x298
            rel.append((addr-0x28,info))
    rel.append((0x274c,0x2d000000|n))
    assert len(rel)==num+5
    struct.pack_into('<II',b,sec+56,len(b),len(rel))
    for row in sorted(rel,key=lambda r:-r[0]):
        b.extend(struct.pack('<II',*row))
    # worker(): x21=now_ms; Frame.size and Frame.bytes at sp+40c/410.
    # Preserve x25 (queue stride). Resume original connector publication.
    code=[0x90000000,0x91000000,0xaa1503e1,0x911043e2,0xb9440fe3,
          0x94000000,0x2a0003e8,0x37f80008|((0x2e0c-0x2754)//4<<5),
          branch(0x2758,0x30ac)]
    struct.pack_into('<9I',b,base+0x2738,*code)
    (_kext()/name).write_bytes(b)
    listing=_power()/'objects.json'
    files=json.loads(listing.read_text())
    extra='/build/native-kexts/ErhaiPower/Y700Dual.o'
    if extra not in files: files.append(extra)
    listing.write_text(json.dumps(files))

if __name__=='__main__':
    prepare()
    host()
    power()
