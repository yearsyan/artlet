"""Move a named method end marker after .cfi_endproc without moving instructions."""
from pathlib import Path
import re, sys
p=Path(sys.argv[1])
s=p.read_text()
rx=r'(?m)^([ \t]*\.private_extern[ \t]+(\w+_end)\n[ \t]*\.globl[ \t]+\2\n\2:\n)([ \t]*\.cfi_endproc\n)'
s,n=re.subn(rx,r'\3\1',s)
print(p,'end markers:',n)
p.write_text(s)
