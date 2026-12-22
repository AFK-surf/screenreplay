# repeat.py IN N OUT : the same frames N times over
import sys
b=open(sys.argv[1],"rb").read(); i=13+(3<<((b[10]&7)+1) if b[10]&128 else 0)
def blocks(j):
    while b[j]: j+=b[j]+1
    return j+1
j=i; first=None
while b[j]!=0x3b:
    if first is None and (b[j]==0x2c or b[j:j+2]==b"\x21\xf9"): first=j
    if b[j]==0x21: j=blocks(j+2)
    else: j=blocks(j+11+(3<<((b[j+9]&7)+1) if b[j+9]&128 else 0))
open(sys.argv[3],"wb").write(b[:first]+b[first:j]*int(sys.argv[2])+b"\x3b")
