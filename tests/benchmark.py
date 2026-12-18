"""Self-contained loopback benchmark. Never accepts an existing server or database."""
import argparse
from collections import Counter
from contextlib import contextmanager
import json
import math
import os
from pathlib import Path
import secrets
import selectors
import socket
import subprocess as sp
import tempfile

TABLE = 'lite_perf_dashboard.server_performance'
SOURCE = Path(__file__).resolve().parents[1]


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


@contextmanager
def service(args, output):
    proc = sp.Popen(args, stdout=output, stderr=None if output == sp.PIPE else sp.STDOUT, text=True)
    try:
        yield proc
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=25)
            except sp.TimeoutExpired:
                proc.kill()
                proc.wait()
        require(proc.returncode == 0, f'{args[0]} exited with {proc.returncode}')


@contextmanager
def isolated(build, *, pool_size=None, pool_wait_ms=250, diagnostics=None, stmt_cache=None):
    require(os.getuid() != 0, 'Run as an ordinary user, not root')
    with tempfile.TemporaryDirectory(prefix='lite-bench-', dir='/tmp') as temp:
        root = Path(temp)
        data = root / 'data'
        data.mkdir()
        sock = root / 'db.sock'
        server = ['/usr/sbin/mysqld', '--no-defaults', f'--datadir={data}', f'--socket={sock}',
                  f'--pid-file={root}/db.pid', f'--tmpdir={root}', '--skip-networking', '--mysqlx=0',
                  '--skip-log-bin', '--innodb-buffer-pool-size=64M', '--performance-schema=OFF',
                  '--secure-file-priv=NULL', '--innodb-flush-log-at-trx-commit=1']
        env = dict(os.environ, MYSQL_TEST_LOGIN_FILE=str(root / 'no-login.cnf'))
        opts = ['--no-defaults', '--protocol=SOCKET', f'--socket={sock}', '-uroot']

        def sql(statement):
            return sp.run(['mysql', *opts, '-BN'], input=statement, text=True, stdout=sp.PIPE,
                          env=env, timeout=15, check=True).stdout.strip()

        sp.run([*server, '--initialize-insecure'], check=True, timeout=60, stdout=sp.DEVNULL, stderr=sp.DEVNULL)
        with service(server, sp.DEVNULL) as db:
            sp.run(['mysqladmin', *opts, '--wait=12', 'ping'], check=True, timeout=25, env=env, capture_output=True)
            identity = sql('SELECT @@socket,@@datadir,@@skip_networking,@@innodb_flush_log_at_trx_commit')
            require(identity == f'{sock}\t{data}/\t1\t1' and db.poll() is None, 'Wrong MySQL instance')
            sql((SOURCE / 'sql/init.sql').read_text())
            password = secrets.token_hex(24)
            sql(f"CREATE USER 'lite_bench'@'localhost' IDENTIFIED BY '{password}'; "
                f"GRANT SELECT,INSERT ON {TABLE} TO 'lite_bench'@'localhost'")
            key = root / 'password'
            key.write_text(password)
            key.chmod(0o600)
            with socket.socket() as probe:
                probe.bind(('127.0.0.1', 0))
                port = probe.getsockname()[1]
            require(port not in (50051, 50052, 50053), 'Reserved port, rerun benchmark')
            conf = root / 'manager.conf'
            conf.write_text(f'listen=127.0.0.1:{port}\ndb_socket={sock}\ndb_user=lite_bench\ndb_password_file={key}\n')
            if pool_size is not None:
                with conf.open('a') as settings:
                    settings.write(f'db_pool_size={pool_size}\ndb_pool_wait_ms={pool_wait_ms}\n')
            if stmt_cache is not None:
                with conf.open('a') as settings:
                    settings.write(f'db_stmt_cache={int(stmt_cache)}\n')
            if diagnostics is not None:
                diagnostics.update(mysql=sql('SELECT VERSION()'), datadir_checked=True,
                                   threads=sql('SELECT @@thread_cache_size,@@max_connections'),
                                   settings=sql('SELECT @@innodb_buffer_pool_size,@@innodb_flush_log_at_trx_commit,@@log_bin,@@performance_schema'))
            client = root / 'client.conf'
            client.write_text(f'endpoint=127.0.0.1:{port}\ndeadline_ms=2000\n')
            with service([build / 'lite_manager', conf], sp.PIPE) as mgr:
                with selectors.DefaultSelector() as sel:
                    sel.register(mgr.stdout, selectors.EVENT_READ)
                    require(sel.select(10) and mgr.stdout.readline().strip() == f'READY port={port}', 'Manager failed')
                yield client, sql, mgr


def measure(build, client, sql, mgr, concurrency, total):
    require(mgr.poll() is None, 'Manager exited')
    lines = sp.check_output([build / 'push_bench', client, str(concurrency), str(total)],
                            text=True, timeout=120).splitlines()
    result = verify(lines, sql, concurrency, total)
    print(json.dumps(result), flush=True)


def verify(lines, sql, concurrency, total):
    seconds = float(lines[0])
    expected, latency, codes, sizes = set(), [], Counter(), set()
    for line in lines[1:]:
        host, sample, row, ms, size, code = line.split('\t')
        codes[code] += 1
        if code == '0':
            expected.add((host, sample, row))
            latency.append(float(ms))
            sizes.add(int(size))
    rows = sql(f"SELECT host_id,sample_id,id FROM {TABLE} WHERE host_id LIKE 'bench-{concurrency}-%' "
               "AND OCTET_LENGTH(procfs_wire)>0").splitlines()
    actual = {tuple(line.split('\t')) for line in rows}
    latency.sort()

    def pct(p):
        return round(latency[math.ceil(p * len(latency)) - 1], 3) if latency else None

    ok = len(latency)
    result = dict(concurrency=concurrency, requests=total, ack=ok, rows=len(rows), codes=dict(codes),
                  exact=actual == expected and len(actual) == ok, seconds=round(seconds, 5),
                  qps=round(ok / seconds, 2), p50_ms=pct(.50), p95_ms=pct(.95), p99_ms=pct(.99),
                  max_ms=pct(1), sample_bytes=sorted(sizes))
    require(result['exact'] and ok == total and len(lines) == total + 1, f'RPC or SQL mismatch: {result}')
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', type=Path)
    parser.add_argument('requests', type=int, nargs='?', default=1200)
    args = parser.parse_args()
    build = args.build.resolve()
    require(16 <= args.requests <= 20000 and args.requests % 16 == 0, 'Use a multiple of 16 in [16, 20000]')
    require(all((build / name).is_file() for name in ('push_bench', 'lite_manager')), 'Build with LITE_BUILD_BENCHMARK=ON')
    with isolated(build) as (client, sql, mgr):
        for n in (1, 2, 4, 8, 16):
            measure(build, client, sql, mgr, n, args.requests)
        count = int(sql(f'SELECT COUNT(*) FROM {TABLE}'))
        require(count == 5 * (args.requests + 32), 'Unexpected database row count')
    print(json.dumps(dict(verified_rows=count, warmup_rows=160, stopped=True)))


if __name__ == '__main__':
    main()
