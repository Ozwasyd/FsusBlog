import os
import subprocess
import statistics
import pathlib
import json
root=pathlib.Path(os.environ["RUNNER_TEMP"])/"png333"
cpu=min(os.sched_getaffinity(0))
os.sched_setaffinity(0,{cpu})
print(f"CPU affinity: {cpu}; thread CPU clock; 10 A/A + 10 alternated AB/BA pairs per workload")
for v in ("base","candidate"):
    print("malicious allocation bytes/count",v,subprocess.check_output([str(root/(v+"-alloc")),"alloc-malicious"],text=True).strip())
for random,norm,side,height in [(0,0,128,128),(0,0,255,128),(0,0,255,129),(0,0,256,256),(0,0,1024,1024),
                                (1,0,128,128),(1,0,255,128),(1,0,255,129),(1,0,256,256),(1,0,1024,1024),
                                (0,1,128,128),(0,1,1024,1024),(1,1,128,128),(1,1,1024,1024)]:
    args=list(map(str,(random,norm,side,height)))
    al=[]
    for v in ("base","candidate"):
        al.append(subprocess.check_output([str(root/(v+"-alloc")),"alloc",*args],text=True).split())
    assert al[0][2]==al[1][2],"allocation fixture output checksum mismatch"
    print(json.dumps({"mode":"alloc","random":random,"normalize":norm,"side":side,"height":height,
                      "base_requested_bytes":int(al[0][0]),"candidate_requested_bytes":int(al[1][0]),
                      "base_new_calls":int(al[0][1]),"candidate_new_calls":int(al[1][1])}),flush=True)
    for mode in ("AA","AB"):
        rows=[]
        for pair in range(10):
            versions=("base","base" if mode=="AA" else "candidate")
            order=(0,1) if pair%2==0 else (1,0)
            results=[None,None]
            for i in order:
                out=subprocess.check_output([str(root/(versions[i]+"-native")),"bench",*args],text=True).split()
                results[i]=(float(out[0]),tuple(out[1:]))
            assert results[0][1]==results[1][1],"codec output checksum or repetitions mismatch"
            rows.append((results[0][0],results[1][0]))
        ratios=[b/a for a,b in rows]
        print(json.dumps({"mode":mode,"random":random,"normalize":norm,"side":side,"height":height,
                          "base_ns_per_pixel":statistics.median([a for a,b in rows]),
                          "second_ns_per_pixel":statistics.median([b for a,b in rows]),
                          "ratio_median":statistics.median(ratios),"ratio_min":min(ratios),"ratio_max":max(ratios),
                          "faster_pairs":sum(r<1 for r in ratios),"pairs":rows}),flush=True)
