"""Exercise the actual RF control case and persistent configuration with strict fakes."""
import argparse, pathlib, re, subprocess
p=argparse.ArgumentParser();p.add_argument('--compiler',required=True);p.add_argument('--output',required=True)
a=p.parse_args();repo=pathlib.Path(__file__).resolve().parents[2];here=pathlib.Path(__file__).resolve().parent
out=pathlib.Path(a.output).resolve();out.mkdir(parents=True,exist_ok=True)
source=(repo/'src/module/rf.cpp').read_text(encoding='utf-8')
start=source.index('case PACKET_TYPE_SERVER_DEVELOPER:');opening=source.index('{',start)
depth=1;end=opening+1
while depth:
 depth+=(source[end]=='{')-(source[end]=='}');end+=1
(out/'developer_receive_case.h').write_text(source[start:end],encoding='utf-8')
include=repo/'include';msvc=pathlib.Path(a.compiler).name.lower() in ('cl','cl.exe')
if msvc:
 include=out/'compat'
 for relative in ('config.h','module/rf_link_settings.h','module/developer_settings.h'):
  text=(repo/'include'/relative).read_text(encoding='utf-8');edits=[]
  for match in re.finditer(r'struct __attribute__\(\(packed\)\) (\w+)',text):
   opening=text.index('{',match.end());depth=1;end=opening+1
   while depth:
    depth+=(text[end]=='{')-(text[end]=='}');end+=1
   end=text.index(';',end)+1
   edits.append((match.start(),end,'#pragma pack(push, 1)\n'+text[match.start():end].replace('__attribute__((packed)) ','')+'\n#pragma pack(pop)'))
  for start,end,record in reversed(edits):text=text[:start]+record+text[end:]
  path=include/relative;path.parent.mkdir(parents=True,exist_ok=True);path.write_text(text,encoding='utf-8')
incs=[here/'fakes',include,out];exe=out/'developer.exe'
command=([a.compiler,'/nologo','/std:c++17','/EHsc','/W4','/WX','/utf-8',*['/I'+str(i) for i in incs],str(here/'developer.cpp'),'/Fe:'+str(exe)] if msvc else
 [a.compiler,'-std=c++17','-Wall','-Wextra','-Werror',*['-I'+str(i) for i in incs],str(here/'developer.cpp'),'-o',str(exe)])
subprocess.run(command,cwd=out,check=True);subprocess.run([str(exe)],cwd=out,check=True,timeout=30)
