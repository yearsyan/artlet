#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Use the source groups of android-17.0.0_r2. Refuse unmapped or missing inputs."""
from pathlib import Path
import re

A = Path("aosp")
def group(relative, name):
    d = A / relative
    s = (d / "Android.bp").read_text()
    before, sep, body = s.partition('name: "' + name + '",')
    if not sep:
        raise ValueError(name)
    body = body.split("\n}",1)[0].split("srcs: [",1)[1].split("]",1)[0]
    files = re.findall(r'^\s*"([^"]+)"',body,re.M)
    if not files or not all((d / x).is_file() for x in files):
        raise ValueError(name + " incomplete " + str(files))
    return [str((d/f).relative_to(A)) for f in files]

def put(file, data):
    if not file.is_file() or file.read_text()!=data:
        file.write_text(data)

groups = {
    "JAVACORE":group("libcore/luni/src/main/native","luni_native_srcs"),
    "ANDROIDIO":group("libcore/luni/src/main/native","libandroidio_srcs"),
    "OPENJDK":group("libcore/ojluni/src/main/native","libopenjdk_native_srcs"),
    "FDLIBM":group("external/fdlibm","libfdlibm"),
    "EXPAT":group("external/expat","libexpat"),
}
for name, files in groups.items():
    print(name, len(files))
text = "".join("set("+name+"_SRC\n"+ "".join("  @@A@@/"+x+"\n" for x in files)+")\n" for name,files in groups.items())
put(Path('gen/core-sources.cmake'),text.replace("@@A@@","$"+"{A}"))
