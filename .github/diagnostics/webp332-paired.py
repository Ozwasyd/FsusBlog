import os
import subprocess
import statistics
import pathlib
import json
root = pathlib.Path(os.environ["RUNNER_TEMP"]) / "webp332"
cpu = min(os.sched_getaffinity(0))
os.sched_setaffinity(0, {cpu})
print(f"CPU affinity: {cpu}; thread CPU clock; 12 AB/BA pairs and 12 A/A pairs; each process warms four operations")
workloads = [(0,0,16),(0,0,128),(0,0,1024),(1,0,128),(1,0,1024),
             (0,1,128),(0,1,1024),(1,1,128),(1,1,1024)]
for alpha,norm,side in workloads:
    for mode in ("AA","AB"):
        rows=[]
        for pair in range(12):
            versions = ("base","base" if mode=="AA" else "candidate")
            order = (0,1) if pair%2==0 else (1,0)
            results = [None,None]
            for i in order:
                out=subprocess.check_output([str(root/versions[i]),str(alpha),str(norm),str(side)],text=True).split()
                results[i]=(float(out[0]),tuple(out[1:]))
            assert results[0][1]==results[1][1], "output checksum/repetitions mismatch"
            rows.append((results[0][0],results[1][0]))
        ratios=[b/a for a,b in rows]
        summary={"mode":mode,"alpha":alpha,"normalize":norm,"side":side,
                 "base_ns_per_pixel":statistics.median([a for a,b in rows]),
                 "second_ns_per_pixel":statistics.median([b for a,b in rows]),
                 "ratio_median":statistics.median(ratios),"ratio_min":min(ratios),"ratio_max":max(ratios),
                 "faster_pairs":sum(r<1 for r in ratios),"pairs":rows}
        print(json.dumps(summary),flush=True)
