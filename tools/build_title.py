"""Build a declared Saturn title from original disc and BIOS inputs.

Run this entry through the shared build queue. The preparation executable is
an intermediate of compilation: it observes code installed by the originals,
then the same tree compiles those guarded native catalogs. No captured input
from another machine or earlier release is used.
"""
import argparse
from collections import defaultdict
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys

sys.dont_write_bytecode=True
sys.path.insert(0,str(Path(__file__).resolve().parent))
from title_manifest import load
from disc_program import PACKINGS
from split_functions import split
from static_code import Findings, pointers
from title_preparation import (CodeWrites, FIRST_ROUTE, MAX_WINDOWS, Program, check_code_writes, check_programs, check_replay,
                               engine_sources,
                               code_windows, collect_programs, expand_transfers, gather_programs, live_rows, live_words,
                               merge_executions, miss_entries, observed_entries, programs_complete, read_misses, routes,
                               static_spans, static_writes, title_file, uncovered_code, window_arguments, write_live_rows)

ENGINE = Path(__file__).resolve().parents[1]
spec=importlib.util.spec_from_file_location('function_inputs',ENGINE/'tools/function-inputs.py')
function_inputs=importlib.util.module_from_spec(spec)
spec.loader.exec_module(function_inputs)

PART = 4<<20 # Characters of generated code in one file. A compiler needs far more memory and time for one large file.

def run(argv, **kwargs):
    print('+', subprocess.list2cmdline([str(a) for a in argv]), flush=True)
    subprocess.run([str(a) for a in argv], check=True, **kwargs)

def run_logged(argv, log):
    """Run a preparation. Its log stays beside its products; a failure shows the end of it."""
    try:
        with log.open('w',encoding='utf-8') as stream:
            run(argv,stdout=stream,stderr=subprocess.STDOUT)
    except subprocess.CalledProcessError as error:
        tail=log.read_text(encoding='utf-8',errors='replace').splitlines()[-20:]
        raise SystemExit('\n'.join([*tail,f'The preparation stopped with status {error.returncode}; its inputs '
                                   f'are incomplete and nothing was generated. Full log: {log}'])) from error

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

def module_image(module, sources, generated):
    """The module's own bytes, cut out of a larger input if it declares an offset."""
    symbol=module['symbol']
    raw=(generated/(symbol+'-image.bin') if module['source']=='capture' else sources[module['source']]).read_bytes()
    if 'offset' in module:
        offset,size=module['offset'],module['size']
        if offset < 0 or size <= 0 or offset+size > len(raw):
            raise ValueError('Native image span is outside its original-derived input')
        raw=raw[offset:offset+size]
    return raw

def write_pairs(path, pairs):
    path.write_text(''.join(f'{source:08x} {target:08x}\n' for source,target in sorted(pairs)),encoding='ascii')

def write_found(path, words, image, base):
    """Found code as a record of its own, for the compiler to keep to."""
    bank='bios' if base==0 else 'low_wram' if base < 0x06000000 else 'high_wram'
    span=[[f'{min(words):08x}',f'{max(words)+2:08x}']] if words else []
    path.write_text(json.dumps({'schema':2,'variants_truncated':False,'targets_truncated':False,'targets':[],
        'ram_words':[[f'{pc:08x}',f'{int.from_bytes(image[pc-base:pc-base+2],"big"):04x}'] for pc in sorted(words)],
        'executed_ranges_end_exclusive':{name:span if name==bank else []
                                         for name in ('bios','low_wram','high_wram')}}),encoding='utf-8')

def runs_products(route):
    names=['execution.json','sound.ram','scu.dsp','low.ram','high.ram','end.battery']
    return names+['prepare-pads.csv'] if route['pulses'] or route['replay'] else names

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
    p.add_argument('--session',type=Path,action='append',default=[],metavar='FOLDER',
                   help='A diagnostic folder of the title\'s launcher: also prepare with its pad recording and native misses')
    p.add_argument('--misses',type=Path,action='append',default=[],metavar='FILE',
                   help='A native-misses.json that a build of this title recorded')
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
    import re
    cue_text=args.disc.read_text(encoding='utf-8-sig') if args.disc else ''
    # Identity includes all track bytes, not just the small CUE description.
    # Disc admission itself is performed by the engine's shared image reader.
    tracks=[args.disc.parent/name for name in re.findall(r'^\s*FILE\s+"([^"]+)"\s+BINARY\s*$',cue_text,re.M|re.I)]
    if not firmware and not tracks:
        raise ValueError('Select a mixed-mode Saturn CUE image')
    preparation=data['prepare']
    suffix='.exe' if os.name=='nt' else ''
    # Bump the schema when capture semantics change. The sources that run the
    # game are part of the identity, committed or not. A documentation, test or
    # tool edit is no reason to repeat a long run on identical original inputs.
    # Generated functions always use the current tool.
    common={'schema':5,'bios':digest(args.bios),'disc':digest(args.disc) if args.disc else None,
            'tracks':[digest(track) for track in tracks],
            'engine':engine_sources(ENGINE)}
    workload=routes(preparation,args.title_root,args.session)
    windows=code_windows(preparation)
    disc_programs=[program for item in windows for program in item.get('disc_programs',[])]
    if disc_programs and firmware: raise ValueError('A firmware title has no disc programs')
    # Unlike a static span, a window decides what the run records.
    common['windows']=[[item['symbol'],item['base'],item['size']] for item in windows]
    # The spans of the other modules, whose written code the run records too.
    common['modules']=[[item['symbol'],item['source'],item['base'],item.get('size')]
                       for item in preparation['function_modules'] if item['source'] not in ('window','bios')]
    for item in preparation['function_modules']:
        if live_words(item) and item['source']=='bios': raise ValueError('The firmware ROM has no live code words')
    capture_images=[]
    for item in preparation['function_modules']:
        if item['source']=='capture':
            if not re.fullmatch(r'[_a-zA-Z][_a-zA-Z0-9]*',item['symbol']):
                raise ValueError('Invalid native image symbol')
            path=generated/(item['symbol']+'-image.bin')
            spec=':'.join(hex(v) for v in (item.get('entry',item['base']),item['base'],item['size']))+':'+path.as_posix()
            capture_images.append((path,spec))
    media=['--disc',args.disc] if args.disc else []
    boot=generated/'boot'
    prepared=False
    # A route is interpreted, so the preparation is the optimized development profile.
    def preparation_binary():
        nonlocal prepared
        if prepared: return
        run(configure+['-DSATURNLLR_CPU=catalog','-DSATURNLLR_TIME=lockstep','-DSATURNLLR_AUDIO=sample',
                       '-DSATURNLLR_PREPARE=ON','-DSATURNLLR_VIDEO=software','-DSATURNLLR_BUILD_PROFILE=review',
                       '-DSATURNLLR_DEBUG_RINGS=ON','-DSATURNLLR_BIOS_ADDITIONAL_RAM=',
                       '-DSATURNLLR_SOUND_ADDITIONAL=','-DSATURNLLR_DSP_PROGRAMS=',
                       '-DSATURNLLR_SCU_DSP_PROGRAMS='])
        run([args.cmake,'--build',args.build,'--target','saturn-bios','saturn-title-inputs','M68kStepRecomp',
             '--parallel',args.jobs])
        prepared=True
    def disc_inputs(folder, products, argv):
        """Files of the original disc, extracted once."""
        origin=folder.with_name(folder.name+'.source')
        if all((folder/name).exists() for name in products) and origin.exists() and origin.read_text()==json.dumps(common['tracks']):
            return
        preparation_binary()
        if folder.exists():
            for name in folder.iterdir(): name.unlink()
            folder.rmdir()
        run([args.build/('saturn-title-inputs'+suffix),args.disc,*argv])
        origin.write_text(json.dumps(common['tracks']))
    if not firmware:
        disc_inputs(boot,['initial-program.bin','first-read.bin'],['--extract-boot',boot])
    files={}
    if disc_programs:
        names=sorted({program['file'] for program in disc_programs})
        disc_inputs(generated/'disc',names,['--extract-files',generated/'disc',*names])
        files={program['symbol']:PACKINGS[program.get('packing','none')]((generated/'disc'/program['file']).read_bytes())
               for program in disc_programs}
    static=static_spans(preparation,{} if firmware else {'ip':(boot/'initial-program.bin').stat().st_size,
                                                         'first_read':(boot/'first-read.bin').stat().st_size})
    if len(windows)+len(static) > MAX_WINDOWS: raise ValueError(f'Declare at most {MAX_WINDOWS} work-RAM modules')
    recorded,identities=[],{}
    for route in workload:
        folder=generated/'routes'/route['name']
        programs_folder,modules_folder=folder/'programs',folder/'modules'
        first=route['name']==FIRST_ROUTE
        battery=generated/'routes'/route['after']/'end.battery' if route['after'] else route['battery']
        identity={**common,'frames':route['frames'],'pad':route['pulses'],
                  'pad_replay':digest(route['replay']) if route['replay'] else None,
                  'after':identities[route['after']] if route['after'] else None,
                  'battery':digest(route['battery']) if route['battery'] else None}
        identities[route['name']]=hashlib.sha256(json.dumps(identity,sort_keys=True).encode()).hexdigest()
        receipt,captures=folder/'identity.json',folder/'captures.json'
        pad_args=['--pad-replay',route['replay']] if route['replay'] else [
            value for pulse in route['pulses'] for value in ('--pad',pulse)]
        products=runs_products(route)
        # Changing a module's declaration does not change the finite capture workload.
        # Preserve its captured original-derived RAM while regenerating functions.
        if not (receipt.exists() and json.loads(receipt.read_text())==identity and all((folder/name).exists() for name in products) and
                programs_complete(windows,programs_folder,captures,modules_folder)):
            # The receipt goes first: products of a run that fails must not pass for an earlier one's.
            receipt.unlink(missing_ok=True)
            preparation_binary()
            # The runtime's owned-output interfaces never overwrite user files.
            # Remove only the exact incomplete products of an earlier invocation.
            for path in (*(folder/name for name in products),captures,*(p for p,_ in capture_images if first)):
                path.unlink(missing_ok=True)
            for part in (programs_folder,modules_folder):
                part.mkdir(parents=True,exist_ok=True)
                for path in part.iterdir():
                    if re.search(r'_v[0-9]+[.](bin|json)$',path.name): path.unlink()
            if battery: (folder/'end.battery').write_bytes(battery.read_bytes())
            run_logged([args.build/'saturnllr'/(data['executable']+suffix),args.bios,
                        '--frames',route['frames'],*media,*pad_args,'--battery',folder/'end.battery',
                        *(['--record-pad-reads',folder/'prepare-pads.csv'] if 'prepare-pads.csv' in products else []),
                        '--execution-map',folder/'execution.json','--dump-sound-ram',folder/'sound.ram',
                        '--dump-scu-dsp',folder/'scu.dsp','--dump-low-ram',folder/'low.ram','--dump-high-ram',folder/'high.ram',
                        *[value for _,spec in capture_images if first for value in ('--capture-code-image',spec)],
                        *window_arguments(windows,programs_folder),*window_arguments(static,modules_folder)],folder/'prepare.log')
            replayed=check_replay(route['replay'],folder/'prepare-pads.csv') if route['replay'] else None
            if replayed: print('Pad replay:',route['name'],json.dumps(replayed),flush=True)
            captures.write_text(json.dumps({'replay':replayed,'programs':collect_programs(windows,programs_folder),
                                            'modules':collect_programs(static,modules_folder)},indent=2)+'\n',encoding='utf-8')
            receipt.write_text(json.dumps(identity,indent=2)+'\n')
        row=json.loads(captures.read_text(encoding='utf-8'))
        for symbol,group in row['programs'].items():
            print('Recorded programs:',route['name'],symbol,' '.join(f"{one['symbol']}={one['image'][:12]}" for one in group),flush=True)
        recorded.append((folder,row))
    missing=[spec for path,spec in capture_images if not path.exists()]
    if missing:
        # An added image declaration needs only its first-entry snapshot; keep
        # the completed trace and other inputs. The runtime stops when all
        # requested images are captured, or the declared finite frames end.
        preparation_binary()
        route=workload[0]
        run_logged([args.build/'saturnllr'/(data['executable']+suffix),args.bios,'--frames',route['frames'],*media,
                    *(['--pad-replay',route['replay']] if route['replay'] else [v for p in route['pulses'] for v in ('--pad',p)]),
                    *[value for spec in missing for value in ('--capture-code-image',spec)]],
                   generated/'prepare-images.log')
    folders=[folder for folder,_ in recorded]
    shared_evidence=merge_executions([json.loads((folder/'execution.json').read_text(encoding='utf-8')) for folder in folders])
    shared_map=generated/'execution.json'
    shared_map.write_text(json.dumps(shared_evidence),encoding='utf-8')
    # The sound program is the title's own driver, whose code every route shares. Its data differs, so take one.
    sound_image=(folders[0]/'sound.ram').read_bytes()
    catalogs=[]
    for item in preparation['sound_ranges']:
        address,size=int(item['address']),int(item['size'])
        if address < 0 or size <= 0 or address+size > len(sound_image):
            raise ValueError('Invalid sound program span in title data')
        path=generated/f'sound-{address:08x}.bin'
        path.write_bytes(sound_image[address:address+size])
        catalogs.append(f'0x{address:x}={path.as_posix()}')
    def distinct(name, images):
        paths=[]
        for number,image in enumerate(dict.fromkeys(images)):
            paths.append(generated/f'{name}-{number}.dsp')
            paths[-1].write_bytes(image)
        return ';'.join(path.as_posix() for path in paths)
    write_inputs(generated/'inputs.cmake',{
        'SATURNLLR_BIOS_ADDITIONAL_RAM':sparse_images(shared_evidence,generated),
        'SATURNLLR_SOUND_ADDITIONAL':';'.join(catalogs),
        'SATURNLLR_DSP_PROGRAMS':distinct('scsp',[(folder/'sound.ram').read_bytes()[0x20140:0x20540] for folder in folders]),
        'SATURNLLR_SCU_DSP_PROGRAMS':distinct('scu',[(folder/'scu.dsp').read_bytes() for folder in folders]),
        'SATURNLLR_M68K_STEP_RECOMP':(args.build/('M68kStepRecomp'+suffix)).as_posix()})
    # The same existing function compiler used by released Saturn apps. The
    # game declares image spans and its own loader handoffs, never a pipeline.
    run([args.cmake,'--build',args.build,'--target','sh2_function_aot','--parallel',args.jobs])
    evidence_folder=generated/'evidence'
    evidence_folder.mkdir(exist_ok=True)
    for path in evidence_folder.iterdir(): path.unlink()
    programs=gather_programs(windows,[(folder/'programs',row['programs']) for folder,row in recorded],files,evidence_folder)
    # Checked after the receipts: correcting the declaration must not repeat a long run.
    check_programs(windows,programs)
    transfers=expand_transfers(preparation,programs)
    sources={'bios':args.bios,'ip':boot/'initial-program.bin','first_read':boot/'first-read.bin',
             'low_ram':folders[0]/'low.ram','high_ram':folders[0]/'high.ram'}
    declared=[]
    for item in preparation['function_modules']:
        declared += programs[item['symbol']] if item['source']=='window' else [
            Program(item,module_image(item,sources,generated),[shared_map])]
    window_of={program.symbol:item['symbol'] for item in windows for program in programs[item['symbol']]}
    spans=[(item['base'],item['base']+item['size']) for item in windows]
    # Before anything is generated, name every written code word that no declaration covers.
    problems,rewritten,applied=[],{},set()
    for program in declared:
        module,symbol=program.module,program.symbol
        if module['source']=='bios': continue
        found=CodeWrites(symbol)
        if module['source'] in ('window','disc'):
            for evidence in program.evidence(): found.add(evidence,program.image,module['base'],False)
        else:
            for folder,row in recorded:
                for part in row['modules'].get(symbol,[]):
                    found.add(json.loads((folder/'modules'/(part['symbol']+'.json')).read_text(encoding='utf-8')),
                              program.image,module['base'],True)
        rows=live_rows(module,program.image,required=module['source']!='window')
        applied |= rows.keys()
        rewritten[symbol]=found,rows
        problems += [(symbol,item,writers) for item,writers in found.undeclared(rows)]
        for note in [*found.notes,*found.latent(rows)]: print('Code writes:',note,flush=True)
        if rows or found.values:
            print(f'Live code words: {symbol} declared={len(rows)} written={len(found.values)} '
                  f'stores={sum(row["hits"] for row in found.stores)}',flush=True)
    check_code_writes(problems)
    unused=sorted({address & ~1 for item in [*preparation['function_modules'],*disc_programs] for address,_,_ in live_words(item)}-applied)
    if unused: raise ValueError('No recorded program holds the live code words '+' '.join(f'{pc:08x}' for pc in unused))
    records=[title_file(name,args.title_root,'miss record') for name in preparation.get('misses',[])]+args.misses
    records += [folder/'native-misses.json' for folder in args.session if (folder/'native-misses.json').exists()]
    misses=[row for path in records for row in read_misses(path)]
    # Code that no route ran: what the programs themselves name.
    findings,entered,answered={},{},set()
    for program in declared:
        module,symbol,image,base=program.module,program.symbol,program.image,program.module['base']
        if module['source']=='bios': continue
        found,rows=rewritten[symbol]
        live={pc:words for pc,(_,words) in rows.items()}
        extra,used=miss_entries(misses,image,base,rows)
        answered |= used
        entered[symbol]=extra
        if not module.get('discover',False): continue
        evidence=program.evidence()
        executed,entries,labels=observed_entries(evidence,image,base,live)
        unsettled={pc for one in evidence for first,last in one.get('image',{}).get('unsettled_ranges_end_exclusive',[])
                   for pc in range(int(first,16),int(last,16),2)}
        others=[other for other in declared if other.module['source']!='bios' and other is not program and
                window_of.get(other.symbol,other.symbol)!=window_of.get(symbol)]
        outside={pc for other in others for pc in pointers(other.image,other.module['base'],base,base+len(image))}
        if module['source']=='window':
            # Whoever installed a program that is no file can have written its entry points to a table then.
            outside |= {pc for folder in folders for name in ('low.ram','high.ram')
                        for pc in pointers((folder/name).read_bytes(),0,base,base+len(image))}
        moving=(found.changed | unsettled)-rows.keys()
        result=Findings(image,base,entries | extra | set(module.get('roots',[])),moving,outside,live,labels)
        findings[symbol]=program,result
        alone=Findings(image,base,set(module.get('roots',[])),frozenset(),outside,live).whole().code
        unseen=sorted(executed-alone)
        print(f'Static code: {symbol} known={len(result.known.code)} words, found={len(result.found)} entries and '
              f'{len(result.whole().code-result.known.code)} words, refused={len(result.rejected)}; '
              f'without any route it has {len(executed)-len(unseen)} of {len(executed)} executed words'+
              (', not '+' '.join(f'{pc:08x}' for pc in unseen[:8])+(' ...' if len(unseen) > 8 else '') if unseen else ''),flush=True)
        problems += static_writes(symbol,result.stores_to_code(),image,base)
    check_code_writes(problems)
    for symbol,(program,result) in findings.items():
        for other,(target,reached) in findings.items():
            # Programs of one window replace each other, and one program's data can lie where another's code was.
            if other!=symbol and window_of.get(other,other)!=window_of.get(symbol):
                stores=result.stores_to_code(reached.whole().code-rewritten[other][1].keys())
                if stores: print(f'Code writes: {symbol} stores to what is code in {other} at '+' '.join(f'{pc:08x}' for pc in stores),flush=True)
    if misses: print(f'Native misses: {len(answered)} of {len(misses)} recorded arrivals became entries',flush=True)
    core=subprocess.check_output(['git','-C',str(ENGINE/'external/sh2-recomp-core'),'rev-parse','HEAD'],text=True).strip()
    tools=[digest(ENGINE/'tools'/name) for name in ('build_title.py','title_preparation.py','static_code.py','sh2_flow.py','function-inputs.py')]
    modules,unseen=[],[]
    def generate(symbol, module, image, maps, roots, rows, edges, follow_static, more=()):
        path=generated/(symbol+'.bin')
        path.write_bytes(image)
        output=generated/(symbol+'.c')
        command=[sys.executable,'-I',ENGINE/'tools/function-inputs.py','--base',hex(module['base']),
                 '--aot',args.build/'saturnllr/external/sh2-recomp-core'/('sh2-function-aot'+suffix),
                 '--image',path,'--output',output,'--symbol',symbol]
        for trace in maps: command += ['--map',trace]
        inputs=[path,*maps]
        if rows:
            inputs.append(generated/(symbol+'.live-words'))
            write_live_rows(rows,inputs[-1])
            command += ['--live-words',inputs[-1]]
        if edges:
            inputs.append(generated/(symbol+'.edges'))
            write_pairs(inputs[-1],edges)
            command += ['--edges',inputs[-1]]
        for root in sorted(roots): command += ['--root',hex(root)]
        if follow_static: command += ['--follow-static']
        command += more
        key={'command':[str(value) for value in command],'inputs':[digest(value) for value in inputs],'tools':tools,'core':core}
        cache=generated/(symbol+'.generation.json')
        saved=json.loads(cache.read_text()) if cache.exists() else {}
        if not output.exists() or saved.get('key')!=key or saved.get('source')!=digest(output):
            run(command)
            cache.write_text(json.dumps({'key':key,'source':digest(output)},indent=2)+'\n')
        else:
            print('Reusing native function source:',symbol,flush=True)
        modules.append(symbol+'='+'|'.join(path.as_posix() for path in split(output,symbol,PART)))
        return output
    for program in declared:
        module,symbol,image=program.module,program.symbol,program.image
        if not re.fullmatch(r'[_a-zA-Z][_a-zA-Z0-9]*',symbol):
            raise ValueError('Invalid native module symbol')
        base,size=module['base'],len(image)
        spans.append((base,base+size))
        follow_static=module.get('follow_static',True)
        if not isinstance(follow_static,bool) or (not follow_static and not str(module.get('reason','')).strip()):
            raise ValueError('Disabling static following requires a module reason')
        found,rows=rewritten.get(symbol,(None,{}))
        result=findings[symbol][1] if symbol in findings else None
        roots=set(module.get('roots',[])) | entered.get(symbol,set())
        edges=set()
        if result:
            roots |= result.returns | result.loops
            edges=result.calls | result.jumps
        # Firmware layouts may declare service spans unused by this title.
        # An unused span has no observed function entries to compile.
        bank='bios' if base==0 else 'low_wram' if base < 0x06000000 else 'high_wram'
        ran=bool(program.maps) if module['source'] in ('window','disc') else any(
            int(first,16) < base+size and base < int(last,16) for first,last in shared_evidence['executed_ranges_end_exclusive'][bank])
        if (follow_static and roots) or ran:
            more=[]
            local=[item['addresses'][:2] for item in transfers['reloads']
                   if item['module']==symbol and all(base <= pc < base+size for pc in item['addresses'][:2])]
            if local:
                handoffs=generated/(symbol+'.local-handoffs')
                write_pairs(handoffs,local)
                more += ['--local-handoffs',handoffs]
            for table in module.get('relative_jump_tables',[]):
                more += ['--relative-jump-table',f"{hex(table['address'])}:{table['count']}"]
            for table in module.get('absolute_jump_tables',[]):
                more += ['--absolute-jump-table',f"{hex(table['address'])}:{hex(table['table'])}:{table['count']}"]
            for site in module.get('indirect_targets',[]):
                more += ['--indirect-targets',hex(site['address'])+':'+','.join(hex(pc) for pc in site['targets'])]
            maps=program.maps
            if not maps:
                maps=[evidence_folder/(symbol+'-none.json')]
                write_found(maps[0],(),image,base)
            output=generate(symbol,module,image,maps,roots,rows,edges,follow_static,more)
            # Static flow can compile a word that changed while nobody had executed it.
            written=sorted(pc for first,length in function_inputs.compiled_ranges(output,symbol)
                           for pc in range(base+first,base+first+length,2) if pc in found.changed and pc not in rows) if found else []
            if written:
                text=f'{symbol}: compiled code was written before it ran at '+' '.join(f'{pc:08x}' for pc in written[:32])
                # Only what is complete before the run cannot have been loading.
                if module['source'] in ('ip','first_read'): unseen.append(text)
                else: print('Code writes:',text,flush=True)
        else:
            print('Unused native image:',symbol,flush=True)
        if result and result.found:
            entries,words,edges=result.separate()
            trace=evidence_folder/(symbol+'_found.json')
            write_found(trace,words,image,base)
            generate(symbol+'_found',module,image,[trace],entries,{pc:row for pc,row in rows.items() if pc in words},edges,False)
    if unseen: raise ValueError('Declare the live code words that changed before the route ran them. '+'; '.join(unseen))
    uncovered=uncovered_code(shared_evidence,spans)
    if uncovered:
        print('Executed code outside every native module, left to the interpreter:',
              ' '.join(f'{first:08x}-{last:08x}' for first,last in uncovered[:32]),
              f'and {len(uncovered)-32} more' if len(uncovered) > 32 else '',flush=True)
    function_values={'SATURNLLR_FUNCTION_MODULES':';'.join(modules)}
    for key in ('handoffs','restarts','reloads'):
        function_values['SATURNLLR_FUNCTION_'+key.upper()]=';'.join(
            item['module']+'='+':'.join(hex(v) for v in item['addresses'])
            for item in transfers[key])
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
