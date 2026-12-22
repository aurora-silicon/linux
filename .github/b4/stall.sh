#!/bin/bash
# stall.sh IMAGE SYSTEM.MAP OUT: boot, then print each CPU's call chain from the frame pointers, four times.
IMG=$1 MAP=$2 OUT=$3; mkdir -p "$OUT/i"
aarch64-linux-gnu-gcc -O2 -static -o "$OUT/i/init" .github/b4/faultinit.c; (cd "$OUT/i" && echo init | cpio -o -H newc --quiet) > "$OUT/initrd"
cat > "$OUT/bt.py" <<'P'
import bisect,re,socket,sys,time
port,mp=int(sys.argv[1]),sys.argv[2]
S=sorted((int(a,16),n) for a,_,n in (l.split() for l in open(mp)) if not n.startswith('$')); A=[a for a,_ in S]
def sym(a):
    i=bisect.bisect_right(A,a)-1; return '%s+0x%x'%(S[i][1],a-S[i][0]) if i>=0 and a-S[i][0]<1<<20 else hex(a)
s=socket.create_connection(('127.0.0.1',port)); s.settimeout(3)
def cmd(c):
    s.sendall(c.encode()+b'\n'); b=b''
    while b.count(b'(qemu) ')<1:
        try: b+=s.recv(65536)
        except socket.timeout: break
    return b.decode(errors='replace')
cmd('')
for r in range(4):
    cmd('stop')
    for c in (0,1):
        cmd('cpu %d'%c); t=cmd('info registers')
        g=lambda k:int(re.search(k+r'=([0-9a-f]+)',t)[1],16)
        pc,lr,fp=g('PC'),g('X30'),g('X29'); ps=re.search(r'PSTATE=(\w+)',t)
        print('--- round',r,'cpu',c,'pstate',ps and ps[1],'x0',hex(g('X00')),'x19',hex(g('X19')),'x20',hex(g('X20')))
        o=[sym(pc),'lr '+sym(lr)]
        for _ in range(26):
            m=re.findall(r'0x([0-9a-f]{16})',cmd('x/2gx 0x%x'%fp).split(':',1)[-1])
            if len(m)<2: break
            fp,ra=int(m[0],16),int(m[1],16)
            if not fp or not ra: break
            o.append(sym(ra|0xffff<<48 if ra>>47&1 else ra))
        print('   '+'\n   '.join(o),flush=True)
    cmd('cont'); time.sleep(4)
P
B="console=ttyAMA0 earlycon=pl011,0x9000000 keep_bootcon nokaslr kunit.autorun=0 panic=-1 loglevel=8 b4.suite=apple-rtkit b4.max=5 b4.req=0x1-0x2 b4.rej=0x1-0x2"
mkfifo "$OUT/int"
# Every exception QEMU takes; keep the first 400 blocks that are an abort, an undefined instruction or a BRK.
python3 - "$OUT/int" "$MAP" > "$OUT/exc" <<'P' &
import bisect,re,sys
S=sorted((int(a,16),n) for a,_,n in (l.split() for l in open(sys.argv[2])) if not n.startswith('$')); A=[a for a,_ in S]
def sym(h):
    a=int(h,16); i=bisect.bisect_right(A,a)-1; return '%s+0x%x'%(S[i][1],a-S[i][0]) if i>=0 and a-S[i][0]<1<<20 else h
n=0; keep=False
for l in open(sys.argv[1],errors='replace'):
    if l.startswith('Taking exception'): keep='Abort' in l or 'Undefined' in l or 'BKPT' in l or 'BRK' in l; n+=keep
    if keep and n<=400:
        print(re.sub(r'(ELR |FAR |PC )0x([0-9a-f]+)',lambda m:m[0]+' '+sym(m[2]),l.rstrip()),flush=True)
P
timeout -k 5 100 qemu-system-aarch64 -M virt,gic-version=3 -cpu max,pauth-impdef=on -smp 2 -m 1536 -nographic -no-reboot -nodefaults -serial "file:$OUT/log" -d int -D "$OUT/int" -kernel "$IMG" -initrd "$OUT/initrd" -append "$B"
wait; grep -c 'Taking' "$OUT/exc"; echo "=== exc"; head -150 "$OUT/exc"; echo "=== log"; tail -4 "$OUT/log"
