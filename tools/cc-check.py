#!/usr/bin/env python3
"""Syntax/warning check of one C/C++ source file with the exact flags of the ESP-IDF build.

usage: tools/cc-check.py <source-file> [<source-file> ...]

Uses build/tanmatsu/compile_commands.json (run `make build` once first). Files that are not in
the database yet (new files) borrow the flags of a file in the same component
(main/main.c for main/, components/np2/port/emu.c for components/np2/).
Nothing is written into the build directory.
"""
import json, os, shlex, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DB = os.path.join(ROOT, "build", "tanmatsu", "compile_commands.json")

def load():
    with open(DB) as f:
        return {os.path.realpath(e["file"]): e for e in json.load(f)}

def template_for(path, db):
    rel = os.path.relpath(path, ROOT)
    if rel.startswith("main" + os.sep):
        return db.get(os.path.realpath(os.path.join(ROOT, "main", "main.c")))
    if rel.startswith(os.path.join("components", "np2")):
        return db.get(os.path.realpath(os.path.join(ROOT, "components", "np2", "port", "emu.c")))
    return None

def check(path, db):
    path = os.path.realpath(path)
    e = db.get(path) or template_for(path, db)
    if e is None:
        print(f"{path}: no compile flags found", file=sys.stderr)
        return 2
    args = shlex.split(e["command"]) if "command" in e else list(e["arguments"])
    out, skip = [], False
    for a in args:
        if skip:
            skip = False
            continue
        if a in ("-o", "-MT", "-MF"):
            skip = True
            continue
        if a in ("-MD", "-c") or a == e["file"] or os.path.realpath(a) == os.path.realpath(e["file"]):
            continue
        out.append(a)
    out += ["-fsyntax-only", path]
    r = subprocess.run(out, cwd=e.get("directory", ROOT))
    return r.returncode

def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    db = load()
    rc = 0
    for p in sys.argv[1:]:
        rc |= check(p, db)
    print("OK" if rc == 0 else "FAILED")
    return rc

if __name__ == "__main__":
    sys.exit(main())
