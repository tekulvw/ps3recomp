"""Serial synthetic checks. --bench adds paired measurements on macOS."""
import ctypes as c
import os, statistics, subprocess, sys, tempfile, time
from pathlib import Path
if os.name=='nt':
    print('SKIP POSIX only')
    sys.exit(0)
import ppu_lifter

root = Path(__file__).resolve().parents[1]
env = {k:v for k,v in os.environ.items() if not k.startswith(('SPU_','PPU_','PS3RECOMP_','PS3_'))}
env.update(PS3RECOMP_COH_VERSIONS='1',PS3RECOMP_PPU_STORE_FASTPATH='1')
mac = sys.platform=='darwin'
timing = '--bench' in sys.argv
if timing: assert os.getpriority(os.PRIO_PROCESS,0)>=15
# Aggregate Mach ticks, in busy cores, including our own during a run.
def ticks():
    lib=c.CDLL(None)
    n,count=c.c_uint(),c.c_uint()
    data=c.POINTER(c.c_uint)()
    assert not lib.host_processor_info(lib.mach_host_self(),2,c.byref(n),c.byref(data),c.byref(count))
    info=data[:count.value]
    task=c.c_uint.in_dll(lib,'mach_task_self_')
    assert not lib.vm_deallocate(task,c.cast(data,c.c_void_p),c.c_size_t(count.value*4))
    return sum(info)-sum(info[2::4]),sum(info)
def busy(a,b):
    return (b[0]-a[0])*os.cpu_count()/max(1,b[1]-a[1])
def sample(exe):
    log=subprocess.run([exe,'bench'],env=env,check=True,capture_output=True,text=True)
    return {k:float(v) for k,v in map(str.split,log.stdout.splitlines())}

def build(arch):
    flags=['-ffunction-sections','-fdata-sections','-fno-strict-aliasing','-ffp-contract=off',
           '-DPS3RECOMP_CRITICAL_WRITE_AVAILABLE=1','-I'+str(d)]
    if mac: flags+=['-arch',arch]
    flags+=['-I'+str(root/p) for p in ['runtime/ppu','runtime/platform','runtime/spu','include']]
    def obj(path,name,*extra):
        cpp=path.suffix=='.cpp'
        f=d/(name+'.o')
        subprocess.run(['clang++' if cpp else 'clang','-std=gnu++20' if cpp else '-std=gnu17',
                        *flags,*extra,'-c',path,'-o',f],check=True)
        return f
    common=[obj(root/'runtime/platform/win32_compat.c','platform','-O2'),
            obj(root/'runtime/diagnostics/critical_trace.c','trace','-O2'),
            obj(root/'tools/test_marked.cpp','test','-O1')]
    loader=root/'runtime/ppu/ppu_loader.cpp'
    coh=root/'runtime/spu/spu_coherency.c'
    exes={}
    for arm in ['off','fast','noquiet','short','broken']:
        source,backend=loader,coh
        if arm=='noquiet':
            source=d/'noquiet.cpp'
            old='if (spu_coh_quiet_store((uint32_t)a, vm_base + (uint32_t)a, &w, n))'
            assert loader.read_text().count(old)==1
            source.write_text(loader.read_text().replace(old,'if (false)'))
        if arm=='broken':
            backend=d/'broken.c'
            old='spu_cohv_unlock_written(ea);\n    cohv_old_ppu_break(ea & ~127u);'
            assert coh.read_text().count(old)==1
            backend.write_text(coh.read_text().replace(old,
                '__atomic_fetch_add(spu_cohv_word(ea),3u,__ATOMIC_RELEASE);\n    cohv_old_ppu_break(ea & ~127u);'))
        defs=['-DPS3RECOMP_VM_FAST_ACCESSORS='+str(int(arm!='off')),
              '-DPS3RECOMP_MARKED_STORE='+str(int(arm in ('short','broken')))]
        objects=[*common,obj(source,'loader','-O3',*defs),obj(backend,'coh','-O2',*defs)]
        exe=d/(arch+arm)
        subprocess.run(['clang++',*flags,*objects,'-pthread',
                        '-Wl,-dead_strip' if mac else '-Wl,--gc-sections','-o',exe],check=True)
        r=subprocess.run([exe],env=env,capture_output=True,text=True,timeout=45)
        if arm=='broken':
            assert r.returncode==7 and 'lost wakes=50000' in r.stderr,r
            print(arch,'mutation rejected',r.stderr.splitlines()[-1],flush=True)
        else:
            assert r.returncode==0,r
            if arm=='short':
                subprocess.run([exe],env=dict(env,PS3RECOMP_COH_QUIET_LINES='1'),check=True,timeout=45)
            exes[arm]=exe
    print(arch,'stress PASS',flush=True)
    return exes

def measure(arch,exes):
    assert mac
    runs={k:[] for k in exes}
    for exe in exes.values(): sample(exe)
    for i in range(16):
        keys=['fast','short','off','noquiet']
        if i%2: keys.reverse()
        t=ticks()
        time.sleep(.12)
        m=ticks()
        for key in keys:
            runs[key].append(sample(exes[key]))
        ratio=runs['short'][-1]['store64']/runs['fast'][-1]['store64']
        print(arch,'round',i+1,'before',round(busy(t,m),2),'during',round(busy(m,ticks()),2),
              'new/old',round(ratio,4),flush=True)
        for key in keys: print(arch,key,i+1,runs[key][-1],flush=True)
    for key,rows in runs.items():
        for n in (16,4):
            print(arch,key,'median'+str(n),
                  {k:round(statistics.median(sorted(r[k] for r in rows)[:n]),4) for k in rows[0]},flush=True)

with tempfile.TemporaryDirectory() as tmp:
    d=Path(tmp)
    (d/'ppu_recomp.h').write_text(ppu_lifter.PPULifter().emit_header())
    builds={}
    for arch in (['arm64','x86_64'] if mac and os.uname().machine=='arm64' else [os.uname().machine]):
        builds[arch]=build(arch)
    if timing:
        for arch,exes in builds.items(): measure(arch,exes)
