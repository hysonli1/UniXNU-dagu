import struct, sys
d = open("/Users/mymac/Desktop/work/unixnu-dagu-3/inputs/stock.fdt","rb").read()
magic,total,off_struct,off_str,off_rsv,ver,lcv,bootcpu,sz_str,sz_struct = struct.unpack(">10I", d[:40])
print("magic=%x total=%d version=%d struct=%d strings=%d" % (magic,total,ver,sz_struct,sz_str))
def cstr(b,o):
    e=b.index(b"\0",o); return b[o:e].decode("utf8","replace"), e+1
pos=off_struct; path=[]; nodes={}
while True:
    tag=struct.unpack(">I",d[pos:pos+4])[0]; pos+=4
    if tag==1:
        name,pos=cstr(d,pos); pos=(pos+3)&~3; path.append(name); nodes["/"+"/".join(p for p in path if p)]={}
    elif tag==2:
        path.pop()
    elif tag==3:
        ln,no=struct.unpack(">II",d[pos:pos+8]); pos+=8; val=d[pos:pos+ln]; pos=(pos+ln+3)&~3
        pn,_=cstr(d,off_str+no); nodes["/"+"/".join(p for p in path if p)][pn]=val
    elif tag==9: break
def show(p, keys=None):
    n=nodes.get(p)
    if n is None: print("MISSING",p); return
    print("==",p)
    for k,v in n.items():
        if keys and k not in keys: continue
        if len(v)<=64 and v.endswith(b"\0") and all(32<=c<127 or c==0 for c in v): print("  %s = %r" % (k, v[:-1].decode()))
        else: print("  %s = %s" % (k, " ".join("%08x"%x for x in struct.unpack(">%dI"%(len(v)//4), v[:len(v)//4*4])[:24])))
print("#### root"); show("/",["model","compatible","qcom,msm-id","qcom,board-id","#address-cells","#size-cells"])
print("#### memory"); [show(p) for p in nodes if p.startswith("/memory") and p.count("/")==1]
print("#### reserved-memory"); [show(p) for p in nodes if p.startswith("/reserved-memory/") and p.count("/")==2]
print("#### cpus"); [show(p,["reg","compatible","capacity-dmips-mhz"]) for p in nodes if p.startswith("/cpus/cpu@")]
print("#### psci/timer/gic"); [show(p) for p in nodes if p in ("/psci","/timer") or "interrupt-controller" in nodes[p].get("compatible",b"").decode("utf8","ignore") or "arm,gic" in nodes[p].get("compatible",b"").decode("utf8","ignore")]
print("#### ufs"); [show(p,["compatible","reg","reg-names","interrupts","status"]) for p in nodes if "ufshc" in p or "ufsphy" in p or "ufs" in nodes[p].get("compatible",b"").decode("utf8","ignore")]
print("#### counts: nodes=%d" % len(nodes))
