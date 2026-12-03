import subprocess,time,sys,re,os,glob
import lz4.block, zstandard, brotli, zlib
files=sorted(glob.glob('' + (sys.argv[1] if len(sys.argv)>1 else 'corpus') + '/*'))
def t(f,reps=3):
    best=1e9
    for _ in range(reps):
        s=time.perf_counter(); r=f(); best=min(best,time.perf_counter()-s)
    return r,best
print("%-14s %-12s %7s %9s %9s"%("file","codec","ratio%","comp MB/s","dec MB/s"))
for p in files:
    d=open(p,'rb').read(); mb=len(d)/1e6; name=os.path.basename(p)
    rows=[]
    for lvl in (1,2):
        out=subprocess.run(['build/amdcf','bench','-l',str(lvl),'-j','1','-r','3',p],capture_output=True,text=True).stdout
        m=re.search(r'-> (\d+) B',out); c=float(re.search(r'compress   \(container, -j 1\):\s+(\d+)',out).group(1)); dd=float(re.search(r'checksum verified\):\s+(\d+)',out).group(1))
        rows.append(("amdcf-%d"%lvl,int(m.group(1)),c,dd))
    def mk(name,comp,dec):
        z,ct=t(lambda:comp(d)); _,dt=t(lambda:dec(z)); assert dec(z)==d
        rows.append((name,len(z),mb/ct,mb/dt))
    mk("lz4-1",lambda x:lz4.block.compress(x,mode='fast',acceleration=1,store_size=True),lz4.block.decompress)
    mk("lz4hc-9",lambda x:lz4.block.compress(x,mode='high_compression',compression=9,store_size=True),lz4.block.decompress)
    for L in (1,3):
        c=zstandard.ZstdCompressor(level=L); dc=zstandard.ZstdDecompressor()
        mk("zstd-%d"%L,c.compress,dc.decompress)
    mk("zlib-1",lambda x:zlib.compress(x,1),zlib.decompress)
    mk("brotli-1",lambda x:brotli.compress(x,quality=1),brotli.decompress)
    for r in rows: print("%-14s %-12s %7.2f %9.0f %9.0f"%(name,r[0],100*r[1]/len(d),r[2],r[3]))
