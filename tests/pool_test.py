"""Integration test against benchmark.py's disposable, network-disabled MySQL only."""
import json
import os
from pathlib import Path
import subprocess as sp
import sys
import time
from benchmark import isolated, require, TABLE
from pool_compare import stats, line


def main(build):
    with isolated(build, pool_size=1, pool_wait_ms=120, stmt_cache=True) as (client, sql, mgr):
        def query():
            return sp.run([build/'lite_query', 'latest', '--host', 'single', '--config', client, '--json'],
                          text=True, capture_output=True, timeout=5)

        def probe(host):
            sp.run([build/'rpc_probe', client, host, 'ordering'], timeout=12, check=True, stdout=sp.DEVNULL)

        def sessions():
            return sql("SELECT ID FROM INFORMATION_SCHEMA.PROCESSLIST WHERE USER='lite_bench'").splitlines()

        require(not sessions(), 'Expected lazy start')
        def live_statements():
            return int(sql("SHOW GLOBAL STATUS LIKE 'Prepared_stmt_count'").split()[1])

        sp.run([build/'replay_test', client, 's', 'rebind'], check=True, timeout=20)
        snap = stats(mgr)
        require(snap['stmt_prepared'] == 1 and snap['stmt_hits'] == 31 and live_statements() == 1,
                'Expected one cached INSERT across replays and queries')
        lengths = sql(f'SELECT IFNULL(OCTET_LENGTH(procfs_wire),-1) FROM {TABLE} ORDER BY id').splitlines()
        require(len(lengths) == 16 and all(int(v) == -1 if i%4 == 0 else int(v) > 65535 if i%4 == 1
                else int(v) == 0 if i%4 == 2 else 0 < int(v) < 100 for i,v in enumerate(lengths)),
                'NULL/empty/large/small BLOB mismatch')
        probe('single')
        original = json.loads(query().stdout)
        ids = sessions()
        require(len(ids)==1 and ids[0].isdigit(), 'Expected one idle session')
        sql('KILL CONNECTION '+ids[0])
        require(json.loads(query().stdout)==original and stats(mgr)['stale']==1, 'Stale connection not replaced')
        require(len(sessions())==1 and sessions()!=ids, 'Session ID did not change')
        require(live_statements() == 0, 'Stale INSERT was retained')
        prepared = stats(mgr)['stmt_prepared']
        sp.run([build/'replay_test', client, 'single', 'repeat'], check=True, timeout=10)
        require(stats(mgr)['stmt_prepared'] == prepared+1 and live_statements() == 1, 'No fresh INSERT')
        conf = client.parent/'manager.conf'
        socket = client.parent/'db.sock'
        for bad in ('db_pool_size=129','db_pool_size=-1','db_pool_wait_ms=0','db_pool_wait_ms=5001',
                    'db_stmt_cache=2', 'db_stmt_cache=-1'):
            invalid = client.parent/'invalid.conf'
            key = bad.split('=')[0]
            text = [x for x in conf.read_text().splitlines() if not x.startswith(key+'=')]
            invalid.write_text('\n'.join(text+[bad])+'\n')
            result = sp.run([build/'lite_manager',invalid],capture_output=True,text=True,timeout=4)
            require(result.returncode==2 and 'invalid '+key in result.stderr, 'Accepted invalid setting')
        # Hold a read lock in a private admin session so a real Push occupies the only slot.
        args=['mysql','--no-defaults','--protocol=SOCKET',f'--socket={socket}','-uroot','-BN','--unbuffered']
        env=dict(os.environ,MYSQL_TEST_LOGIN_FILE=str(client.parent/'no-login.cnf'))
        worker_conf=client.parent/'worker.conf'
        worker_conf.write_text(client.read_text().splitlines()[0]+'\nhost_id=blocked\ninterval_ms=1500\ndeadline_ms=1300\ncount=1\nmax_attempts=1\n')
        with sp.Popen(args,env=env,text=True,stdin=sp.PIPE,stdout=sp.PIPE) as locker:
            locker.stdin.write(f'LOCK TABLES {TABLE} READ; SELECT 1;\n'); locker.stdin.flush()
            require(line(locker)=='1', 'No lock')
            with sp.Popen([build/'lite_worker',worker_conf],text=True,stdout=sp.PIPE) as proc:
                try:
                    require(json.loads(line(proc))['event']=='warmup','Worker not started')
                    until=time.monotonic()+3
                    while time.monotonic()<until:
                        if sql("SELECT COUNT(*) FROM INFORMATION_SCHEMA.PROCESSLIST WHERE USER='lite_bench' AND STATE LIKE 'Waiting%'")=='1':
                            break
                        time.sleep(.04)
                    else:
                        raise RuntimeError('Did not observe blocked insert')
                    refused=query()
                    require(refused.returncode==1 and 'grpc_code=14' in refused.stderr, 'Queue timeout not reported')
                    snap=stats(mgr)
                    require(snap['open']==1 and snap['idle']==0 and snap['timeouts']==1, 'Pool cap not enforced')
                finally:
                    locker.communicate('UNLOCK TABLES;\n',timeout=5)
                out,_=proc.communicate(timeout=5)
                require(proc.returncode==0 and json.loads(out)['ok'], 'Blocked writer did not recover')
        require(json.loads(query().stdout)==original, 'Query did not recover')
        require(sql(f"SELECT COUNT(*) FROM {TABLE} WHERE host_id='blocked'")=='1', 'Blocked write duplicated')
        sql("ALTER USER 'lite_bench'@'localhost' ACCOUNT LOCK")
        try:
            sql('KILL CONNECTION '+sessions()[0])
            require('grpc_code=14' in query().stderr and stats(mgr)['open']==0, 'Failed connect leaked slot')
        finally:
            sql("ALTER USER 'lite_bench'@'localhost' ACCOUNT UNLOCK")
        require(json.loads(query().stdout)==original and stats(mgr)['idle']==1,'Failed to recover after outage')
        sp.run([build/'replay_test',client,'poolrace'],check=True,timeout=15)
        require(stats(mgr)['open']==1 and len(sessions())==1, 'Pool exceeded cap')
        sp.run([build/'replay_test', client, 'single', 'repeat'], check=True, timeout=10)
        require(live_statements() == 1, 'Expected one retained INSERT before shutdown')
        mgr.terminate()
        require(mgr.wait(timeout=10) == 0 and live_statements() == 0 and not sessions(), 'Shutdown leak')
    print('PASS lazy start, config, stale, cap=1, queue timeout, unlock, failed connect, recovery, replay, shutdown')


if __name__=='__main__':
    main(Path(sys.argv[1]).resolve())
