# drive.py OUT ROUNDS GIF... : digests of every shown frame, then interleaved timing.
import hashlib,json,os,subprocess,sys,tempfile
out,rounds,gifs=sys.argv[1],int(sys.argv[2]),sys.argv[3:]
WIN=sys.platform=="win32"; X=".exe" if WIN else ""
import ctypes
class PMC(ctypes.Structure): _fields_=[("cb",ctypes.c_uint32),("pf",ctypes.c_uint32)]+[(f"s{i}",ctypes.c_size_t) for i in range(8)]
def peak(q):
    m=PMC(); m.cb=ctypes.sizeof(m); f=ctypes.windll.psapi.GetProcessMemoryInfo; f.argtypes=[ctypes.c_void_p,ctypes.c_void_p,ctypes.c_uint32]
    return (m.s0,m.s7) if f(int(q._handle),ctypes.byref(m),m.cb) else (0,0)
P=os.environ["PLANS"].split() if os.environ.get("PLANS") else ["play","cold_end","step_back","drag_back","drag_fwd","random","hover_play","thumbs"]
I={i:["bin/"+i+X,"-"] for i in os.environ.get("ARMS","old new").split()}
def run(i,g,p,all=False):
    with tempfile.TemporaryFile() as e:
        q=subprocess.Popen(I[i]+[g,p]+(["all"] if all else []),stdout=subprocess.PIPE,stderr=e)
        h=hashlib.sha256()
        for c in iter(lambda:q.stdout.read(1<<20),b""): h.update(c)
        if WIN: st=q.wait(); rss,priv=peak(q)
        else:
            _,st,ru=os.wait4(q.pid,0); q.returncode=st; rss=ru.ru_maxrss*(1 if sys.platform=="darwin" else 1024); priv=0
        e.seek(0); t=e.read().decode()
        if st: raise SystemExit(f"{i} {g} {p}: {t}")
    if sys.platform=="darwin" and not all and p in ("cold_end","back17"):
        o=subprocess.run(["/usr/bin/time","-l"]+I[i]+[g,p],stdout=subprocess.DEVNULL,stderr=subprocess.PIPE,text=True).stderr
        priv=int([l for l in o.splitlines() if "peak memory footprint" in l][0].split()[0])
    v=t.split(); return h.hexdigest(),[int(x)/1000 for x in v[2:]],int(v[1])/1000,rss,priv
res={}
for g in gifs:
    n=os.path.basename(g); res[n]={"sha256":hashlib.sha256(open(g,"rb").read()).hexdigest()}
    t=[subprocess.run(I[i]+[g,"info"],stdout=subprocess.PIPE).stdout.split() for i in I]
    print(n,"frames",len(t[0])-2,"size and delays","SAME" if all(q==t[0] for q in t) and t[0] else "DIFF",flush=True); res[n]["frames"]=len(t[0])-2; res[n]["info_same"]=all(q==t[0] for q in t)
    if "thumbs" in P:
        for i in I: open(f"{out}.{n}.{i}.thumbs","wb").write(subprocess.run(I[i]+[g,"thumbs","all"],stdout=subprocess.PIPE,stderr=subprocess.DEVNULL).stdout)
    for p in P:
        d={i:run(i,g,p,True)[0] for i in I}; res[n][p]={"all":d,"runs":[]}
        print(n,p,"SAME" if len(set(d.values()))==1 else "DIFF",{k:v[:12] for k,v in d.items()},flush=True)
for r in range(rounds):
    for g in gifs:
        n=os.path.basename(g)
        for p in P:
            o=list(I); o=o[r%len(o):]+o[:r%len(o)]
            res[n][p]["runs"].append({i:run(i,g,p) for i in o})
    json.dump(res,open(out,"w"))
med=lambda v:sorted(v)[len(v)//2]
for n,x in res.items():
    for p in P:
        for i in I:
            L=[r[i] for r in x[p]["runs"]]
            print(f"{n:12}{p:11}{i:6} sum {med([sum(a[1]) for a in L]):8.1f} ms  median {med([med(a[1]) for a in L]):7.1f}  max {med([max(a[1]) for a in L]):7.1f}  rss {med([a[3] for a in L])/2**20:.0f} MiB")
