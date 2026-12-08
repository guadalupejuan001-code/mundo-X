#!/usr/bin/env python3
"""Build and execute the real ARM64 emitter, with scalar x86 state comparison.

Linux ARM64: use --cxx g++ --runner native.
x86 host: use --ndk <Android NDK> --qemu <qemu-aarch64> (static Bionic test).
No runner is silently replaced by a host-only decoder check. Timings under QEMU
are labeled emulated and do not estimate a Galaxy device's performance.
"""
import argparse, hashlib, json, os, pathlib, platform, shutil, subprocess, time
HERE = pathlib.Path(__file__).resolve().parent
DEFAULT_SOURCE = HERE.parents[2]
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--source',type=pathlib.Path,default=DEFAULT_SOURCE)
p.add_argument('--output',type=pathlib.Path,required=True)
p.add_argument('--ndk',type=pathlib.Path,default=os.environ.get('ANDROID_NDK_ROOT'))
p.add_argument('--cxx',default=os.environ.get('CXX'))
p.add_argument('--qemu',default=os.environ.get('QEMU_AARCH64'))
p.add_argument('--runner',choices=['native','qemu'],default='native' if platform.machine() in ['aarch64','arm64'] else 'qemu')
p.add_argument('--baseline',action='store_true',help='Use original source; compare the identical chain benchmark.')
p.add_argument('--bench-only',action='store_true')
p.add_argument('--skip-legacy',action='store_true')
a = p.parse_args();a.source=a.source.resolve();a.output=a.output.resolve();a.output.mkdir(parents=True,exist_ok=True)
if a.ndk:
    a.ndk=pathlib.Path(a.ndk).resolve()
    cxx=str(a.ndk/'toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android26-clang++')
else:
    cxx=a.cxx or 'g++'
qemu=a.qemu or shutil.which('qemu-aarch64')
if a.runner=='qemu' and not qemu:
    p.error('A real qemu-aarch64 executable is required; no native ARM64 results can be reported without it.')
common=['-std=c++17','-O2','-frounding-math','-pthread','-DMUNDO_X_PC_STATE_RAM=1',
 '-DMUNDO_X_PC_ETHER_NEXT=1','-DMUNDO_X_RAM_BUS_BITS=256','-DMUNDO_X_EXPERIMENTAL_RAM_READ_SPANS=1',
 '-I'+str(a.source/'pc-android/native'),'-I'+str(a.source/'native/include')]
extra=[]
records=[]
def command(name,argv):
    before=time.monotonic()
    log=a.output/(name+'.log')
    with log.open('w') as f:
        f.write('COMMAND '+json.dumps(argv)+'\n');f.flush()
        r=subprocess.run(argv,stdout=f,stderr=subprocess.STDOUT,cwd=a.output)
    records.append({'name':name,'command':argv,'exit_code':r.returncode,'elapsed_seconds':time.monotonic()-before,'log':str(log)})
    (a.output/'commands.json').write_text(json.dumps(records,indent=2))
    if r.returncode:
        print(log.read_text()[-7000:],flush=True)
        raise SystemExit(r.returncode)
    print(name+' PASS',flush=True)
    return log
if a.ndk:
    common+=['-static']
    tls=str(a.output/'bionic_static_tls.o')
    command('compile-tls',[cxx,'-std=c++17','-fno-emulated-tls','-c',str(HERE/'support/bionic_static_tls.cpp'),'-o',tls])
    extra.append(tls)
modules=[]
for module in ['ether_transform','ether_neon']:
    obj=a.output/(module+'.o')
    command('compile-'+module,[cxx,*common,'-c',str(a.source/'native/src'/(module+'.cpp')),'-o',str(obj)])
    modules.append(str(obj))
version=subprocess.check_output([cxx,'--version'],text=True).splitlines()[0]
runner_version=subprocess.check_output([qemu,'--version'],text=True).splitlines()[0] if a.runner=='qemu' else platform.platform()
manifest={'schema':'ether-jit-validation-v1','host_arch':platform.machine(),'execution':'QEMU AArch64 emulation' if a.runner=='qemu' else 'native ARM64 hardware',
 'compiler':version,'runner':runner_version,'source':str(a.source),'baseline':a.baseline,
 'warning':'QEMU timings are not physical Android performance measurements.' if a.runner=='qemu' else '', 'tests':[]}
manifest['source_sha256']={}
for relative in ['pc-android/native/x86_cpu.hpp','pc-android/native/x86_ether_arm64.hpp',
 'pc-android/native/x86_ether_arm64.inc','pc-android/native/x86_ether_lazy_flags.hpp',
 'pc-android/native/pc_machine.hpp','pc-android/native/memory_fabric.hpp','pc-android/native/ether_state_ram.hpp']:
    f=a.source/relative
    if f.exists():manifest['source_sha256'][relative]=hashlib.sha256(f.read_bytes()).hexdigest()
manifest['test_source_sha256']=hashlib.sha256((HERE/'x86_ether_jit_safety_test.cpp').read_bytes()).hexdigest()
try:
    manifest['source_head']=subprocess.check_output(['git','-C',str(a.source),'rev-parse','HEAD'],text=True).strip()
    status=subprocess.check_output(['git','-C',str(a.source),'status','--porcelain'],text=True)
    manifest['source_dirty']=bool(status.strip())
    manifest['source_status_at_compile']=status.splitlines()
except subprocess.CalledProcessError:pass
selected=[]
if not a.skip_legacy and not a.bench_only and not a.baseline:
    selected.append(('legacy',a.source/'pc-android/native/tests/x86_ether_arm64_test.cpp',[]))
selected.append(('safety',HERE/'x86_ether_jit_safety_test.cpp',['--bench-only'] if a.baseline or a.bench_only else []))
if not a.bench_only:
    selected.append(('cache',HERE/'x86_ether_cache_bench.cpp',['4096','12']))
    if not a.baseline:
        selected.append(('cache-abi',HERE/'x86_ether_cache_abi_test.cpp',[]))
for name,source,args in selected:
    binary=a.output/('ether-'+name+'-arm64')
    flags=['-DETHER_JIT_BASELINE=1'] if a.baseline else []
    command('compile-'+name,[cxx,*common,*flags,str(source),*modules,*extra,'-lz','-o',str(binary)])
    argv=([qemu] if a.runner=='qemu' else [])+[str(binary),*args]
    log=command('run-'+name,argv)
    results=[]
    for line in log.read_text().splitlines():
        if line.startswith('JIT_BENCH ') or line.startswith('JIT_SAFETY_PASS '):
            results.append({'label':line.split(' ',1)[0],**json.loads(line.split(' ',1)[1])})
        elif line.startswith('{'):
            results.append({'label':'CACHE_ABI' if name=='cache-abi' else 'CACHE_BENCH',**json.loads(line)})
    if name=='cache':
        control_log=command('run-cache-control',([qemu] if a.runner=='qemu' else [])+[str(binary),'512','12'])
        for line in control_log.read_text().splitlines():
            if line.startswith('{'):results.append({'label':'CACHE_CONTROL',**json.loads(line)})
        expanded_log=command('run-cache-expanded',([qemu] if a.runner=='qemu' else [])+[str(binary),'16384','12'])
        for line in expanded_log.read_text().splitlines():
            if line.startswith('{'):results.append({'label':'CACHE_EXPANDED',**json.loads(line)})
    manifest['tests'].append({'name':name,'binary_sha256':hashlib.sha256(binary.read_bytes()).hexdigest(),'results':results})
manifest['source_unchanged_after_execution']=all(
    hashlib.sha256((a.source/path).read_bytes()).hexdigest()==sha
    for path,sha in manifest['source_sha256'].items())
manifest['test_source_unchanged_after_execution']=(hashlib.sha256((HERE/'x86_ether_jit_safety_test.cpp').read_bytes()).hexdigest()==manifest['test_source_sha256'])
(a.output/'result.json').write_text(json.dumps(manifest,indent=2))
if not manifest['source_unchanged_after_execution'] or not manifest['test_source_unchanged_after_execution']:
    raise SystemExit('Sources changed during validation: result does not certify the current bytes.')
print(json.dumps(manifest,indent=2))
