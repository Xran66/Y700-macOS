#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Y700 v0.14.0 board overlay. Build offline, without modifying the USB/Touch release."""
import hashlib,json,os,runpy,shutil,struct,subprocess,sys
from pathlib import Path
HERE=Path(__file__).resolve().parent
ROOT=HERE.parent
REPO=ROOT/'y700-macos'
B=Path('/root/y700-build')
V=Path('/root/y700-combined')
W=Path('/root/y700-av/build')
K=W/'native-kexts'
A=REPO/'drivers/soc/audio/Sm8750Audio'
os.environ['PYTHONDONTWRITEBYTECODE']='1'
sys.path.insert(0,str(ROOT/'y700_dual'))
from overlay import branch,commands,change

def require(ok,msg):
    if not ok: raise ValueError(msg)
def run(*cmd):
    subprocess.run(cmd,check=True)
def cc(source,dest,opts=()):
    cpp=str(source).endswith('cpp')
    run('clang++' if cpp else 'clang','-target','arm64e-apple-ios26.0','-O2','-ffreestanding',
        '-mbranch-protection=pac-ret+b-key','-mno-red-zone','-ffixed-x18','-fno-jump-tables',
        *(['-std=c++17','-fno-exceptions','-fno-rtti'] if cpp else []),
        '-Wall','-Wextra','-Werror','-I',REPO/'drivers/common/include','-I',HERE,'-I',W,'-I',A,
        *opts,'-c',source,'-o',dest)

def patch(path,sha,words,calls=None,bl=False):
    b=bytearray(path.read_bytes())
    require(hashlib.sha256(b).hexdigest()==sha,str(path))
    cmds=dict(commands(b));sec=cmds[0x19]+72
    base=struct.unpack_from('<I',b,sec+48)[0]
    for pc,(old,new) in words.items():
        require(struct.unpack_from('<I',b,base+pc)[0]==old,hex(pc))
        struct.pack_into('<I',b,base+pc,new)
    if calls:
        sym=cmds[2]; dys=cmds[11];sy,n,st,sz=struct.unpack_from('<4I',b,sym+8)
        assert sy+16*n==st and len(b)==st+sz
        offset,num=struct.unpack_from('<II',b,sec+56)
        rel=list(struct.iter_unpack('<II',b[offset:offset+num*8]))
        for pc,name in calls.items():
            assert struct.unpack_from('<I',b,base+pc)[0]==0x94000000
            idx=[i for i,(addr,info) in enumerate(rel) if addr==pc and info>>24==0x2d]
            assert len(idx)==1
            rel[idx[0]]=(pc,0x2d000000|n)
            b[st:st]=struct.pack('<IBBHQ',sz,1,0,0,0)
            label=b'_'+name.encode()+b'\0'
            b.extend(label);sz+=len(label);st+=16;n+=1
        b.extend(bytes(-len(b)%8))
        struct.pack_into('<III',b,sym+12,n,st,len(b)-st)
        count=struct.unpack_from('<I',b,dys+28)[0]
        struct.pack_into('<I',b,dys+28,count+len(calls))
        for i,pair in enumerate(rel):struct.pack_into('<II',b,offset+8*i,*pair)
    if bl:
        # Use a short name in both consumers to keep the existing boot command head and ADT sizes.
        tag=b'erhai-backlight\0'
        assert b.count(tag)==1
        b=b.replace(tag,b'y700-bl'.ljust(len(tag),b'\0'))
    path.write_bytes(b)

def lamps():
    d=K/'ErhaiBacklight'
    cc(HERE/'backlight.cpp',d/'Y700BL.o')
    l=d/'objects.json'; l.write_text(json.dumps(json.loads(l.read_text())+['/build/native-kexts/ErhaiBacklight/Y700BL.o']))
    # Bypass both Erhai GPIO pairs. Keep original IOKit controls, locking, queue and publication.
    # syncNow passes readback, target, on, then resumes at recordReadback.
    patch(d/'Backlight.o','baca52979cf42f061fd0b1daadeb2b741745d8a372be25cbc6c3494f91b0c94b',{
      # A zero-nit slider request uses the first visible panel entry (99).
      # Power requests and sleep still use the independent off path.
      0x1b5c:(0xf10006df,0xf10002df),
      0x211c:(0xaa1503e0,branch(0x211c,0x2250)),0x2264:(0x9100e3e8,branch(0x2264,0x227c)),
      0x1258:(0x9100a3e0,0xf9400be0),0x125c:(0x910123e2,0x2a1503e1),
      0x1260:(0x52800001,0x2a1803e2),0x1268:(0x34003100,0x2a0003fa),
      0x126c:(0x9100a3e0,branch(0x126c,0x1904))},
      {0x225c:'y700_bl_probe',0x22d4:'y700_bl_boot',0x1264:'y700_bl_apply'},True)
    patch(K/'NativeGopDisplay/NativeGopDisplay.o','4e456b0f063d41ac1ddc78d2995a3c23508c82a9ab8ce4d67f88c6a8400ccd94',{},bl=True)
    p=d/'Backlight.o'
    p.write_bytes(p.read_bytes().replace(b'paired KTZ8868',b'Y700 AW99706A '))

def audio(probe):
    d=K/'ErhaiAudio'
    patch(d/'ErhaiAudio.o','e6436dd9a26458f27ec60fce86dd3d06c234b4042487c4373c80c239d94428c2',
          {0x2724:(0xaa0003f3,0x52800013)}) # no capture routing for this board
    if not probe: build_graph(d)
    cc(HERE/('amps_probe.cpp' if probe else 'amps.cpp'),d/'Aw88261.o')

def profiles():
    stock=Path(os.environ.get('Y700_ACF',W.parent/'stock.acf')).read_bytes()
    require(hashlib.sha256(stock).hexdigest()=='9f2a14b4148c7dc4bc54f3a38d859a4939101e0e32387a626d62237b88074bb4','TB322FU aw882xx ACF digest')
    size,count,start,version=struct.unpack_from('<4I',stock,52)
    require(version==1 and size==count*64 and start+size<=len(stock),'ACF directory')
    rows={}
    for i in range(count):
        entry=start+64*i
        ch,_,_,mode,kind,length,offset,_=struct.unpack_from('<4H4I',stock,entry+20)
        if mode or kind!=4: continue
        require(stock[entry+4:entry+12]==b'aw88461\0' and ch not in rows,'profile identity')
        n,=struct.unpack_from('<I',stock,offset+60)
        require(64+4*n==length and offset+length<=len(stock),'register payload')
        regs=list(struct.iter_unpack('<HH',stock[offset+64:offset+length]))
        require(regs.pop()==(255,0) and len(regs)==74 and all(3<=a<=0x6d for a,v in regs),'register range')
        require(dict(regs)[4]==0xf240 and dict(regs)[5]==11,'unexpected SYSCTRL')
        rows[ch]='{'+','.join(f'{{0x{a:02x},0x{v:04x}}}' for a,v in regs)+'}'
    require(set(rows)=={0,1},'stereo Music profiles')
    (W/'profile.inc').write_text('static constexpr Reg profile[2][74]={\n'+rows[0]+',\n'+rows[1]+'};\n')

def _unique_offset(blob, pattern, label):
    """Find the single occurrence of PATTERN in BLOB; return its offset."""
    hits=[]
    pos=blob.find(pattern)
    while pos>=0:
        hits.append(pos)
        pos=blob.find(pattern,pos+1)
    require(len(hits)==1, f'{label}: expected exactly 1 match, got {len(hits)}')
    return hits[0]

def build_graph(d):
    profiles()
    acdb=Path(os.environ.get('Y700_ACDB',W.parent/'stock.acdb')).read_bytes()
    # MTLU -> MTDE / MTDO -> POOL. The playback sink is 0x49ea, not
    # the two sources 0x49f2/0x469e that use SD0 on the same interface.
    # Adapted for the on-device ACDB: locate the routing records by content
    # instead of pinning a SHA-256 and hard-coded offsets of one firmware drop.
    tag=_unique_offset(acdb,struct.pack('<III',1,0x49ea,0x08001019),'MI2S playback tag')
    route=_unique_offset(acdb,struct.pack('<IIIHH',12,0,1,2,1),'MI2S SD1 routing')
    print(f'ACDB: playback tag @0x{tag:x}, SD1 routing @0x{route:x}, sha256={hashlib.sha256(acdb).hexdigest()}')
    (W/'ErhaiAudioBoard.h').write_text('#define ERHAI_AUDIO_TDM_SLOTS 2u\n#define ERHAI_AUDIO_SLOT_WIDTH 32u\n#define ERHAI_AUDIO_SAMPLE_RATE 48000u\n')
    h=(A/'Sm8750AudioReach.h').read_text().replace('0x0700100Eu','0x0700100Au').replace('0x202u','0x102u')
    require('AR_MOD_TDM_SINK 0x0700100Au' in h and 'AR_CLK_SEC_TDM_IBIT 0x102u' in h,'secondary MI2S definitions')
    (W/'Sm8750AudioReach.h').write_text(h)
    shutil.copyfile(A/'AudioSequence.h',W/'AudioSequence.h')
    seq=(A/'AudioSequence.c').read_text().replace('tdm bit clock 6.144 MHz','MI2S clock 3.072 MHz').replace('device TDM interface','secondary MI2S').replace('4 x 32-bit FL FR LS RS','2 x 32-bit FL FR')
    (W/'AudioSequence.c').write_text(seq)
    src=(A/'Sm8750AudioReach.c').read_text().replace('0x0800101Bu','0x08001019u')
    # Retain the stream buffer ABI. Let MFC downmix the duplicate L/R channels.
    i=src.index('    mfc_output(&w, AR_IID_SPK_MFC')
    src=src[:i]+'    mfc_output(&w, AR_IID_SPK_MFC, f, 1);\n'+src[src.index('    cmd_payload_end',i):]
    i=src.index('    put32(&w, t->lpaif_type)')
    src=src[:i]+'''    put32(&w, t->lpaif_type); put32(&w, t->intf_idx);
    put16(&w, 2); put16(&w, 1); // SD1, internal WS
    param_end(&w, at);
    hw_ep_mf(&w, AR_IID_SPK_TDM, f);
    frame_size_factor(&w, AR_IID_SPK_TDM);
'''+src[src.index('    cmd_payload_end',i):]
    (W/'Sm8750AudioReach.c').write_text(src)
    cc(W/'Sm8750AudioReach.c',d/'Sm8750AudioReach.o')
    # Retain the kernel's authenticated arm64e callback ABI. The host clang
    # emits plain br/blr for ArLocal even with -target arm64e. Only adjust
    # channel count, PRM clock ID (on and off) and BCLK in the native object.
    obj=d/'AudioSequence.o'
    patch(obj,'77c5ae084ffad7f74e71f669251b896b40799a9ff7b8c63d2ccf0bea4b924242',{
        0x840:(0xf2e00108,0xf2e00048),0x10a4:(0x52804044,0x52802044),
        0x10a8:(0x52900005,0x529c0005),0x10ac:(0x72a01765,0x72a005c5),
        0x10c4:(0x52804044,0x52802044)})
    asm=subprocess.check_output(['llvm-objdump','-d',obj],text=True)
    require(asm.count('#0x307a')>=4 and 'braa' in asm and 'blraa' in asm,'speaker callback ABI')
    run('clang','-std=c11','-O2','-I',W,'-I',A,HERE/'verify_mi2s.c',
        W/'AudioSequence.c',W/'Sm8750AudioReach.c',A/'Sm8750Gpr.c','-o',W/'verify_mi2s')
    run(W/'verify_mi2s')

def stage():
    W.mkdir(exist_ok=True)
    for name in ['native-kexts','persistent-kexts','boot-inputs','builder']:
        shutil.copytree(V/name,W/name,dirs_exist_ok=True)
    for name in ['driver-inputs/desktop_collection.bin','desktop/volumes/inventory.json','erhai-esp.fd']:
        (W/name).parent.mkdir(parents=True,exist_ok=True)
        if not (W/name).is_file():shutil.copyfile(V/name,W/name)

def build(probe):
    stage();lamps();audio(probe)
    coll=REPO/'tools/build-support/collection.py'
    fn=runpy.run_path(str(coll))['main']
    g=fn.__globals__
    modules=list(g['MODULES'])
    at=modules.index('ErhaiAdsp')+1
    modules[at:at]=['ErhaiAudio','ErhaiAudioOutput','ErhaiBacklight']
    g['MODULES']=tuple(modules)
    sys.argv=[str(coll),str(W),'--persistent-data']
    fn()
    os.environ['APFS_PREBUILT_DIR']=str(B/'prebuilt-host-tools')
    pack=runpy.run_path(str(REPO/'tools/build'))['pack_boot']
    api=pack.__globals__; args=api['boot_arguments']
    api['boot_arguments']=lambda *a,**kw:change(args(*a,**kw),'sm8750-gpu-cohtest=1','sm8750-gpu-cohtest=1 y700-bl=2')
    vol=B/'desktop/volumes'
    pack(W,ROOT/'inputs',vol/'scratch-disk.img',vol/'graphics.trustcache',persistent=True,esp=True,reset_after=0,root_image=vol/'disk.img',project=vol/'scratch-project.img')
    old=(V/'BOOT.BIN').read_bytes()
    new=(W/'BOOT.BIN').read_bytes()
    print('length',len(old),len(new),struct.unpack_from('<4I',new))
    assert len(old)==len(new) and new[16:1040].rstrip(b'\0')==old[16:1040].rstrip(b'\0')+b' y700-bl=2'
    assert new.count(b'y700-bl\0')>=2 and b'Y700BL:' in new and b'Y700Amp:' in new
    assert b'Y700 UCSI: mux' in new
    run('python3',ROOT/'analysis_y700/verify_touch.py',W/'BOOT.BIN')
    out=HERE/('probe' if probe else 'candidate')
    out.mkdir(exist_ok=True)
    shutil.copyfile(W/'BOOT.BIN',out/'BOOT.BIN')
if __name__=='__main__':
    build('--probe' in sys.argv)
