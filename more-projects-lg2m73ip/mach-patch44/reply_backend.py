#!/usr/bin/env python3
"""Build a private receive-only reply-port experiment from the recorded backend build."""
import json
import shlex
import shutil
import subprocess
from pathlib import Path


def build_reply_backend(build, out, log):
    build_dir = build / 'src/external/darlingserver'
    entries = json.loads((build / 'compile_commands.json').read_text())
    entry, = (e for e in entries if e['file'].endswith('/duct-tape/xnu/osfmk/ipc/mach_port.c'))
    source = Path(entry['file'])
    text = source.read_text()
    start = text.index('\nmach_port_construct(')
    end = text.index('\n}\n', start) + 3
    ctor = text[start:end]
    declaration = '\tipc_port_init_flags_t   init_flags = IPC_PORT_INIT_MESSAGE_QUEUE;'
    locked = '\t/* Port locked and active */'
    if ctor.count(declaration) != 1 or ctor.count(locked) != 1:
        raise RuntimeError('unexpected port constructor source')
    ctor = ctor.replace(declaration, declaration + '''
	const bool experiment_reply = options->flags == 0x1000;
	if (options->flags & 0x1000 && !experiment_reply) {
		return KERN_INVALID_ARGUMENT;
	}''', 1)
    ctor = ctor.replace(locked, locked + '''
	/* Temporary isolated backend: create a receive right without a send
	 * right, and prevent receive-right transfer. Full reply-message
	 * dispositions are not implemented by this trial. */
	if (experiment_reply) {
		port->ip_immovable_receive = true;
		printf("experiment_reply_port_construct name=%u immovable=%u send_rights=%u\\n",
		    *name, port->ip_immovable_receive, port->ip_srights);
	}''', 1)
    private_source = out / 'mach_port.c'
    with private_source.open('x') as f:
        f.write(text[:start] + ctor + text[end:])
    obj = out / 'mach_port.c.o'
    args = shlex.split(entry['command'])
    args[args.index('-o') + 1] = str(obj)
    args[args.index(str(source))] = str(private_source)
    subprocess.run(args, cwd=entry['directory'], stdout=log, stderr=log, check=True, timeout=45)

    relative_archive = 'duct-tape/libdarlingserver_duct_tape.a'
    archive = out / 'libdarlingserver_duct_tape.a'
    shutil.copyfile(build_dir / relative_archive, archive)
    names = subprocess.check_output(['ar', 't', archive], text=True).splitlines()
    if names.count(obj.name) != 1:
        raise RuntimeError('missing or ambiguous archive member')
    subprocess.run(['ar', 'r', archive, obj], stdout=log, stderr=log, check=True, timeout=30)
    binary = out / 'reply-darlingserver'
    link = shlex.split((build_dir / 'CMakeFiles/darlingserver.dir/link.txt').read_text())
    link[link.index('-o') + 1] = str(binary)
    link[link.index(relative_archive)] = str(archive)
    subprocess.run(link, cwd=build_dir, stdout=log, stderr=log, check=True, timeout=45)
    return binary, source, build_dir / relative_archive
