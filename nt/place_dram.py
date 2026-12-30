#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Move all code that is not time critical into the NT's DRAM.

  place_dram.py hot_code.txt file.o...

The NT loads .text into its small, fast code memory (ITC), shared by all
loaded plug-ins, and .text.nt_dram into DRAM. hot_code.txt lists what stays
fast: one regular expression per line, matched against the section name
(.text.<mangled function name>). Everything else is moved. Needs objects
built with -ffunction-sections. A pattern that matches nothing is an error,
so a renamed function cannot silently end up in slow memory.
"""
import re, subprocess, sys

hot = [l.split('#')[0].strip() for l in open(sys.argv[1])]
hot = {p: 0 for p in hot if p}
for obj in sys.argv[2:]:
    out = subprocess.run(['arm-none-eabi-readelf', '-SW', obj], capture_output=True, text=True, check=True).stdout
    args = []
    for name in sorted(set(re.findall(r'\]\s+(\.text\.\S+)\s+PROGBITS', out))):
        if name.startswith('.text.nt_dram'):
            continue
        hits = [p for p in hot if re.search(p, name)]
        for p in hits:
            hot[p] += 1
        if not hits:
            args += ['--rename-section', f'{name}=.text.nt_dram']
    if args:
        subprocess.run(['arm-none-eabi-objcopy', *args, obj], check=True)
missing = [p for p, n in hot.items() if not n]
if missing:
    sys.exit('place_dram.py: no function matches: ' + ', '.join(missing))
