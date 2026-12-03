"""Build a declared Saturn title from original disc and BIOS inputs.

Run this entry through the shared build queue. The preparation executable is
an intermediate of compilation: it observes code installed by the originals,
then the same tree compiles those guarded native catalogs. No captured input
from another machine or earlier release is used.
"""
import argparse
from collections import defaultdict
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys

sys.dont_write_bytecode=True
sys.path.insert(0,str(Path(__file__).resolve().parent))
from title_manifest import load

ENGINE = Path(__file__).resolve().parents[1]

def run(argv, **kwargs):
    print('+', subprocess.list2cmdline([str(a) for a in argv]), flush=True)
    subprocess.run([str(a) for a in argv], check=True, **kwargs)

def digest(path):
    h=hashlib.sha256()
    with Path(path).open('rb') as stream:
        for block in iter(lambda: stream.read(1024*1024), b''):
            h.update(block)
    return h.hexdigest()

def cmake_value(value):
    value=str(value).replace('\\','/')
    if ']==]' in value or '\n' in value or '\r' in value:
        raise ValueError('Invalid CMake input')
    return '[==['+value+']==]'

def write_inputs(path, values):
    text=''.join('set('+key+' '+cmake_value(value)+' CACHE STRING "Engine generated input" FORCE)\n'
                 for key,value in values.items())
    if not path.exists() or path.read_text(encoding='utf-8') != text:
        path.write_text(text, encoding='utf-8')

def sparse_images(evidence, generated):
    if evidence.get('schema') != 2 or evidence.get('variants_truncated'):
        raise ValueError('Incomplete code preparation; native catalogs cannot be produced')
    words=defaultdict(set)
    for pc,word in evidence['ram_words']:
        words[int(pc,16)].add(int(word,16))
    result=[]
    for base in (0x00200000,0x06000000):
        bank={pc:sorted(variants) for pc,variants in words.items() if base <= pc < base+0x100000}
        for variant in range(max((len(v) for v in bank.values()), default=0)):
            # FFFF is not an SH-2 instruction; unobserved bytes emit no code.
            image=bytearray(b'\xff'*0x100000)
            for pc,variants in bank.items():
                if variant < len(variants):
                    image[pc-base:pc-base+2]=variants[variant].to_bytes(2,'big')
            path=generated/f'ram-{base:08x}-{variant}.bin'
            path.write_bytes(image)
            result.append(f'0x{base:08x}={path.as_posix()}')
    return ';'.join(result)

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--title-root',type=Path,required=True)
    p.add_argument('--disc',type=Path,required=True)
    p.add_argument('--bios',type=Path,required=True)
    p.add_argument('--build',type=Path,required=True)
    p.add_argument('--profile',choices=['quick','release','lle','qa-stop-on-miss'],default='quick')
    p.add_argument('--jobs',type=int,default=1)
    p.add_argument('--cmake',default='cmake')
    p.add_argument('--cc',default='gcc')
    p.add_argument('--cxx',default='g++')
    p.add_argument('--shader-compiler',type=Path)
    args=p.parse_args()
    args.title_root=args.title_root.resolve()
    args.build=args.build.resolve()
    args.bios=args.bios.resolve()
    args.disc=args.disc.resolve()
    if args.build.drive.lower() == 'c:':
        raise ValueError('Build output must stay off the system drive')
    data=load(args.title_root/'title.json')
    if digest(args.bios) != data['bios_sha256']:
        raise ValueError('The BIOS does not match the title declaration')
    if args.jobs < 1 or args.jobs > 3:
        raise ValueError('Select one to three bounded compiler jobs')
    generated=args.build/'native-inputs'
    generated.mkdir(parents=True,exist_ok=True)
    configure=[args.cmake,'-S',args.title_root,'-B',args.build,'-G','Ninja',
               '-DBUILD_TESTING=OFF',f'-DCMAKE_C_COMPILER={args.cc}',f'-DCMAKE_CXX_COMPILER={args.cxx}',
               f'-DSATURNLLR_BIOS={args.bios}', '-DSATURNLLR_CPU=catalog', '-DSATURNLLR_TIME=lockstep',
               '-DSATURNLLR_SH2_INTERPRETER=OFF']
    # Identity includes all track bytes, not just the small CUE description.
    # Disc admission itself is performed by the engine's shared image reader.
    cue_text=args.disc.read_text(encoding='utf-8-sig')
    import re
    tracks=[args.disc.parent/name for name in re.findall(r'^\s*FILE\s+"([^"]+)"\s+BINARY\s*$',cue_text,re.M|re.I)]
    if not tracks:
        raise ValueError('Select a mixed-mode Saturn CUE image')
    identity={'schema':1,'title':digest(args.title_root/'title.json'),'bios':digest(args.bios),
              'disc':digest(args.disc),'tracks':[digest(track) for track in tracks],
              'engine':subprocess.check_output(['git','-C',str(ENGINE),'rev-parse','HEAD'],text=True).strip()}
    receipt=generated/'identity.json'
    cache_hit=receipt.exists() and json.loads(receipt.read_text()) == identity and (generated/'inputs.cmake').exists()
    if not cache_hit:
        run(configure+['-DSATURNLLR_PREPARE=ON','-DSATURNLLR_VIDEO=software','-DSATURNLLR_BUILD_PROFILE=quick',
                       '-DSATURNLLR_DEBUG_RINGS=ON','-DSATURNLLR_BIOS_ADDITIONAL_RAM=',
                       '-DSATURNLLR_SOUND_ADDITIONAL=','-DSATURNLLR_DSP_PROGRAMS=',
                       '-DSATURNLLR_SCU_DSP_PROGRAMS='])
        run([args.cmake,'--build',args.build,'--target','saturn-bios','saturn-title-inputs','M68kStepRecomp',
             '--parallel',args.jobs])
        suffix='.exe' if os.name=='nt' else ''
        run([args.build/('saturn-title-inputs'+suffix),args.disc])
        preparation=data['prepare']
        trace=generated/'execution.json'
        sound=generated/'sound.ram'
        scu=generated/'scu.dsp'
        # The runtime's owned-output interfaces never overwrite user files.
        # Remove only the exact incomplete products of an earlier invocation.
        for path in (trace,sound,scu):
            path.unlink(missing_ok=True)
        log=generated/'prepare.log'
        with log.open('w',encoding='utf-8') as stream:
            run([args.build/'saturnllr'/(data['executable']+suffix),args.bios,
                 '--frames',preparation['frames'],'--disc',args.disc,
                 '--execution-map',trace,'--dump-sound-ram',sound,'--dump-scu-dsp',scu],
                stdout=stream,stderr=subprocess.STDOUT)
        values={'SATURNLLR_BIOS_ADDITIONAL_RAM':sparse_images(json.loads(trace.read_text()),generated)}
        sound_image=sound.read_bytes()
        catalogs=[]
        for item in preparation['sound_ranges']:
            address,size=int(item['address']),int(item['size'])
            if address < 0 or size <= 0 or address+size > len(sound_image):
                raise ValueError('Invalid sound program span in title data')
            path=generated/f'sound-{address:08x}.bin'
            path.write_bytes(sound_image[address:address+size])
            catalogs.append(f'0x{address:x}={path.as_posix()}')
        dsp=generated/'scsp.dsp'
        dsp.write_bytes(sound_image[0x20140:0x20540])
        values.update(SATURNLLR_SOUND_ADDITIONAL=';'.join(catalogs),
                      SATURNLLR_DSP_PROGRAMS=dsp.as_posix(),SATURNLLR_SCU_DSP_PROGRAMS=scu.as_posix(),
                      SATURNLLR_M68K_STEP_RECOMP=(args.build/('M68kStepRecomp'+suffix)).as_posix())
        write_inputs(generated/'inputs.cmake',values)
        receipt.write_text(json.dumps(identity,indent=2)+'\n')
    video=[]
    if args.profile=='lle':
        video=['-DSATURNLLR_VIDEO=software']
    else:
        video=['-DSATURNLLR_VIDEO=gpu']
        shader=args.shader_compiler
        if os.name=='nt' and shader is None:
            sdk=Path(os.environ.get('ProgramFiles(x86)','C:/Program Files (x86)'))/'Windows Kits/10/bin'
            installed=sorted(sdk.glob('*/x64/dxc.exe'),reverse=True)
            if not installed: raise ValueError('Install the Windows SDK shader compiler to build the GPU presentation')
            shader=installed[0]
        if shader: video.append('-DSATURNLLR_GPU_DXC_DXIL='+str(shader))
    run(configure+video+['-C',generated/'inputs.cmake','-DSATURNLLR_PREPARE=OFF',
                   '-DSATURNLLR_BUILD_PROFILE='+args.profile,
                   '-DSATURNLLR_DEBUG_RINGS='+('OFF' if args.profile=='release' else 'ON')])
    run([args.cmake,'--build',args.build,'--target','saturn-title','--parallel',args.jobs])

if __name__=='__main__':
    main()
