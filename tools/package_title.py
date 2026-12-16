"""Build and package one declared Windows Saturn title from default history."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys

sys.dont_write_bytecode=True
ENGINE=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ENGINE/'tools'))
sys.path.insert(0,str(ENGINE/'tools/release'))
sys.path.insert(0,str(ENGINE/'external/release-tools/tools/release'))
from title_manifest import load
from stage_windows import stage_windows, digest, SCHEMA
from source_identity import assert_clean, default_lineage, verify_submodules, git

def sources(title):
    result={}
    for key,path in [('game',title),('engine',title/'saturnllr'),('ui',title/'recomp-ui')]:
        subprocess.run(['git','-C',str(path),'fetch','origin'],check=True)
        sha=git(path,'rev-parse','HEAD')
        assert_clean(path,sha)
        result[key]=default_lineage(path,sha,title=key=='game')
    for key,relative in [('engine','saturnllr'),('ui','recomp-ui')]:
        if git(title,'rev-parse','HEAD:'+relative)!=result[key]['commit']:
            raise ValueError('Commit the merged default-branch pins before packaging')
    result['dependencies']=verify_submodules(title,result['game']['commit'],set())
    return result

def main():
    p=argparse.ArgumentParser(description=__doc__)
    for name in ('title-root','bios','build','stage','archive','runtime-dir'):
        p.add_argument('--'+name,type=Path,required=True)
    p.add_argument('--disc',type=Path)
    p.add_argument('--cmake',default='cmake')
    p.add_argument('--cc',default='gcc')
    p.add_argument('--cxx',default='g++')
    p.add_argument('--jobs',type=int,default=1)
    p.add_argument('--stage-only',action='store_true',
                   help='Package an existing qualified build, retaining all source and profile checks')
    args=p.parse_args()
    title=args.title_root.resolve()
    data=load(title/'title.json')
    source=sources(title)
    # A default-history packaging provider can repair staging independently of
    # the accepted runtime pin. Its identity is separate from the compiled code.
    provider=git(ENGINE,'rev-parse','HEAD')
    assert_clean(ENGINE,provider)
    source['packager']=default_lineage(ENGINE,provider,title=False)
    if not args.stage_only:
        media=['--disc',str(args.disc)] if args.disc else []
        subprocess.run([sys.executable,'-I',str(ENGINE/'tools/build_title.py'),
                        '--title-root',str(title),*media,'--bios',str(args.bios),
                        '--build',str(args.build),'--profile','release','--jobs',str(args.jobs),
                        '--cmake',args.cmake,'--cc',args.cc,'--cxx',args.cxx],check=True)
    build=args.build.resolve()
    info=json.loads((build/'saturn-title-build.json').read_text())
    for key,configured in [('game','source'),('engine','engine'),('ui','ui')]:
        if info[configured+'_commit']!=source[key]['commit']:
            raise ValueError('Configured source identity differs from the clean default source')
    runtime=build/'saturnllr'
    payload={data['executable']+'.exe':{'root':'build','path':data['executable']+'.exe'},
             'SDL3.dll':{'root':'build','path':'SDL3.dll'}}
    for path in sorted((runtime/'assets').rglob('*')):
        if path.is_file():
            relative=path.relative_to(runtime).as_posix()
            payload[relative]={'root':'build','path':relative}
    notice=build/'runtime-notice.txt'
    notice.write_text('Runtime redistributables: SDL3 (zlib), GCC runtime libraries '
                      '(GPL with GCC Runtime Library Exception), and winpthreads (MIT/BSD). '
                      'Full installed notices accompany this package.\n',encoding='utf-8')
    payload['licenses/runtime.txt']={'root':'runtime-notice','path':'runtime.txt'}
    licenses=[('engine','THIRD_PARTY_NOTICES.md','saturnllr-notices.md'),
              ('ui','LICENSE','recomp-ui.txt'),('ui','src/third_party/imgui/LICENSE.txt','imgui.txt'),
              ('ui','assets/common/fonts/NOTICE.md','fonts.md'),('ui','assets/common/img/NOTICE.md','images.md')]
    for relative,label in [('external/sh2-recomp-core','sh2-recomp-core'),
                           ('external/m68k-recomp-core','m68k-recomp-core'),
                           ('external/musashi','musashi'),
                           ('external/shared-cores/recomp-mod-core','recomp-mod-core'),
                           ('external/shared-cores/recomp-image-core','recomp-image-core'),
                           ('external/shared-cores/recomp-input-core','recomp-input-core'),
                           ('external/shared-cores/recomp-presentation-core','recomp-presentation-core'),
                           ('external/shared-cores/recomp-audio-core','recomp-audio-core'),
                           ('external/shared-cores/recomp-persistence-core','recomp-persistence-core'),
                           ('external/shared-cores/recomp-diagnostics-core','recomp-diagnostics-core')]:
        root=ENGINE/relative
        candidates=[root/'LICENSE',root/'LICENSE.txt',root/'readme.txt']
        found=next((path for path in candidates if path.is_file()),None)
        if found is None: raise ValueError('Missing dependency licence: '+label)
        licenses.append(('engine',found.relative_to(ENGINE).as_posix(),label+'.txt'))
    for key,path,destination in licenses:
        payload['licenses/'+destination]={'root':key,'path':path}
    # Runtime notices come from their actual installed prefix, not an old ZIP.
    prefix=args.runtime_dir.resolve().parent
    installed=[]
    for package in ('SDL3','gcc-libs','libwinpthread','winpthreads','libiconv','zlib'):
        folder=prefix/'share/licenses'/package
        if folder.is_dir():
            for path in sorted(folder.iterdir()):
                if path.is_file(): installed.append((package,path))
    if not any(package=='SDL3' for package,_ in installed) or not any(package=='gcc-libs' for package,_ in installed):
        raise ValueError('Installed SDL3 and compiler runtime notices are required')
    for package,path in installed:
        # stage_windows accepts explicit, safe roots only. Notice sources are
        # staged under the private build before entering its existing recipe.
        copy=runtime/'runtime-licenses'/package/path.name
        copy.parent.mkdir(parents=True,exist_ok=True)
        import shutil
        shutil.copyfile(path,copy)
        payload['licenses/runtime/'+package+'/'+path.name]={'root':'build','path':copy.relative_to(runtime).as_posix()}
    roots={'engine':ENGINE,'game':title,'ui':title/'recomp-ui','build':runtime,'runtime-notice':notice}
    files={name:digest(roots[item['root']] if item['root']=='runtime-notice'
                       else roots[item['root']]/item['path']) for name,item in payload.items()}
    recipe={'schema':SCHEMA,'title':data['name'],'archive_name':args.archive.name,
            'executable':data['executable']+'.exe','runtime_engine':source['engine']['commit'],
            'runtime_ui':source['ui']['commit'],'files':payload}
    provenance={'schema':SCHEMA,'platform':'windows','architecture':'x64','compiler_abi':'mingw-w64',
                'cpu_execution_profile':'native-with-counted-fallbacks',
                'runtime_profile':'release','discover_runtime':True,
                'source_revisions':{key:source[key]['commit'] for key in ('game','engine','ui')},'files':files}
    binary=(runtime/(data['executable']+'.exe')).read_bytes()
    for text in (binary.decode('latin-1'),binary.decode('utf-16le',errors='ignore')):
        if re.search(r'(?:C:[\\/]Users[\\/]|[FG]:[\\/][A-Za-z0-9_. -]{2,}[\\/])',text):
            raise ValueError('A build-machine path remains in the compiled program')
    (build/'release-source-identity.json').write_text(json.dumps(source,indent=2)+'\n')
    (build/'release-provenance.json').write_text(json.dumps(provenance,indent=2)+'\n')
    manifest=stage_windows(recipe,provenance,roots,args.runtime_dir.resolve(),args.stage.resolve(),args.archive.resolve())
    print('Verified optimized release:',args.archive,'files:',len(manifest['files']))

if __name__=='__main__': main()
