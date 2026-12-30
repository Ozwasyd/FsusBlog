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
with isolated_stack(prefix='fsus_markdown_ab_', extra_env={'FSUSBLOG_IO_THREADS':'2','FSUSBLOG_WORK_THREADS':'8'}) as s:
    _,_,auth=s.ensure_admin(); art,_=s.ensure_articles()
    preview='/api/binary/author/preview'
    prose="# Technical article\n\n" + ("The design describes background processing and indexing. After a publication the reactor can continue receiving requests while the worker prepares the read snapshot. Readers can navigate immediately.\n" * 64)
    long="# Long article\n\n" + (("a"*1021+" *emphasis* "+"b"*259+"\n\n")*64)
    payloads={key:encode_aeds(240,json.dumps({'markdown':value}).encode()) for key,value in [('preview-prose',prose),('preview-long',long)]}
    def fingerprint():
        digest=hashlib.sha384()
        for key,body in payloads.items():
            st,hdr,_,raw=s.req('POST',preview,body,auth); assert st==200,(st,raw[:180])
            data=json.loads(decode_aeds(raw)[1]); assert '<h1' in data['html'] and len(data['toc'])==1 and not data['hasMath']
            anonymous=s.req('POST',preview,body,s.base_mut)
            assert anonymous[0] in (401,403),(anonymous[0],anonymous[3][:120])
            digest.update(key.encode()); digest.update(raw); digest.update(str(anonymous[0]).encode())
        return digest.hexdigest()
    expected=None
    requests=[Request(key,preview,method='POST',body=body,headers=auth) for key,body in payloads.items()]
    workload=requests
    if mode=='mixed':
        workload=[Request('rss','/feed/rss.xml'),Request('article',f'/api/binary/article/{art}.aeds'),Request('private-media','/api/v2/media/list.aeds',headers=auth)]*6+requests
    rps={'preview':40.,'mixed':200.}[mode]
    clk=os.sysconf('SC_CLK_TCK')
    def cpu(pid):
        raw=pathlib.Path(f'/proc/{pid}/stat').read_text().rsplit(')',1)[1].split();return (int(raw[11])+int(raw[12]))/clk
    for j,version in enumerate(order):
        s.server_bin=D/('server-base' if version=='A' else 'server-candidate');s.restart_server()
        fp=fingerprint(); expected=fp if expected is None else expected;assert fp==expected,(version,fp,expected)
        run(s.origin,workload,rps=rps,seconds=3,workers=8,backlog=32,timeout=5)
        pid=s.server.proc.pid; c=cpu(pid); result=run(s.origin,workload,rps=rps,seconds=seconds,workers=8,backlog=32,timeout=5); c=cpu(pid)-c
        assert fingerprint()==expected
        result.update(mode=mode,version=version,iteration=j,server_cpu_seconds=c,cpu_us_per_success=c*1e6/max(1,result['total']['ok']),parity=expected)
        print(json.dumps(result,sort_keys=True),flush=True)
