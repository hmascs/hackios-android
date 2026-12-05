#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Generate a private loader include with checked handoff and layout edits."""
from pathlib import Path
import hashlib,json
MLDR=Path('/root/workspace/hackios-run/darling-mldr-aarch64-test/src/startup/mldr')


def prepare(out):
    raw=(MLDR/'mldr.c').read_bytes()
    source=raw.decode()
    edits=[
        ('ptrace(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);','baseline_block_trace_policy();'),
        ('\tstart_thread(&mldr_load_results);','\tbaseline_emit_receipt(&mldr_load_results);\n\tstart_thread(&mldr_load_results);'),
        ('\tlr->stack_top = commpage_address(true);','\tlr->stack_top = baseline_guest_stack_top();'),
        ('#elif defined(__aarch64__)\n\t__asm__ volatile(\n\t\t"mov sp, %1\\n"\n\t\t"br %0"',
         '#elif defined(__aarch64__)\n\t__asm__ volatile(\n\t\t".global baseline_owned_brk\\n"\n\t\t"baseline_owned_brk:\\n"\n\t\t"brk #0x4a1\\n"\n\t\t".global baseline_owned_resume\\n"\n\t\t"baseline_owned_resume:\\n"\n\t\t"mov sp, %1\\n"\n\t\t"br %0"')]
    for old,new in edits:
        if source.count(old)!=1:
            raise RuntimeError('expected one exact original site')
        source=source.replace(old,new,1)
    with (out/'mldr-observed.inc').open('x') as stream:stream.write(source)
    # The upstream loader hands base-0 images (dyld) the low slot 0x200000000.
    # The iOS 16.5 20F66 shared cache declares mappings across
    # [0x180000000, 0x229EE8020), and one executable cache mapping replaced
    # dyld's text. The guest then took SIGILL at the former dyld+0x65620.
    # The slot is moved above the cache span; dyld is
    # position-independent and slides itself, so this changes placement only.
    lraw=(MLDR/'loader.c').read_bytes()
    lsource=lraw.decode()
    lold='static uintptr_t next_low_addr = 0x200000000ULL; /* 8 GiB; leave 4GiB+ for main exe */'
    lnew='static uintptr_t next_low_addr = 0x240000000ULL; /* 9 GiB: above the iOS 16.5 20F66 shared-cache span [0x180000000,0x229EE8020) */'
    if lsource.count(lold)!=1:
        raise RuntimeError('expected one exact loader slot site')
    lsource=lsource.replace(lold,lnew,1)
    with (out/'loader.c').open('x') as stream:stream.write(lsource)
    stack_raw=(MLDR/'stack.c').read_bytes()
    stack=stack_raw.decode()
    stack_edits=[
        ('char __user* applep_contents[4];', 'char __user* applep_contents[5];\n\tchar ptr_munge[sizeof("ptr_munge=0x") + 16] = {0};\n\tuint64_t token=0;\n\twhile (!token) {\n\t\tif (getentropy(&token,sizeof token)) { perror("ptr_munge entropy"); exit(1); }\n\t}\n\tsnprintf(ptr_munge,sizeof ptr_munge,"ptr_munge=0x%llx",(unsigned long long)token);'),
        ('sizeof(kernfd) + sizeof(elfcalls));', 'sizeof(kernfd) + sizeof(elfcalls) + sizeof(ptr_munge));'),
        ('applep_contents[3] = NULL;', 'char *token_user=elfcalls_user-sizeof(ptr_munge);\n\tmemcpy(token_user,ptr_munge,sizeof(ptr_munge));\n\tapplep_contents[3] = token_user;\n\tapplep_contents[4] = NULL;'),
    ]
    for old,new in stack_edits:
        if stack.count(old)!=1:raise RuntimeError('unexpected stack builder site')
        stack=stack.replace(old,new,1)
    with (out/'stack.c').open('x') as stream:stream.write(stack)
    return {'source_sha256':hashlib.sha256(raw).hexdigest(),'generated_sha256':hashlib.sha256(source.encode()).hexdigest(),
        'edits':len(edits),'existing_stack_builder_preserved':False,'real_elfcalls_make_preserved':True,
        'stack_apple_key':'ptr_munge','stack_generated_sha256':hashlib.sha256(stack.encode()).hexdigest(),
        'setup_space_and_post_stack_RPCS_preserved':True,'policy_write_call_not_attempted':True,
        'owned_BRK_before_original_SP_branch':True,'upstream_generated_include_not_delivered':True,
        'loader_slot_source_sha256':hashlib.sha256(lraw).hexdigest(),
        'loader_slot_generated_sha256':hashlib.sha256(lsource.encode()).hexdigest(),
        'loader_slot_edits':1,'loader_slot_from':0x200000000,'loader_slot_to':0x240000000,
        'loader_slot_reason':'upstream slot overlapped the 20F66 shared-cache span; placement only, dyld is position-independent'}
