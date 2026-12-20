"""Generate the pinned Host/ARM64 C++ source list and ELF format-only headers."""
from pathlib import Path
import re, subprocess, sys
root=Path("aosp")
def put(file,text):
    file=Path(file)
    file.parent.mkdir(exist_ok=True,parents=True)
    if not file.exists() or file.read_text()!=text:
        file.write_text(text)
for src,dst in [('libc/include/elf.h','elf.h'),('libc/include/bits/elf_common.h','bits/elf_common.h'),
                ('libc/kernel/uapi/linux/elf.h','format/linux-elf.h'),
                ('libc/kernel/uapi/linux/elf-em.h','format/linux-elf-em.h')]:
    v=(root/'bionic'/src).read_text()
    v=v.replace('#include <bits/auxvec.h>','').replace('#include <linux/elf.h>','#include "format/linux-elf.h"').replace('#include <linux/elf-em.h>','#include "format/linux-elf-em.h"')
    v=v.replace('#include <linux/types.h>','#include <stdint.h>\ntypedef uint16_t __u16; typedef int16_t __s16;\ntypedef uint32_t __u32; typedef int32_t __s32;\ntypedef uint64_t __u64; typedef int64_t __s64;')
    put('gen/'+dst,v)
bp=(root/'art/runtime/Android.bp').read_text().split('name: "libart-runtime_common_defaults",',1)[1].split('\n}',1)[0]
src=[]
for section in [bp,bp.split('        arm64: {',1)[1],bp.split('        host: {',1)[1]]:
    lines=section.split('srcs: [',1)[1].split(']',1)[0]
    src+=re.findall(r'^\s*"([^":]+\.cc)",',lines,re.M)
if len(src)<220 or len(set(src))!=len(src) or not all((root/'art/runtime'/s).is_file() for s in src):
    raise RuntimeError('Unexpected Android.bp structure')
put('gen/runtime.cmake','set(RUNTIME_CC\n' + ''.join('  ${A}/art/runtime/'+s+'\n' for s in src)+')\n')
print('Host arm64 runtime translation units',len(src))
lz=(root/'external/lzma/Android.bp').read_text().split('name: "liblzma",')[1].split("srcs: [",1)[1].split(']',1)[0]
files=re.findall(r'"(C/[a-zA-Z0-9_]+\.c)"',lz)
assert len(files)>25
put("gen/lzma.cmake","set(LZ_SRC " + " ".join(files)+")\n")

# Match the common and ARM64 codegen lists in the pinned ART compiler.
bp = (root / "art/compiler/Android.bp").read_text().split('name: "libart-compiler-defaults",', 1)[1]
compiler = []
for section in (bp, bp.split('        arm64: {', 1)[1]):
    lines = section.split("srcs: [", 1)[1].split("]", 1)[0]
    compiler.extend(re.findall(r'^\s*"([^":]+\.cc)",', lines, re.M))
if (len(compiler) < 80 or len(set(compiler)) != len(compiler)
        or not all((root / 'art/compiler' / s).is_file() for s in compiler)):
    raise RuntimeError("Unexpected ART compiler source list")
put("gen/compiler.cmake", "set(COMPILER_CC\n" +
    "".join("  ${A}/art/compiler/" + s + "\n" for s in compiler) + ")\n")
