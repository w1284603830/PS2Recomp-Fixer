"""Count POPCNT, AES-NI, AVX2/FMA/BMI and AVX instructions in a native PE or COFF object via dumpbin /disasm (streamed).

  isa_scan.py <exe-dll-or-obj> <out.json>

Counts are an upper bound: data decoded as code and CPU-dispatched paths (CRT, MSVC auto-vectoriser
`cmp [__isa_available],N`) are included; inspect the listed addresses before calling a hit unguarded.
"""
import os
import re, subprocess, sys, json, collections
DUMPBIN = os.environ.get('DUMPBIN', 'dumpbin.exe')  # set DUMPBIN or run from a VS developer prompt
AVX2 = re.compile(r'^(vpbroadcast|vbroadcasti128|vperm2i128|vpermq|vpermd|vpermps|vinserti128|vextracti128|vpgather|vgather|vpmaskmov|vpsllv|vpsrlv|vpsrav)')
FMA = re.compile(r'^vf(n?)m(add|sub)')
BMI = re.compile(r'^(andn|bextr|blsi|blsmsk|blsr|shlx|shrx|sarx|rorx|bzhi|pdep|pext|mulx|tzcnt)$')
AES = re.compile(r'^v?aes(?:enc|enclast|dec|declast|imc|keygenassist)$')
decoded = 0
counts = collections.Counter(); first = {}
proc = subprocess.Popen([DUMPBIN, '/nologo', '/disasm:nobytes', sys.argv[1]], stdout=subprocess.PIPE, text=True, errors='replace')
line_re = re.compile(r'^\s+([0-9A-F]{16}): (\S+)\s*(.*)$')
for line in proc.stdout:
    m = line_re.match(line)
    if not m: continue
    decoded += 1
    addr, mn, ops = m.groups()
    kind = None
    if mn == 'popcnt': kind = 'popcnt'
    elif AES.match(mn): kind = 'aes'
    elif AVX2.match(mn) or (mn.startswith('vp') and 'ymm' in ops): kind = 'avx2'
    elif FMA.match(mn): kind = 'fma'
    elif BMI.match(mn): kind = 'bmi'
    elif mn.startswith('v') and mn not in ('verr','verw'): kind = 'avx'
    if kind:
        counts[kind] += 1
        first.setdefault(kind, []).append(addr) if len(first.get(kind, [])) < 2000 else None
if proc.wait():
    sys.exit("dumpbin disassembly failed")
with open(sys.argv[2], 'w') as output:
    json.dump({'instructions_scanned': decoded, 'counts': counts, 'addresses': first}, output)
if not decoded:
    sys.exit("No native instructions decoded (an LTCG object must be checked in its linked image)")
print(sys.argv[1], decoded, "instructions", dict(counts))
