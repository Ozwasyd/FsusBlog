import sys, pathlib, json, hashlib, io, os, zipfile
from tests.bench import bench_http_arrivals as arr
from tests.bench.bench_http_arrivals import Request, run
from tests.e2e.base import isolated_stack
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
N=300
with isolated_stack(prefix='fsus_zip_ab_', extra_env={'FSUSBLOG_IO_THREADS':'2','FSUSBLOG_WORK_THREADS':'8'}) as s:
    _,_,auth=s.ensure_admin(); art,_=s.ensure_articles()
    body="(SELECT string_agg(md5(n::text || ':' || j::text), '' ORDER BY j) FROM generate_series(1,128) j)" if mode=='random' else "repeat('Isolated Markdown fixture. Content and formatting are unchanged. ', 4) || n::text"
    query=f"""WITH rows AS (INSERT INTO public.article(owner_id,revision,title,body,deleted)
      SELECT (SELECT owner_id FROM public.article WHERE id={art}), 1, 'Zip fixture ' || n, {body},false
      FROM generate_series(1,{N-2}) n RETURNING id,revision,title,body)
      INSERT INTO public.article_revision(article_id,revision,title,body,happened_at)
      SELECT id,revision,title,body,now() FROM rows;"""
    s.sql(query)
    export='/api/binary/author/content/export'
    def fingerprint():
        st,hdr,_,raw=s.req('GET',export,headers=auth); assert st==200,(st,raw[:180]); assert hdr['content-type']=='application/zip'; assert 'no-store' in hdr['cache-control']; assert s.req('GET',export)[0]==401
        with zipfile.ZipFile(io.BytesIO(raw)) as z:
            assert z.testzip() is None
            m=json.loads(z.read('manifest.json')); assert len(m['articles'])==N and len(z.namelist())==N+1
            m.pop('exportedAtUtc'); dig=hashlib.sha384(json.dumps(m,sort_keys=True).encode())
            for a in m['articles']:
                dig.update(a['path'].encode()); dig.update(z.read(a['path']))
            return dig.hexdigest()
    expected=None
    workload=[Request('export',export,headers=auth)]
    if mode=='mixed':
        workload=[Request('rss','/feed/rss.xml'),Request('article',f'/api/binary/article/{art}.aeds'),Request('private-media','/api/v2/media/list.aeds',headers=auth)]*3+workload
    rps={'short':40.,'random':8.,'mixed':200.}[mode]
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
