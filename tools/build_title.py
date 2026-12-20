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
    p.add_argument('--disc',type=Path)
    p.add_argument('--bios',type=Path,required=True)
    p.add_argument('--build',type=Path,required=True)
    p.add_argument('--profile',choices=['quick','release','review','lle','qa-stop-on-miss'],default='quick')
    p.add_argument('--jobs',type=int,default=min(4,os.cpu_count() or 1))
    p.add_argument('--cmake',default='cmake')
    p.add_argument('--cc',default='gcc')
    p.add_argument('--cxx',default='g++')
    p.add_argument('--shader-compiler',type=Path)
    args=p.parse_args()
    args.title_root=args.title_root.resolve()
    args.build=args.build.resolve()
    args.bios=args.bios.resolve()
    args.disc=args.disc.resolve() if args.disc else None
    if args.build.drive.lower() == 'c:':
        raise ValueError('Build output must stay off the system drive')
    data=load(args.title_root/'title.json')
    firmware=data.get('kind')=='firmware'
    if not firmware and args.disc is None:
        raise ValueError('A disc title requires --disc with its original image')
    if firmware and args.disc is not None:
        raise ValueError('A firmware title takes --bios without --disc')
    if digest(args.bios) != data['bios_sha256']:
        raise ValueError('The BIOS does not match the title declaration')
    if args.jobs < 1 or args.jobs > (os.cpu_count() or 1):
        raise ValueError('Select a positive compiler job count no greater than the logical CPU count')
    generated=args.build/'native-inputs'
    generated.mkdir(parents=True,exist_ok=True)
    configure=[args.cmake,'-S',args.title_root,'-B',args.build,'-G','Ninja',
               '-DBUILD_TESTING=OFF',f'-DCMAKE_C_COMPILER={args.cc}',f'-DCMAKE_CXX_COMPILER={args.cxx}',
               f'-DSATURNLLR_BIOS={args.bios}', '-DSATURNLLR_SH2_INTERPRETER=OFF',
               '-DSATURNLLR_DISC=direct', '-DSATURNLLR_BOOT='+('firmware' if firmware else 'direct')]
    # Identity includes all track bytes, not just the small CUE description.
    # Disc admission itself is performed by the engine's shared image reader.
    cue_text=args.disc.read_text(encoding='utf-8-sig') if args.disc else ''
    import re
    tracks=[args.disc.parent/name for name in re.findall(r'^\s*FILE\s+"([^"]+)"\s+BINARY\s*$',cue_text,re.M|re.I)]
    if not firmware and not tracks:
        raise ValueError('Select a mixed-mode Saturn CUE image')
    # Bump the schema when capture semantics change. Source identity remains
    # provenance, not a reason to recapture identical original inputs after a
    # documentation/UI edit. Generated functions always use the current tool.
    identity={'schema':2,'title':digest(args.title_root/'title.json'),'frames':data['prepare']['frames'],'bios':digest(args.bios),
              'disc':digest(args.disc) if args.disc else None,'tracks':[digest(track) for track in tracks],
              'engine':subprocess.check_output(['git','-C',str(ENGINE),'rev-parse','HEAD'],text=True).strip()}
    receipt=generated/'identity.json'
    preparation=data['prepare']
    suffix='.exe' if os.name=='nt' else ''
    def preparation_binary():
        run(configure+['-DSATURNLLR_CPU=catalog','-DSATURNLLR_TIME=lockstep','-DSATURNLLR_AUDIO=sample',
                       '-DSATURNLLR_PREPARE=ON','-DSATURNLLR_VIDEO=software','-DSATURNLLR_BUILD_PROFILE=quick',
                       '-DSATURNLLR_DEBUG_RINGS=ON','-DSATURNLLR_BIOS_ADDITIONAL_RAM=',
                       '-DSATURNLLR_SOUND_ADDITIONAL=','-DSATURNLLR_DSP_PROGRAMS=',
                       '-DSATURNLLR_SCU_DSP_PROGRAMS='])
        run([args.cmake,'--build',args.build,'--target','saturn-bios','saturn-title-inputs','M68kStepRecomp',
             '--parallel',args.jobs])
    # Controller pulses use the runner's field:duration:hex-mask syntax.
    pulses=preparation.get('pad',[])
    if not isinstance(pulses,list) or any(not isinstance(p,str) or not re.fullmatch(
            r'[0-9]+:[0-9]+:[0-9a-fA-F]+',p) for p in pulses):
        raise ValueError('Expected a list of pad pulses in field:duration:hex-mask form')
    identity['pad']=pulses
    pad_args=[value for pulse in pulses for value in ('--pad',pulse)]
    capture_images=[]
    for item in preparation['function_modules']:
        if item['source']=='capture':
            if not re.fullmatch(r'[_a-zA-Z][_a-zA-Z0-9]*',item['symbol']):
                raise ValueError('Invalid native image symbol')
            path=generated/(item['symbol']+'-image.bin')
            spec=':'.join(hex(v) for v in (item.get('entry',item['base']),item['base'],item['size']))+':'+path.as_posix()
            capture_images.append((path,spec))
    capture_args=[value for _,spec in capture_images for value in ('--capture-code-image',spec)]
    previous=json.loads(receipt.read_text()) if receipt.exists() else {}
    # Changing a module span does not change the finite capture workload.
    # Preserve its captured original-derived RAM while regenerating functions.
    capture_keys=('schema','bios','disc','tracks','frames','engine','pad')
    products=['execution.json','sound.ram','scu.dsp','low.ram','high.ram']
    if pulses:
        products.append('prepare-pads.csv')
    if not firmware:
        products += ['boot/initial-program.bin','boot/first-read.bin']
    media=['--disc',args.disc] if args.disc else []
    cache_hit=all(previous.get(k)==identity[k] for k in capture_keys) and all(
        (generated/name).exists() for name in products)
    if not cache_hit:
        preparation_binary()
        boot=generated/'boot'
        if not firmware and not boot.exists():
            run([args.build/('saturn-title-inputs'+suffix),args.disc,'--extract-boot',boot])
        trace=generated/'execution.json'
        sound=generated/'sound.ram'
        scu=generated/'scu.dsp'
        low=generated/'low.ram'
        high=generated/'high.ram'
        # The runtime's owned-output interfaces never overwrite user files.
        # Remove only the exact incomplete products of an earlier invocation.
        for path in (trace,sound,scu,low,high,*(p for p,_ in capture_images)):
            path.unlink(missing_ok=True)
        log=generated/'prepare.log'
        pad_record=generated/'prepare-pads.csv'
        pad_record.unlink(missing_ok=True)
        with log.open('w',encoding='utf-8') as stream:
            run([args.build/'saturnllr'/(data['executable']+suffix),args.bios,
                 '--frames',preparation['frames'],*media,*pad_args,
                 *(['--record-pad-reads',pad_record] if pulses else []),
                 '--execution-map',trace,'--dump-sound-ram',sound,'--dump-scu-dsp',scu,
                 '--dump-low-ram',low,'--dump-high-ram',high,*capture_args],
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
    missing=[spec for path,spec in capture_images if not path.exists()]
    if missing:
        # An added image declaration needs only its first-entry snapshot; keep
        # the completed trace and other inputs. The runtime stops when all
        # requested images are captured, or the declared finite frames end.
        preparation_binary()
        with (generated/'prepare-images.log').open('w',encoding='utf-8') as stream:
            run([args.build/'saturnllr'/(data['executable']+suffix),args.bios,
                 '--frames',preparation['frames'],*media,*pad_args,
                 *[value for spec in missing for value in ('--capture-code-image',spec)]],
                stdout=stream,stderr=subprocess.STDOUT)
    suffix='.exe' if os.name=='nt' else ''
    # The same existing function compiler used by released Saturn apps. The
    # game declares image spans and its own loader handoffs, never a pipeline.
    run([args.cmake,'--build',args.build,'--target','sh2_function_aot','--parallel',args.jobs])
    modules=[]
    evidence=json.loads((generated/'execution.json').read_text())
    sources={'bios':args.bios,'ip':generated/'boot/initial-program.bin','first_read':generated/'boot/first-read.bin',
             'low_ram':generated/'low.ram','high_ram':generated/'high.ram'}
    for module in data['prepare']['function_modules']:
        symbol=module['symbol']
        import re
        if not re.fullmatch(r'[_a-zA-Z][_a-zA-Z0-9]*',symbol):
            raise ValueError('Invalid native module symbol')
        image=generated/(symbol+'-image.bin') if module['source']=='capture' else sources[module['source']]
        if 'offset' in module:
            raw=image.read_bytes()
            offset,size=module['offset'],module['size']
            if offset < 0 or size <= 0 or offset+size > len(raw):
                raise ValueError('Native image span is outside its original-derived input')
            image=generated/(symbol+'.bin')
            image.write_bytes(raw[offset:offset+size])
        base=module['base']
        size=image.stat().st_size
        follow_static=module.get('follow_static',True)
        if not isinstance(follow_static,bool) or (not follow_static and not str(module.get('reason','')).strip()):
            raise ValueError('Disabling static following requires a module reason')
        # Firmware layouts may declare service spans unused by this title.
        # An unused span has no observed function entries to compile.
        bank='bios' if base==0 else 'low_wram' if base < 0x06000000 else 'high_wram'
        if not (follow_static and module.get('roots')) and not any(int(first,16) < base+size and base < int(last,16)
                   for first,last in evidence['executed_ranges_end_exclusive'][bank]):
            print('Unused native image:',symbol,flush=True)
            continue
        output=generated/(symbol+'.c')
        command=[sys.executable,'-I',ENGINE/'tools/function-inputs.py','--map',generated/'execution.json',
                 '--base',hex(module['base']),'--aot',args.build/'saturnllr/external/sh2-recomp-core'/('sh2-function-aot'+suffix),
                 '--image',image,'--output',output,'--symbol',symbol]
        for root in module.get('roots',[]): command += ['--root',hex(root)]
        if follow_static: command += ['--follow-static']
        local=[item['addresses'][:2] for item in data['prepare'].get('reloads',[])
               if item['module']==symbol and all(base <= pc < base+size for pc in item['addresses'][:2])]
        if local:
            handoffs=generated/(symbol+'.local-handoffs')
            handoffs.write_text(''.join(f'{source:08x} {target:08x}\n' for source,target in local),encoding='ascii')
            command += ['--local-handoffs',handoffs]
        for table in module.get('relative_jump_tables',[]):
            command += ['--relative-jump-table',f"{hex(table['address'])}:{table['count']}"]
        for table in module.get('absolute_jump_tables',[]):
            command += ['--absolute-jump-table',f"{hex(table['address'])}:{hex(table['table'])}:{table['count']}"]
        for site in module.get('indirect_targets',[]):
            command += ['--indirect-targets',hex(site['address'])+':'+','.join(hex(pc) for pc in site['targets'])]
        key={'module':module,'reloads':[item for item in data['prepare'].get('reloads',[]) if item['module']==symbol],
             'driver':digest(ENGINE/'tools/build_title.py'),'image':digest(image),'map':digest(generated/'execution.json'),
             'generator':digest(ENGINE/'tools/function-inputs.py'),
             'core':subprocess.check_output(['git','-C',str(ENGINE/'external/sh2-recomp-core'),
                                            'rev-parse','HEAD'],text=True).strip()}
        cache=generated/(symbol+'.generation.json')
        saved=json.loads(cache.read_text()) if cache.exists() else {}
        if not output.exists() or saved.get('key')!=key or saved.get('source')!=digest(output):
            run(command)
            cache.write_text(json.dumps({'key':key,'source':digest(output)},indent=2)+'\n')
        else:
            print('Reusing native function source:',symbol,flush=True)
        modules.append(symbol+'='+output.as_posix())
    function_values={'SATURNLLR_FUNCTION_MODULES':';'.join(modules)}
    for key in ('handoffs','restarts','reloads'):
        function_values['SATURNLLR_FUNCTION_'+key.upper()]=';'.join(
            item['module']+'='+':'.join(hex(v) for v in item['addresses'])
            for item in data['prepare'].get(key,[]))
    write_inputs(generated/'functions.cmake',function_values)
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
    native=['-DSATURNLLR_CPU=catalog','-DSATURNLLR_TIME=lockstep','-DSATURNLLR_AUDIO=sample'] if args.profile=='lle' else [
        '-DSATURNLLR_CPU=function','-DSATURNLLR_TIME=events','-DSATURNLLR_AUDIO=block']
    run(configure+video+native+['-C',generated/'inputs.cmake','-C',generated/'functions.cmake','-DSATURNLLR_PREPARE=OFF',
                   '-DSATURNLLR_BUILD_PROFILE='+args.profile,
                   '-DSATURNLLR_DEBUG_RINGS='+('OFF' if args.profile=='release' else 'ON')])
    run([args.cmake,'--build',args.build,'--target','saturn-title','--parallel',args.jobs])

if __name__=='__main__':
    main()
