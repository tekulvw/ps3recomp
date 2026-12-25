#!/usr/bin/env python3
import pathlib,subprocess,tempfile,sys,os
if os.name=='nt':
 print('SKIP standalone checked engine fixture requires a POSIX compiler');sys.exit(0)
r=pathlib.Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix='rsx-checked-') as tmp:
 out=pathlib.Path(tmp)/'test'
 files=['libs/video/tests/test_rsx_checked_engine.c']+['libs/video/'+x+'.c' for x in ('rsx_draw_engine','rsx_fifo_busy','rsx_dispatch','rsx_texture_layout','rsx_vertex_compact','rsx_vertex_fetch','rsx_vp_decompiler','rsx_fp_decompiler')]+['runtime/diagnostics/critical_trace.c','runtime/diagnostics/render_ablation.c']
 subprocess.run(['cc','-std=gnu17','-O1','-ffunction-sections','-fdata-sections','-Iinclude','-Ilibs/video',*files,'-Wl,-dead_strip' if sys.platform=='darwin' else '-Wl,--gc-sections','-lm','-o',str(out)],cwd=r,check=True,timeout=300)
 for mode in ('batch_overflow','depth_failure','mrt_failure','clear_failure','success','missing','partial','failure','dirty'):subprocess.run([str(out),mode],check=True,timeout=20)
 for arm in ('main','depth-main','world'):
  subprocess.run([str(out),arm,str(out.parent/'arm')],check=True,timeout=20)
