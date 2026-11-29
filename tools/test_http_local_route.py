#!/usr/bin/env python3
"""Real local GET/XML and pre-network denial; all endpoints are synthetic."""
import argparse,os,subprocess,tempfile
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
PREFIX='[cellHttp] DIAGNOSTIC STOP before network'
def main():
 parser=argparse.ArgumentParser();parser.add_argument('--ubsan',action='store_true');args=parser.parse_args()
 with tempfile.TemporaryDirectory(prefix='http-local-route-') as td:
  exe=Path(td)/'fixture'
  flags=['-fsanitize=undefined','-fno-sanitize-recover=all']if args.ubsan else[]
  p=subprocess.run([os.environ.get('CC','cc'),*flags,'-std=gnu17','-I'+str(ROOT/'include'),str(ROOT/'libs/network/tests/test_http_local_route.c'),'-o',str(exe)],capture_output=True,text=True,timeout=30)
  assert p.returncode==0,p.stdout+p.stderr
  base={k:v for k,v in os.environ.items() if not k.startswith('PS3RECOMP_HTTP_')}
  configured=dict(base,PS3RECOMP_HTTP_LOCAL_ONLY='1',PS3RECOMP_HTTP_LOCAL_METHOD='GET',PS3RECOMP_HTTP_LOCAL_HOST='127.0.0.1',PS3RECOMP_HTTP_LOCAL_PORT='8080',PS3RECOMP_HTTP_LOCAL_PATH='/news/index.xml')
  cases=[]
  def run(mode,env,code):
   p=subprocess.run([str(exe),mode],env=env,capture_output=True,text=True,timeout=5);out=p.stdout+p.stderr
   if 'SKIP:' in out:return False
   assert p.returncode==code,(mode,p.returncode,out)
   if mode=='parse-fragment'and code==0:assert 'LOCAL_URI_REJECT'in out and 'NETWORK_TRIPWIRE'not in out,out
   if code==85:assert PREFIX in out and 'NETWORK_TRIPWIRE' not in out,out
   if ('PS3RECOMP_HTTP_LOCAL_ONLY' in env and env['PS3RECOMP_HTTP_LOCAL_ONLY']!='0') or env.get('PS3RECOMP_HTTP_CAPTURE_ONLY')=='1':assert 'SECRET_CANARY' not in out,out
   if 'PS3RECOMP_HTTP_LOCAL_ONLY' in env and env['PS3RECOMP_HTTP_LOCAL_ONLY']!='0':
    for line in out.splitlines():
     if line.startswith('[cellHttp]'):
      assert line.startswith((PREFIX,'[cellHttp] LOCAL route allowed','[cellHttp]   Response status:','[cellHttp]   Content-Length:')),line
   cases.append((mode,code));print('PASS',mode,code,flush=True);return True
  # First RED: old transport ignores local mode and reaches the fatal resolver.
  if not run('route',configured,85):return 0
  for mode in ('host','public','hostname','method','body','length','scheme','credentials','query','control','header-length','header-transfer','header-host','header-crlf','header-overflow'):
   run(mode,configured,85)
  run('long-path',dict(configured,PS3RECOMP_HTTP_LOCAL_PATH='/'+('a'*510)),85)
  for key,value in [('METHOD',None),('HOST',None),('PORT',None),('PATH',None),('METHOD','POST'),('HOST','8.8.8.8'),('HOST','localhost'),('HOST','127.00.0.1'),('HOST','169.254.1.2'),('PORT','0'),('PORT','65536'),('PORT','8080x'),('PATH','/news/index.xml?QUERY_SECRET_CANARY'),('PATH','relative')]:
   env=dict(configured);name='PS3RECOMP_HTTP_LOCAL_'+key
   if value is None:env.pop(name)
   else:env[name]=value
   run('normal',env,85)
  run('normal',dict(configured,PS3RECOMP_HTTP_CAPTURE_ONLY='1',PS3RECOMP_HTTP_LOCAL_HOST='external.invalid'),85)
  for host in ('10.1.2.3','172.16.0.1','172.31.255.254','192.168.1.2','127.1.2.3'):
   run('configured-host',dict(configured,PS3RECOMP_HTTP_LOCAL_HOST=host),91)
  for host in ('172.15.0.1','172.32.0.1','192.167.0.1','0.0.0.0','::1','4294967306.1.2.3'):
   run('configured-host',dict(configured,PS3RECOMP_HTTP_LOCAL_HOST=host),85)
  run('normal',base,91)
  run('normal',dict(configured,PS3RECOMP_HTTP_LOCAL_ONLY='0'),91)
  for selected in ('2','true','01',''):
   run('normal',dict(configured,PS3RECOMP_HTTP_LOCAL_ONLY=selected),85)

  run('normal',dict(configured,PS3RECOMP_HTTP_LOCAL_ONLY='true',PS3RECOMP_HTTP_CAPTURE_ONLY='1'),85)
  run('parse-normal',configured,91)
  run('parse-fragment',configured,0)
  run('parse-fragment',dict(configured,PS3RECOMP_HTTP_CAPTURE_ONLY='1'),85)
  run('parse-fragment',base,91)
  run('parse-fragment',dict(configured,PS3RECOMP_HTTP_LOCAL_ONLY='0'),91)
  run('parse-allow',configured,0)
  run('allow',dict(configured,PS3RECOMP_HTTP_CAPTURE_ONLY='0'),0);run('allow-framing',configured,0);run('redirect',configured,0)
  print(f'PASS {len(cases)} actual local-route cases; numeric transport, denial, capture priority and log redaction')
 return 0
if __name__=='__main__':raise SystemExit(main())
