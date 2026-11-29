import os
from pathlib import Path

p = Path(os.path.expanduser('~/ps5hb-vk120/tools/build-psbc-ps5.sh'))
t = p.read_text()
anchor = 'python3 "$root/tooling/psbc/patch-descriptor-types.py" "$tree"\n'
add = anchor + '''
# Stage trace (the game bring-up, M3c): the title refuses dup2, so the compiler's
# stderr trace is unreachable inside it; debug_stage also appends fd-level to
# /data/gta6-lsfg-dbg.txt so a compiler crash localises to one stage in one run.
python3 "$root/tooling/psbc/patch-stage-trace.py" "$tree"
'''
n = t.count(anchor)
assert n == 1, f'anchor matched {n}x'
p.write_text(t.replace(anchor, add))
print('build-psbc-ps5.sh: stage-trace patch wired in')
