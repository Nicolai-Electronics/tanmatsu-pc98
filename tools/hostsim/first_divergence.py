#!/usr/bin/env python3
"""first_divergence.py - find the first instruction after which two hostsim builds disagree.

usage: first_divergence.py [--every N] [--context C] <hostsim A> <hostsim B> -- <hostsim arguments>

Both binaries are run with the same arguments (give --hdd, --keys, --frames, --load-state ... after "--")
in trace mode:

  pass 1  --trace-every N (default 1000000): the running register hash is compared every N instructions;
          both runs are stopped at the first difference. This brackets the divergence in N instructions.
  pass 2  --trace-dump <from>:<to> for that bracket: the per-instruction lines are compared.

The result is the last instruction line that is identical in both runs and the first pair that differs.
A trace line shows the state *before* the instruction with that index is executed, so the instruction of
the last identical line (or an interrupt or exception taken right after it) is the one that behaved
differently.

The trace covers CS:EIP, the eight general registers, EFLAGS and the segment registers. A wrong value that
only went to memory or to an I/O port shows up when it is loaded into a register or changes a branch; to
bracket such a difference by frame, compare "--hash-every 1" outputs first.

Exit status: 0 no divergence, 1 divergence found, 2 usage or run-time error.
Python standard library only.
"""
import subprocess
import sys


def trace_lines(proc):
    """Yield (kind, n, text) for the trace lines of a running hostsim: kind 'n', 'end' or 'T'."""
    for raw in proc.stdout:
        line = raw.rstrip("\n")
        if line.startswith("trace end n="):
            yield "end", int(line.split()[2][2:]), line
        elif line.startswith("trace n="):
            yield "n", int(line.split()[1][2:]), line
        elif line.startswith("T "):
            yield "T", int(line.split()[1]), line


def start(binary, args, extra):
    return subprocess.Popen([binary] + args + ["--quiet"] + extra, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            universal_newlines=True, bufsize=1 << 16)


def stop(*procs):
    for p in procs:
        if p.poll() is None:
            p.kill()
        p.stdout.close()
        p.stderr.close()
        p.wait()


def check_exit(proc, binary):
    err = proc.stderr.read()
    code = proc.wait()
    if code != 0:
        sys.stderr.write("first_divergence: %s exited with status %d\n%s" % (binary, code, err))
        sys.exit(2)


def main(argv):
    every = 1000000
    context = 8
    args = argv[1:]
    while args and args[0] in ("--every", "--context"):
        if len(args) < 2:
            sys.stderr.write(__doc__)
            return 2
        if args[0] == "--every":
            every = int(args[1], 0)
        else:
            context = int(args[1], 0)
        args = args[2:]
    if len(args) < 4 or args[2] != "--" or every < 1:
        sys.stderr.write(__doc__)
        return 2
    bin_a, bin_b, common = args[0], args[1], args[3:]
    for opt in ("--trace-every", "--trace-dump", "--quiet"):
        if opt in common:
            sys.stderr.write("first_divergence: do not pass %s, it is added by this script\n" % opt)
            return 2

    # ---- pass 1: bracket the divergence
    pa = start(bin_a, common, ["--trace-every", str(every)])
    pb = start(bin_b, common, ["--trace-every", str(every)])
    ga, gb = trace_lines(pa), trace_lines(pb)
    last_equal = None  # instruction count of the last identical trace line
    first_n = None
    bracket = None
    while True:
        a = next(ga, None)
        b = next(gb, None)
        if a is None and b is None:
            break
        if a is None or b is None:
            stop(pa, pb)
            sys.stderr.write("first_divergence: one run ended without a 'trace end' line (crashed?)\n")
            return 2
        if first_n is None:
            first_n = min(a[1], b[1])
        if a[2] != b[2]:
            bracket = (last_equal, min(a[1], b[1]))
            break
        last_equal = a[1]
        if a[0] == "end":
            break
    if bracket is None:
        check_exit(pa, bin_a)
        check_exit(pb, bin_b)
        stop(pa, pb)
        print("no divergence: %s instruction boundaries, identical register trace" %
              (last_equal if last_equal is not None else 0))
        return 0
    stop(pa, pb)

    # A run from a loaded state does not start at instruction 0: the first trace line is the first multiple
    # of N after the start. Everything before it is covered by that line.
    lo = bracket[0]
    if lo is None:
        lo = max(0, first_n - every) if first_n is not None else 0
    hi = bracket[1]
    print("register trace differs between instruction %d and %d" % (lo, hi))

    # ---- pass 2: per-instruction lines of the bracket
    dump = ["--trace-dump", "%d:%d" % (lo, hi)]
    pa = start(bin_a, common, dump)
    pb = start(bin_b, common, dump)
    ga, gb = trace_lines(pa), trace_lines(pb)
    history = []
    result = 1
    while True:
        a = next(ga, None)
        b = next(gb, None)
        if a is None or b is None or a[0] != "T" or b[0] != "T":
            # a run ended inside the bracket: same registers so far, but a different number of instructions
            print("one run ended inside the bracket without a differing line (the runs execute a different "
                  "number of instructions; compare their --hash-every output)")
            for line in history[-context:]:
                print("  same  " + line)
            break
        if a[2] != b[2]:
            for line in history[-context:]:
                print("  same  " + line)
            print("  A     " + a[2])
            print("  B     " + b[2])
            fa, fb = a[2].split(), b[2].split()
            diff = [x.split("=")[0] if "=" in x else "cs:eip" for x, y in zip(fa[2:], fb[2:]) if x != y]
            print("first difference before instruction %d (differs: %s)" % (a[1], ", ".join(diff) if diff else "?"))
            if history:
                print("-> instruction %s at %s, or an interrupt/exception taken after it, behaved differently" %
                      (history[-1].split()[1], history[-1].split()[2]))
            break
        history.append(a[2])
        if len(history) > 4 * context:
            del history[:-context]
        if a[1] >= hi - 1:  # end of the bracket: do not wait for the rest of the run
            print("the dumped instructions %d..%d are identical in both runs; the state differs right after "
                  "instruction %d" % (lo, hi - 1, hi - 1))
            for line in history[-context:]:
                print("  same  " + line)
            break
    stop(pa, pb)
    return result


if __name__ == "__main__":
    sys.exit(main(sys.argv))
