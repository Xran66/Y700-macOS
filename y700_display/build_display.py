#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""TB322FU overlay for the pinned v0.14.0 arm64e kernel objects."""
import hashlib,json,os,re,runpy,shutil,struct,subprocess,sys
from pathlib import Path
here=Path(__file__).resolve().parent
root=here.parent
sys.path.insert(0,str(root/'y700_av'))
import build as av
from overlay import commands,change
work=Path('/root/y700-display/build')
k=work/'native-kexts'
d=k/'Sm8750Dpu'
f=av.REPO/'drivers/soc/display/Sm8750Dpu'
av.W=work
av.K=k
for name,ext in [('Y700_ACF','acf'),('Y700_ACDB','acdb')]:
    os.environ.setdefault(name,'/root/y700-av/stock.'+ext)
digest=lambda b:hashlib.sha256(b).hexdigest()
W,H=1904,3040
PITCH=W*4
def rename(path,old,new):
    b=path.read_bytes()
    key=old.encode()+b'\0'
    assert len(new)<len(old) and b.count(key)==1,(path,old)
    path.write_bytes(b.replace(key,new.encode().ljust(len(key),b'\0')))

def specialize():
    obj=d/'DpuFlip.o'
    b=obj.read_bytes()
    sha='bab537949f41484b7413d5190d5700708d3843c8a3b7fcdf8dc86b075447cfb5'
    assert digest(b)==sha
    base=struct.unpack_from('<I',b,dict(commands(b))[0x19]+72+48)[0]
    op=lambda pc:struct.unpack_from('<I',b,base+pc)[0]
    words={}
    def replace(pc,x):
        assert pc not in words
        words[pc]=(op(pc),x)
    def specialize_constant(addresses,old,new):
        for addr in addresses.split():
            pc=int(addr,16)
            x=op(pc)
            if x & 0xffe00000 == 0x52800000: # MOVZ W
                shift,bits=5,16
            elif x & 0x7fc00000 in (0x71000000,0x51000000): # CMP, SUB
                shift,bits=10,12
            else: raise ValueError((addr,hex(x)))
            mask=(1<<bits)-1
            assert (x>>shift)&mask==old and new<=mask,addr
            replace(pc,(x & ~(mask<<shift)) | new<<shift)
    # scanoutRead, checkSurface, reflush, capture, request, cursor, programBase, revert.
    specialize_constant('1c8 100c 10c4 1630 173c 37a4 a8bc a8c0 b0bc b104 b1ec b270 b880 b8e4 bf84 f784',3392,W)
    specialize_constant('177c 7a48 b30c',3391,W-1)
    specialize_constant('1d4 1018 10dc 11e4 1638 174c 4978 9498 a8c8 a8cc b0cc b110 b278 b5c0 f764',2400,H)
    specialize_constant('17d4 7a58 b5a4',2399,H-1)
    specialize_constant('37b0',2401,H+1)
    specialize_constant('1ac 109c 111c 301c b35c b3d8 f740',13568,PITCH)
    # CTL0 drives just one pair of mixers. DMA4 covers the full source-split pair.
    # No right-pair target is ever generated and DMA5 remains inactive.
    specialize_constant('3fcc',15,3)
    specialize_constant('a8f0 a900 a904 a934 a944 a948 a958 a978 a97c',1696,W)
    # Board literals and both initial Target objects. Do not touch register offsets
    # or the panel power sequence. Level 4 skips the engineering shift/test pattern.
    for old,new,addresses in [
        (3392,W,'10a48 10a78 10b58 10b74 10b9c 10ba4 1133c 11358'),
        (2400,H,'10a4c 10a7c 10b5c 11340 1135c'),
        (13568,PITCH,'10a64 10a94 10b34 10b8c 10bac 10bb4 1132c 11348'),
        (0xfc8d4000,0xfc800000+64*PITCH,'10a90')]:
        for a in addresses.split():
            pc=int(a,16)
            assert op(pc)==old
            replace(pc,new)
    # Replace the old compiler's constant-divisor sequences by exact UDIVs.
    # Use the assembler so each sequence and destination register can be audited.
    ops={}
    def seq(pc,*asm):
        for a in asm:
            assert pc not in ops
            ops[pc]=a
            pc+=4
    for pc in [0xb1f0,0xb7bc,0xb848,0xbf88]:seq(pc,f'mov w6, #{W}','nop')
    for pc in [0xb34c,0xb3c8]:seq(pc,'lsr w11, w10, #2','udiv w11, w11, w6','nop')
    seq(0x1740,f'mov w11, #{W}','nop')
    seq(0x1750,f'mov w14, #{H}','nop')
    seq(0x1790,'udiv w1, w1, w11','nop','nop')
    seq(0x17a4,'udiv w2, w0, w11','nop','nop')
    seq(0x17f4,'udiv w2, w2, w14','nop')
    seq(0x1804,'udiv w1, w0, w14','nop')
    seq(0xb558,'udiv w16, w13, w6','nop','nop')
    seq(0xb56c,'udiv w9, w9, w6','nop','nop')
    seq(0xb5e0,f'mov w10, #{H}','nop','udiv w1, w17, w10','nop')
    seq(0xb600,'udiv w13, w8, w10','nop')
    src='\n'.join(ops.values())+'\n'
    (work/'geometry.s').write_text(src)
    av.run('llvm-mc','-triple=aarch64','-filetype=obj',work/'geometry.s','-o',work/'geometry.o')
    av.run('llvm-objcopy','-j','.text','-O','binary',work/'geometry.o',work/'geometry.bin')
    raw=(work/'geometry.bin').read_bytes()
    assert len(raw)==len(ops)*4
    for pc,(v,) in zip(ops,struct.iter_unpack('<I',raw)):replace(pc,v)
    av.patch(obj,sha,words)
    (work/'dpu-changes.txt').write_text(''.join(f'{a:x} {x:08x} -> {y:08x} {ops.get(a,"")}\n' for a,(x,y) in sorted(words.items())))
    av.patch(d/'Sm8750Dpu.o','97f9bad16ce14d6bb7907741a1692ac684bb935f3e55cdf6072f219faed32167',
             {0x7ab0:(0x5286a01c,0x5280001c|(PITCH<<5))},{0x55a0:'y700_enable_flip'})
    av.run('python3',f.parent/'dpu/board-header.py',av.REPO/'boards/erhai/board.toml',work/'ErhaiDpuBoard.h')
    av.run('clang++','-std=c++17','-Wall','-Wextra','-Werror','-O2','-DHOST_TEST','-I',work,'-I',f,here/'board.cpp','-o',work/'board_test')
    av.run(work/'board_test')
    av.cc(here/'board.cpp',d/'Y700Board.o',('-I',f))
    manifest=d/'objects.json'
    manifest.write_text(json.dumps(json.loads(manifest.read_text())+['/build/native-kexts/Sm8750Dpu/Y700Board.o']))
    gop=k/'NativeGopDisplay/NativeGopDisplay.o'
    # Keep all original flags in the first boot argument block within its 896 bytes.
    rename(gop,'native-gop-display-builtin','yg')
    rename(gop,'native-gop-display-flip-lossless','yl')
    for part in [gop,d/'Sm8750Dpu.o',obj]:
        rename(part,'sm8750-dpu-flip','yf')
    # Do not let the XN242 cold path reinitialize a different DSI panel.
    # Preserve the previous build's sleep policy and AW99706A power handling.
    rename(d/'DpuSlices.o','sm8750-dpu-sleep-scanout','ys')
    rename(d/'Sm8750Dpu.o','CSOT XN242','TB322FU')
    for part in [gop,k/'ErhaiBacklight/Backlight.o']:
        rename(part,'y700-bl','y7bl')

def display_args(s):
    s=change(s,'y700-bl=2','y7bl=2')
    s=change(s,'native-gop-display-builtin=1','yg=1 sm8750-dpu=2 yf=4 yl=1 ys=0')
    # WindowServer rotation is driven by sm8750-rotated, which stays inert unless
    # sm8750-rotate>=1 is in kern.bootargs (upstream v0.14.0 carries
    # sm8750-rotate=3; this fork's baseline entry dropped it). -test=1 makes the
    # agent read a fixed TestEdge preference instead of Sm8750Sensors.
    if 'sm8750-rotate=' not in s:
        s += ' sm8750-rotate=3 sm8750-rotate-test=1'
    return s

def build(extra=None,out=None,project_dir=None,boot_args_fn=None,extra_modules=()):
    if not __debug__: raise RuntimeError('requires assertions')
    av.stage()
    # Sm8750Gpu is compiled in the main build tree (tools/build desktop); keep the fresh
    # objects so kernel patches such as the NativeMetal tunnel handler are linked in.
    fresh_gpu=av.B/'native-kexts/Sm8750Gpu'
    if fresh_gpu.is_dir():
        shutil.copytree(fresh_gpu,work/'native-kexts/Sm8750Gpu',dirs_exist_ok=True)
    av.lamps();av.audio(False);specialize()
    if extra is not None: extra()
    if '--check' in sys.argv: return
    coll=av.REPO/'tools/build-support/collection.py'
    fn=runpy.run_path(str(coll))['main']
    g=fn.__globals__
    modules=list(g['MODULES'])
    at=modules.index('ErhaiAdsp')+1
    modules[at:at]=['ErhaiAudio','ErhaiAudioOutput','ErhaiBacklight','Sm8750Dpu',*extra_modules]
    g['MODULES']=tuple(modules)
    sys.argv=[str(coll),str(work),'--persistent-data']
    fn()
    os.environ['APFS_PREBUILT_DIR']=str(av.B/'prebuilt-host-tools')
    # Reuse the pinned guest tools (guest kernel + apfs.ko) from the main build tree:
    # pack_boot's inventory step finds them under desktop/volumes/tools/{guest-*}
    # and links them into boot-trust-inventory when it rescans the rebuilt images.
    tools=work/'desktop/volumes/tools'
    if not tools.exists():
        tools.parent.mkdir(parents=True,exist_ok=True)
        tools.symlink_to((av.B/'desktop/volumes/tools').resolve(),target_is_directory=True)
    inv_tools=work/'boot-trust-inventory/tools'
    if inv_tools.is_dir() and not inv_tools.is_symlink() and not any(inv_tools.iterdir()):
        inv_tools.rmdir()  # empty placeholder left by an interrupted inventory scan
    pack=runpy.run_path(str(av.REPO/'tools/build'))['pack_boot']
    api=pack.__globals__; args=api['boot_arguments']
    split_args=runpy.run_path(str(av.REPO/'tools/boot-build-kc.py'))['split_boot_args']
    expected_head=expected_tail=None
    def make_args(*a,**kw):
        nonlocal expected_head,expected_tail
        s=display_args(change(args(*a,**kw),'sm8750-gpu-cohtest=1','sm8750-gpu-cohtest=1 y700-bl=2'))
        if boot_args_fn:
            s=boot_args_fn(s)
        # boot-build-kc appends project-image before splitting the command line.
        expected_head,expected_tail=split_args(s if 'project-image=1' in s.split() else s+' project-image=1')
        return s
    api['boot_arguments']=make_args
    vol=av.B/'desktop/volumes'
    project=project_dir or vol
    pack(work,root/'inputs',vol/'scratch-disk.img',project/'graphics.trustcache',persistent=True,esp=True,reset_after=0,root_image=vol/'disk.img',project=project/'scratch-project.img')
    prior=av.B
    old=(prior/'BOOT.BIN').read_bytes()
    new=(work/'BOOT.BIN').read_bytes()
    print('length',len(old),len(new),struct.unpack_from('<4I',new))
    # The embedded command line lives in the boot tree, so the longer landscape args
    # change the total size slightly; only the kernel collection must stay identical.
    assert struct.unpack_from('<I',old)[0]==struct.unpack_from('<I',new)[0], 'kernel collection size changed'
    assert abs(len(new)-len(old))<=4096, f'display BOOT.BIN grew unexpectedly: {len(old)} -> {len(new)}'
    assert new[16:1040].rstrip(b'\0')==expected_head
    kc,tree=struct.unpack_from('<2I',new)
    if expected_tail:
        assert expected_tail.encode() in new[1040+kc:1040+kc+tree]
    assert len(new[16:1040].rstrip(b'\0'))<1024 and new.count(b'y7bl\0')>=2
    for tag in [b'Y700BL:',b'Y700Amp:',b'Y700 UCSI: mux',b'Y700DPU:',b'Sm8750DpuVsync',b'org.erhai.driver.Sm8750Dpu']:assert tag in new,tag
    av.run('python3',root/'analysis_y700/verify_touch.py',work/'BOOT.BIN')
    if out is None: out=here/'candidate'
    out.mkdir(exist_ok=True)
    shutil.copyfile(work/'BOOT.BIN',out/'BOOT.BIN')
if __name__=='__main__':build()
