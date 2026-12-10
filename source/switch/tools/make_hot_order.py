# Usage: make_hot_order.py [--pgo-names] <output .ld> <elf> <run dir> [more run dirs]
# --pgo-names (from lotr360-nx tools/hot_order.py, its build 276): each function is named in all three sections GCC may give it.
# Under -fprofile-use a hot function goes to .text.hot.X and a never-run one to .text.unlikely.X, which '.text.X' does not match:
# in build-nvpgo's map, 492 of hot_order.ld's 2,042 functions sat in .text.hot and 5 in .text.unlikely, left where they were.
# Without it, names as before. Writes hot_order_pgo.ld by convention (CMake LSW_HOT_ORDER_PGO_NAMES).
# Writes a linker section ordering file: the guest functions the console sampled, hottest first, so they sit together instead of spread over 80 MB of code.
# Only the placement changes. Functions not sampled keep their place. The input is hwprof.txt from any run of a build with the same code.
import re,subprocess,bisect,collections,sys
argv=[a for a in sys.argv[1:] if a!='--pgo-names'];pgo='--pgo-names' in sys.argv[1:]
out,elf=argv[0:2]
nm='C:/devkitPro/msys2/opt/devkitpro/devkitA64/bin/aarch64-none-elf-nm.exe'
A=[];N=[]
for l in subprocess.run([nm,'-n','--defined-only',elf],capture_output=True,text=True).stdout.splitlines():
    p=l.split(None,2)
    if len(p)==3 and p[1] in 'tTwW':A.append(int(p[0],16));N.append(p[2])
c=collections.Counter()
for run in argv[2:]:
    for l in open(run+'/hwprof.txt',errors='replace'):
        if not l.startswith('s '):continue
        p=l.split()
        if len(p)<6 or p[5]=='0':continue
        o=int(p[5],16);j=bisect.bisect_right(A,o)-1
        if j>=0:c[N[j]]+=int(p[4])
hot=[]
for name,n in c.most_common():
    m=re.search(r'sub_([0-9A-F]{8})',name)
    if m and n>=2:hot.append('__imp__sub_'+m.group(1))
hot=list(dict.fromkeys(hot))
with open(out,'w',newline='\n') as f:
    f.write('.text : {\n  KEEP(*(.crt0))\n')   # the NRO's header and entry stay at address 0
    for h in hot:f.write(f'  *(.text.{h} .text.hot.{h} .text.unlikely.{h})\n' if pgo else f'  *(.text.{h})\n')
    f.write('}\n')
print(len(hot),'functions')
