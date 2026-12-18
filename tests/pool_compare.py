"""Matched A/B comparison; no endpoint or external database is accepted."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import selectors
import signal
import subprocess as sp
import time
from benchmark import isolated, require, verify, TABLE

FIELDS = ('size acquired created reused stale waits timeouts acquire_ns connect_ns release_ns '
          'stmt_prepared stmt_hits stmt_setup_ns open idle').split()
LEVELS = (1, 2, 4, 8, 16)


def line(proc):
    with selectors.DefaultSelector() as sel:
        sel.register(proc.stdout, selectors.EVENT_READ)
        require(sel.select(15), 'No benchmark response')
    return proc.stdout.readline().strip()


def stats(mgr):
    # Only built with LITE_BUILD_BENCHMARK. Read at an idle barrier, never per request.
    mgr.send_signal(signal.SIGUSR1)
    msg = line(mgr).split()
    require(msg and msg[0] == 'POOL' and len(msg) == len(FIELDS)+1, f'Bad snapshot: {msg}')
    return dict(zip(FIELDS, map(int, msg[1:])))


def counters(sql):
    names = ('Connections', 'Com_stmt_prepare', 'Com_stmt_execute', 'Com_stmt_close',
             'Com_stmt_reprepare', 'Prepared_stmt_count')
    rows = sql(f'SHOW GLOBAL STATUS WHERE Variable_name IN {names}').splitlines()
    values = {name: int(value) for name, value in (row.split() for row in rows)}
    require(set(values) == set(names), 'Missing MySQL counters')
    return values


def measure(build, client, sql, mgr, size, n, total, cache):
    env = dict(os.environ, LITE_BENCH_BARRIER='1')
    with sp.Popen([build/'push_bench', client, str(n), str(total)], stdin=sp.PIPE, stdout=sp.PIPE,
                  env=env, text=True) as proc:
        try:
            require(line(proc) == 'WARM', 'Warmup failed')
            before = stats(mgr)
            start = counters(sql)
            output, _ = proc.communicate('G', timeout=120)
            require(proc.returncode == 0, 'Benchmark client failed')
            end = counters(sql)
            first, last = start['Connections'], end['Connections']
            after = stats(mgr)
        finally:
            if proc.poll() is None:
                proc.kill()
    result = verify(output.splitlines(), sql, n, total)
    diff = {k: after[k]-before[k] for k in FIELDS[1:-2]}
    # The final SHOW opens exactly one admin connection; the first SHOW is in the baseline.
    require(before['size'] == after['size'] == size and after['idle'] == after['open'] <= size,
            'Incorrect pool capacity or leak')
    require(diff['acquired'] == total == diff['created'] + diff['reused'] and
            diff['created'] == last-first-1 and not diff['stale'] and not diff['timeouts'], 'Counter mismatch')
    require(diff['created'] == (after['open']-before['open'] if size else total), 'Unexpected connection churn')
    stmt = {k: end[k]-start[k] for k in start if k.startswith('Com_stmt_')}
    expected = diff['created'] if cache else total
    require(stmt['Com_stmt_execute'] == total == diff['stmt_prepared'] + diff['stmt_hits'] and
            stmt['Com_stmt_prepare'] == diff['stmt_prepared'] == expected and
            stmt['Com_stmt_close'] == (0 if cache else total) and not stmt['Com_stmt_reprepare'],
            f'Unexpected INSERT counters: {stmt}, {diff}')
    for snap, status in ((before, start), (after, end)):
        require(status['Prepared_stmt_count'] == (snap['open'] if cache else 0), 'Statement count mismatch')
    result.update(diff, pool=size, mysql_delta=last-first, mysql_app=last-first-1,
                  mysql_stmt=stmt, stmt_cache=cache, stmt_setup_us=round(diff['stmt_setup_ns']/total/1000, 6),
                  stmt_live_start=start['Prepared_stmt_count'], stmt_live_end=end['Prepared_stmt_count'],
                  open_start=before['open'], open_end=after['open'], cumulative_created=after['created'],
                  acquire_us=round(diff['acquire_ns']/total/1000, 4),
                  release_us=round(diff['release_ns']/total/1000, 4),
                  connection_us=round((diff['acquire_ns']+diff['release_ns'])/total/1000, 4),
                  connect_us=round(diff['connect_ns']/diff['created']/1000, 4) if diff['created'] else None)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', type=Path)
    parser.add_argument('--statement', action='store_true', help='Fix pool size at 16; vary INSERT reuse only')
    parser.add_argument('--requests', type=int, default=4800)
    parser.add_argument('--pairs', type=int, default=4, choices=range(1, 9))
    args = parser.parse_args()
    build = args.build.resolve()
    total = args.requests
    require(16 <= total <= 20000 and total % 16 == 0, 'Invalid requests per level')
    hashes = {name: hashlib.sha256((build/name).read_bytes()).hexdigest() for name in ('lite_manager','push_bench')}
    for pair in range(1, args.pairs+1):
        for order, enabled in enumerate((False, True) if pair % 2 else (True, False), 1):
            size = 16 if args.statement or enabled else 0
            cache = args.statement and enabled
            meta = dict(pair=pair, order=order, pool=size, stmt_cache=cache, pool_wait_ms=250,
                        hashes=hashes, load=os.getloadavg(), start=time.time())
            with isolated(build, pool_size=size, stmt_cache=cache, diagnostics=meta) as (client, sql, mgr):
                initial = counters(sql)
                results = [measure(build, client, sql, mgr, size, n, total, cache) for n in LEVELS]
                final = counters(sql)
                meta['with_warmup'] = {k: final[k]-initial[k] for k in initial if k.startswith('Com_stmt_')}
                count = int(sql(f'SELECT COUNT(*) FROM {TABLE}'))
                require(count == len(LEVELS)*(total+32), 'Unexpected rows')
                require(meta['with_warmup'] == dict(Com_stmt_prepare=results[-1]['open_end'] if cache else count,
                        Com_stmt_execute=count, Com_stmt_close=0 if cache else count, Com_stmt_reprepare=0),
                        'MySQL counters including warmup disagree')
                require(results[-1]['cumulative_created'] == (results[-1]['open_end'] if size else count),
                        'Warmup count mismatch')
            print(json.dumps(dict(meta=meta, results=results, rows=count, stopped=True, end=time.time())), flush=True)


if __name__ == '__main__':
    main()
