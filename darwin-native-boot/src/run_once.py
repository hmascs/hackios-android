#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""One bounded real selector-74 callback trial, retaining the next event."""
from pathlib import Path
import hashlib,json,os,platform,resource,signal,struct,subprocess,sys,tempfile,time
from prepare import prepare
from reply_backend import build_reply_backend
HERE=Path(__file__).resolve().parent
BASE=HERE.parent
MLDR=Path('/root/workspace/hackios-run/darling-mldr-aarch64-test/src/startup/mldr')
UP=MLDR.parents[1]/'external/darlingserver'
BUILD=Path('/root/workspace/hackios-run/mach-core-kmwh3eu3/build-v3')
SERVER=BUILD/'src/external/darlingserver/darlingserver'
HEAD=BUILD/'src/external/darlingserver/include'
RPC=BUILD/'src/external/darlingserver/src/rpc.c'
CONFIG=BUILD/'src/include/darling-config.h'
RTSIG=BUILD/'src/startup/rtsig.h'
OWN=('protocol.h','worker.c','controller.c','dispatch.inc','restartable_wire.h','prepare.py','run_once.py','reply_backend.py')
CACHE_DIR=Path('/root/workspace/hackios-run/shared-cache-20F66-v2')
PRIVATES=[(BASE/'pair-map11/run01/launchd.private','sbin/launchd.ios',525088,'4c61512d19b9a55a6ddad27e23b88fc5008fbf77d0c0b5e6bdd7c7d90cef3e06'),
 (Path('/root/workspace/hackios-run/patcher29/dyld.patched-v2'),'usr/lib/dyld',922912,'52a47fb0b611f728c4875096894e3ea892a90e9b9aeb208df5b68d5822d5be82')]


def sha(data):return hashlib.sha256(data).hexdigest()
def save(path,value):
    with path.open('x') as stream:json.dump(value,stream,indent=2);stream.write('\n')
def identity(path):
    st=path.stat()
    return {'path':str(path),'bytes':st.st_size,'inode':st.st_ino,'mtime_ns':st.st_mtime_ns,'mode':st.st_mode,'sha256':sha(path.read_bytes())}
def terminate(process,sig):
    if process is not None and process.poll() is None:
        os.killpg(process.pid,sig)
        try:process.wait(timeout=3)
        except subprocess.TimeoutExpired:
            os.killpg(process.pid,signal.SIGKILL);process.wait(timeout=3)


def main():
    if len(sys.argv)!=2 or not sys.argv[1].startswith('run') or not sys.argv[1][3:].isdigit():raise SystemExit('exclusive runNN required')
    os.umask(0o077)
    resource.setrlimit(resource.RLIMIT_CORE,(0,0))
    out=HERE/sys.argv[1];out.mkdir(mode=0o700,exist_ok=False)
    snap=out/'input';snap.mkdir()
    sources={name:HERE/name for name in OWN}
    sources.update({name:BASE/'first-stop10'/name for name in ('first_stop.h','first_stop.c')})
    sources.update({name:BASE/'codec-bridge'/name for name in ('native_ptrace_bridge.h','native_ptrace_bridge.c')})
    codec=Path('/root/workspace/hackios-run/native-bootstrap-abi-q3aj2ej4/darwin-frame-contract-v1')
    sources.update({name:codec/name for name in ('darwin_frame.h','darwin_frame.c')})
    protected=list(sources.values())+[MLDR/name for name in ('mldr.c','stack.c','loader.c','loader.h','commpage.c','commpage.h',
        'elfcalls/elfcalls.c','elfcalls/elfcalls.h','elfcalls/threads.c','elfcalls/threads.h','elfcalls/dthreads.h','resources/dserver-rpc-defs.h')]
    protected += [SERVER,CONFIG,RTSIG,RPC,HEAD/'darlingserver/rpc.h',UP/'include/darlingserver/rpc-supplement.h']+[row[0] for row in PRIVATES]
    reply_backend=os.environ.get('MACH_EXPERIMENT_REPLY_SERVER')=='1'
    if reply_backend:
        protected.extend([UP/'duct-tape/xnu/osfmk/ipc/mach_port.c',SERVER.parent/'duct-tape/libdarlingserver_duct_tape.a'])
    before=[identity(path) for path in protected];save(out/'inputs-before.json',before)
    for name,path in sources.items():
        with (snap/name).open('xb') as stream:stream.write(path.read_bytes())
    result={'scope':'existing Darling full main/stack as unverified target input; bounded real mprotect/Mach self ports and next event',
        'iOS_ABI_verified':False,'boot_verified':False,'SpringBoard_ready':False,'native_controller_runs':0,
        'server_runs':0,'Apple_instruction_inspection':False,'Apple_payload_instruction_modifications':0,
        'new_APFS_reads':0,'policy_write_operations':0,'outer_timeout':False,'build_stages':[],
        'protected_before':before,'source_snapshots':{name:sha((snap/name).read_bytes()) for name in sources},'limits':{'mprotect_calls':8,'dispatch_stops':400000,'child_seconds':600,'outer_seconds':900}}
    began=time.monotonic();server=probe=None;status=1
    try:
        if platform.machine()!='aarch64':raise RuntimeError('native AArch64 required')
        if sha((MLDR/'loader.c').read_bytes())!='5f8b2fefa77a0389dc059526d8e2a7dc92d4fd9ff6ce501f1f6f2902e78a00b3':raise RuntimeError('loader identity changed')
        result['transformation']=prepare(snap)
        server_binary=SERVER
        if reply_backend:
            with (out/'reply-build.log').open('xb') as log:
                server_binary,src,archive=build_reply_backend(BUILD,out,log)
            result['reply_backend']={'binary':str(server_binary),'sha256':sha(server_binary.read_bytes()),'source':str(src),'archive':str(archive),'scope':'immovable receive-right construction only'}
        include=['-I',str(snap),'-isystem',str(MLDR),'-isystem',str(MLDR/'include'),'-isystem',str(HEAD),'-isystem',str(UP/'include'),'-isystem',str(BUILD/'src/startup'),'-isystem',str(BUILD/'src/include')]
        common=['clang','-std=gnu11','-O2','-fPIE','-D_GNU_SOURCE','-include',str(CONFIG)]+include
        upstream=[snap/'worker.c',MLDR/'commpage.c',MLDR/'elfcalls/elfcalls.c',MLDR/'elfcalls/threads.c']
        commands=[];objects=[]
        for index,source in enumerate(upstream):
            obj=out/f'upstream-{index}.o';objects.append(obj)
            commands.append(common+['-c',str(source),'-o',str(obj)])
        rpcobj=out/'mldr-rpc.o';objects.append(rpcobj)
        commands.append(common+['-include',str(MLDR/'resources/dserver-rpc-defs.h'),'-c',str(RPC),'-o',str(rpcobj)])
        binary=out/'mach-entry.elf'
        commands.append(['clang','-std=gnu11','-O2','-fPIE','-pie','-Wall','-Wextra','-Werror','-Wl,-z,now']+include+
            (['-DEXPERIMENT_REPLY_PORT=1'] if reply_backend else [])+
            (['-DEXPERIMENT_PTHREAD_DISPATCHFUNC=1'] if os.environ.get('MACH_PROBE_PTHREAD_DISPATCHFUNC')=='1' else [])+
            (['-DEXPERIMENT_THREADS=1'] if os.environ.get('MACH_PROBE_THREADS')=='1' else [])+[str(snap/'controller.c'),str(snap/'first_stop.c'),str(snap/'native_ptrace_bridge.c'),str(snap/'darwin_frame.c')]+[str(path) for path in objects]+['-pthread','-ldl','-lrt','-lm','-lcrypto','-o',str(binary)])
        result['build_commands']=commands
        with (out/'build.stdout').open('xb') as so,(out/'build.stderr').open('xb') as se:
            for command in commands:
                build=subprocess.run(command,cwd=snap,stdout=so,stderr=se,timeout=40)
                result['build_stages'].append(build.returncode)
                if build.returncode:raise RuntimeError('build failed before private copy/server/native trial')
        result['binary_sha256']=sha(binary.read_bytes())
        with binary.open('rb') as stream:header=stream.read(64)
        if header[:6]!=b'\x7fELF\x02\x01' or struct.unpack_from('<H',header,18)[0]!=183:raise RuntimeError('wrong native ELF format')
        sysroot=Path(tempfile.mkdtemp(prefix='test-root-entry17-',dir=BUILD.parent))
        if sysroot.resolve().parent!=BUILD.parent.resolve():raise RuntimeError('server root outside supported experiment')
        result['private_copies']=[]
        for source,relative,expected_bytes,digest in PRIVATES:
            blob=source.read_bytes()
            if len(blob)!=expected_bytes or sha(blob)!=digest:raise RuntimeError('opaque input identity mismatch')
            target=sysroot/relative;target.parent.mkdir(mode=0o700,parents=True,exist_ok=True)
            with target.open('xb') as stream:stream.write(blob);stream.flush();os.fchmod(stream.fileno(),0o400)
            result['private_copies'].append({'source':str(source),'target':str(target),'bytes':len(blob),'sha256':digest,'alias':relative})
        cache=sysroot/'System/Library/Caches'
        cache.mkdir(mode=0o700,parents=True,exist_ok=True)
        os.symlink(str(CACHE_DIR),str(cache/'com.apple.dyld'))
        cryptex=sysroot/'System/Cryptexes'
        cryptex.mkdir(parents=True,exist_ok=True)
        os.symlink('../..',str(cryptex/'OS'))
        if (cryptex/'OS').resolve()!=sysroot.resolve():raise RuntimeError('Cryptex alias escaped the experiment root')
        result['cryptex_alias']=str(cryptex/'OS')
        result['shared_cache']={'dir':str(CACHE_DIR),'symlink':str(cache/'com.apple.dyld'),'files':len(list(CACHE_DIR.glob('dyld_shared_cache*')))}
        (sysroot/'.tsd-patch').write_bytes(b'')
        socket=sysroot/'.darlingserver.sock'
        if len(os.fsencode(socket))>=108:raise RuntimeError('AF_UNIX path too long')
        result['server_root']=str(sysroot)
        with (out/'server.stdout').open('xb') as so,(out/'server.stderr').open('xb') as se:
            server=subprocess.Popen([str(server_binary),str(sysroot)],cwd=out,env=dict(os.environ,DSERVER_LOG_STDERR='1',DSERVER_LOG_LEVEL='debug'),stdout=so,stderr=se,start_new_session=True)
            result.update(server_runs=1,server_pid=server.pid)
            deadline=time.monotonic()+6
            while not socket.exists() and server.poll() is None and time.monotonic()<deadline:time.sleep(0.02)
            if not socket.exists() or server.poll() is not None:raise RuntimeError('actual server startup failed')
            command=[str(binary),str(sysroot/'sbin/launchd.ios')]
            environment={'__mldr_sockpath':str(socket),'__mldr_DYLD_ROOT_PATH':str(sysroot)}
            result['probe_command']=command;result['probe_environment']=environment
            with (out/'probe.stdout').open('xb') as po,(out/'probe.stderr').open('xb') as pe:
                probe=subprocess.Popen(command,cwd=out,env=environment,stdout=po,stderr=pe,start_new_session=True)
                result.update(native_controller_runs=1,probe_pid=probe.pid)
                try:result['probe_exit']=probe.wait(timeout=600)
                except subprocess.TimeoutExpired:
                    result['outer_timeout']=True;terminate(probe,signal.SIGKILL);result['probe_exit']=probe.returncode
            result['server_alive_after_probe']=server.poll() is None
        result['events']=[json.loads(line) for line in (out/'probe.stdout').read_text().splitlines() if line.strip()]
        result['Apple_payload_instruction_modifications']=sum(e.get('event')=='guest_cache_tsd_patch_verified' for e in result['events'])
        result['Apple_instruction_inspection']=bool(result['Apple_payload_instruction_modifications'])
        result['private_copies_unchanged']=all(sha(Path(row['target']).read_bytes())==row['sha256'] for row in result['private_copies'])
        if result['outer_timeout'] or result['probe_exit']!=0:raise RuntimeError('trial did not satisfy controller criteria; retain and do not replay')
        status=0
    except Exception as error:result['error']=type(error).__name__+': '+str(error)
    finally:
        terminate(probe,signal.SIGKILL)
        if server is not None:
            result['server_exit_before_cleanup']=server.poll();terminate(server,signal.SIGTERM)
            result['server_exit_after_cleanup']=server.returncode
        result['protected_after']=[identity(path) for path in protected]
        result['protected_unchanged']=result['protected_after']==before
        if not result['protected_unchanged']:status=1
        result.update(exit_code=status,elapsed_seconds=time.monotonic()-began,
            log_hashes={name:sha((out/name).read_bytes()) for name in ('build.stdout','build.stderr','probe.stdout','probe.stderr','server.stdout','server.stderr','child.maps',*[p.name for p in sorted(out.glob('mprotect-*-after.maps'))]) if (out/name).exists()})
        save(out/'result.json',result)
        print(json.dumps({key:value for key,value in result.items() if key not in ('protected_before','protected_after','build_commands')},ensure_ascii=False),flush=True)
    return status


if __name__=='__main__':raise SystemExit(main())
