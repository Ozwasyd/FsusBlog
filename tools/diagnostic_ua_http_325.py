import sys, pathlib, json, hashlib, os
from tests.bench import bench_http_arrivals as arr
from tests.bench.bench_http_arrivals import Request, run
from tests.e2e.base import isolated_stack
from tests.support.aeds_client import encode_aeds, decode_aeds
_orig=arr.summarize
def extended(rows,scheduled,wall):
    out=_orig(rows,scheduled,wall)
    for group,record in [(rows,out["total"])]+[(list(r for r in rows if r.kind==kind),v) for kind,v in out["by_kind"].items()]:
        for field in ("latency_ms","queue_ms","service_ms"):
            vals=sorted(getattr(r,field) for r in group if r.outcome=="ok")
            record[field].update(p999=arr.percentile(vals,.999),max=(round(vals[-1],3) if vals else None))
    return out
arr.summarize=extended
D=pathlib.Path(sys.argv[1]); mode=sys.argv[2]; seconds=float(sys.argv[3]); order=sys.argv[4]
agents=[
 "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 Chrome/131.0.0.0 Safari/537.36",
 "Mozilla/5.0 (iPhone; CPU iPhone OS 18_0 like Mac OS X) AppleWebKit/605.1.15 Version/18.0 Mobile/15E148 Safari/604.1",
 "Mozilla/5.0 (Linux; Android 14; Pixel 8) AppleWebKit/537.36 Chrome/131.0.0.0 Mobile Safari/537.36",
 "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 Chrome/131.0.0.0 Safari/537.36 Edg/131.0.0.0",
 "Mozilla/5.0 (X11; Linux x86_64; rv:126.0) Gecko/20100101 Firefox/126.0",
 "Mozilla/5.0 (compatible; Googlebot/2.1; +http://www.google.com/bot.html)",
 "NetNewsWire (RSS Reader; https://netnewswire.com/)", "curl/8.8.0"]
with isolated_stack(prefix='fsus_ua_ab_', extra_env={'FSUSBLOG_IO_THREADS':'2','FSUSBLOG_WORK_THREADS':'8'}) as s:
    s.ensure_admin(); art,_=s.ensure_articles()
    paths=[('article',f'/article/{art}'),('rss','/feed/rss.xml')]
    assert s.env['FSUSBLOG_SITE_TRAFFIC_COLLECT']=='1'
    def fingerprint():
        digest=hashlib.sha384()
        for kind,path in paths:
            for ua in agents:
                st,_,_,raw=s.req('GET',path,headers={'User-Agent':ua})
                assert st==200 and raw,(kind,st,raw[:180])
                digest.update(kind.encode()); digest.update(str(st).encode())
                if kind=='rss': digest.update(raw)
        return digest.hexdigest()
    expected=None
    selected=agents[:1] if mode=='hot' else agents
    workload=[Request(kind,path,headers={'User-Agent':ua}) for ua in selected for kind,path in paths]
    rps=200.
    clk=os.sysconf('SC_CLK_TCK')
    def cpu(pid):
        raw=pathlib.Path(f'/proc/{pid}/stat').read_text().rsplit(')',1)[1].split();return (int(raw[11])+int(raw[12]))/clk
    for j,version in enumerate(order):
        s.server_bin=D/('server-base' if version=='A' else 'server-candidate');s.restart_server()
        fp=fingerprint(); expected=fp if expected is None else expected;assert fp==expected,(version,fp,expected)
        run(s.origin,workload,rps=rps,seconds=3,workers=8,backlog=32,timeout=5)
        pid=s.server.proc.pid; c=cpu(pid); result=run(s.origin,workload,rps=rps,seconds=seconds,workers=8,backlog=32,timeout=5); c=cpu(pid)-c
        assert fingerprint()==expected
        result.update(mode=mode,version=version,iteration=j,server_cpu_seconds=c,cpu_us_per_success=c*1e6/max(1,result['total']['ok']),parity=expected,traffic_collect=True)
        print(json.dumps(result,sort_keys=True),flush=True)
