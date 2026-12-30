import sys,pathlib,json,hashlib,os,subprocess,time,math
from tests.e2e.base import isolated_stack
from tests.bench.bench_http_protocols import curl_options,fetch
D=pathlib.Path(sys.argv[1]); seconds=float(sys.argv[2]); order=sys.argv[3]
clk=os.sysconf('SC_CLK_TCK')
def cpu(pid):
    raw=pathlib.Path(f'/proc/{pid}/stat').read_text().rsplit(')',1)[1].split()
    return (int(raw[11])+int(raw[12]))/clk
def task_cpu(pid):
    result={}
    for path in pathlib.Path(f'/proc/{pid}/task').iterdir():
        try:
            result[int(path.name)]=int((path/'schedstat').read_text().split()[0])
        except FileNotFoundError:
            continue
    return result
def pctl(vals,q):return vals[min(len(vals)-1,math.ceil(len(vals)*q)-1)]
with isolated_stack(prefix='fsus_huffman_ab_',extra_env={'FSUSBLOG_IO_THREADS':'2','FSUSBLOG_WORK_THREADS':'8'}) as s:
    art,_=s.ensure_articles()
    urls=[s.origin+f'/api/binary/article/{art}.aeds',s.origin+'/feed/rss.xml']
    expected=None
    for j,version in enumerate(order):
        s.server_bin=D/('server-base' if version=='A' else 'server-candidate')
        s.restart_server()
        payloads=[fetch('curl','2',url) for url in urls]
        fingerprint=[hashlib.sha384(p).hexdigest() for p in payloads]
        expected=fingerprint if expected is None else expected
        assert fingerprint==expected,(version,fingerprint,expected)
        sizes={url:len(p) for url,p in zip(urls,payloads)}
        command=curl_options('curl','2')+['--parallel','--parallel-max','8','--write-out','%{http_version} %{http_code} %{size_download} %{time_total} %{url_effective}\\n']
        for i in range(128):command+=['--url',urls[i%2],'--output','/dev/null']
        def batch():
            result=subprocess.run(command,capture_output=True,text=True,timeout=30)
            if result.returncode!=0:raise RuntimeError(result.stderr[:500])
            rows=[line.split() for line in result.stdout.splitlines()]
            assert len(rows)==128 and all(len(row)==5 and row[0]=='2' and row[1]=='200' and int(row[2])==sizes[row[4]] for row in rows),rows[:4]
            return [(float(row[3])*1000,row[4]) for row in rows]
        # Keep the existing 400/s per-IP admission limit intact. Pace 128
        # parallel requests at 200/s on average, with no catch-up bursts.
        period=128/200.
        def paced_batch():
            begins=time.perf_counter()
            rows=batch()
            time.sleep(max(0.,begins+period-time.perf_counter()))
            return rows
        for _ in range(3):paced_batch()
        c0=cpu(s.server.proc.pid); t0=task_cpu(s.server.proc.pid); start=time.perf_counter();samples=[]
        for _ in range(4096):
            samples.extend(paced_batch())
            if time.perf_counter()-start>=seconds:break
        wall=time.perf_counter()-start; used=cpu(s.server.proc.pid)-c0; t1=task_cpu(s.server.proc.pid)
        stable_tasks=t0.keys()==t1.keys()
        precise_ns=sum(t1[k]-t0[k] for k in t0) if stable_tasks else None
        assert stable_tasks and precise_ns is not None and precise_ns>0, (t0,t1)
        assert wall>=seconds
        assert [hashlib.sha384(fetch('curl','2',url)).hexdigest() for url in urls]==expected
        def stats(rows):
            vals=sorted(v for v,_ in rows)
            return dict(ok=len(vals),p50=pctl(vals,.5),p95=pctl(vals,.95),p99=pctl(vals,.99),p999=pctl(vals,.999),max=vals[-1])
        print(json.dumps(dict(version=version,iteration=j,mode='h2-paced-batches',target_rps=200,seconds=wall,rps=len(samples)/wall,cpu_us_per_success=used*1e6/len(samples),precise_cpu_us_per_success=precise_ns/1000/len(samples),thread_count=len(t0),ok=len(samples),errors=0,latency=stats(samples),by_url={url:stats([row for row in samples if row[1]==url]) for url in urls},parity=expected)),flush=True)
