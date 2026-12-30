import pathlib
import statistics
import sys

out=pathlib.Path(sys.argv[1])
def load(name):
    values={}
    for line in (out/name).read_text().splitlines():
        codec, size, invalid, ns=line.split()
        values[(codec,int(size),int(invalid))]=float(ns)
    return values
med=statistics.median
cases={}
for rnd in range(1,7):
    a0,a1,b1,b2,a2=(load(f"{rnd}-{suffix}.tsv") for suffix in ("a0","a1","b1","b2","a2"))
    for key in a0:
        x=cases.setdefault(key, {"aa":[], "baseline":[], "candidate":[], "ratios":[]})
        x["aa"].append(abs(a0[key]-a1[key])/med([a0[key],a1[key]]))
        a=med([a1[key],a2[key]])
        b=med([b1[key],b2[key]])
        x["baseline"].append(a);x["candidate"].append(b);x["ratios"].append(b/a)
print("Codec / bytes / scenario [0=valid 1=early-invalid 2=late-invalid] / baseline ns / candidate ns / paired ratio / AA relative noise")
warnings=[]
for key,x in sorted(cases.items()):
    a,b,ratio,aa=map(med,(x["baseline"],x["candidate"],x["ratios"],x["aa"]))
    print(*key, f"{a:.3f}",f"{b:.3f}",f"{ratio:.3f}",f"{aa:.3f}")
    codec,size,invalid=key
    if size>=43 and invalid==0 and ratio>=0.80:
        warnings.append((key,"targeted valid-input gain below 20%"))
    if (size<16 or invalid==1) and b-a>max(0.75,a*0.10,2*aa*a):
        warnings.append((key,"control regression exceeds 0.75 ns, 10%, and twice AA noise"))
print("REVIEW",warnings if warnings else "No screening warnings")
# Disclose noisy regression warnings; acceptance is not an automated merge authorization.
if warnings:
    sys.exit(1)
