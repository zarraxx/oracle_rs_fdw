#!/usr/bin/env python3
"""Live cancellation tests against the dedicated PG/Oracle test services."""
import os
from pathlib import Path
import selectors
import socket
import subprocess
import sys
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
RESULTS = Path(os.environ.get('RESULT_DIR', ROOT / 'test-results/m4-cancel'))
RESULTS.mkdir(parents=True, exist_ok=True)
DB = f'oracle_rs_cancel_{os.getpid()}'
TABLE = f'RS_M4_CANCEL_{os.getpid()}'
HEAVY = 'SELECT COUNT(*) FROM ALL_OBJECTS a CROSS JOIN ALL_OBJECTS b CROSS JOIN ALL_OBJECTS c'


def psql(sql, db=DB, check=True):
    return subprocess.run(['psql', '-XAt', '-v', 'ON_ERROR_STOP=1', '-d', db],
                          input=sql, text=True, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, check=check, timeout=15).stdout


def checked_state():
    return r'''
\set cancelled_state :SQLSTATE
\set ON_ERROR_STOP on
RESET statement_timeout;
SELECT :'cancelled_state' = '57014' AND sid = :'before_sid' AS cancel_ok FROM remote_identity \gset
\if :cancel_ok
\echo PASS: SQLSTATE 57014 and same Oracle session
\else
SELECT 1/0;
\endif
SELECT count(*) = 1 AS original_ok FROM original_dual \gset
\if :original_ok
\else
SELECT 1/0;
\endif
'''


def run_sql(name, sql):
    (RESULTS / f'{name}.sql').write_text(sql)
    output = psql(sql)
    (RESULTS / f'{name}.log').write_text(output)
    return output


def external_cancel(terminate=False):
    name = 'terminate' if terminate else 'external'
    app = f'rs_cancel_{name}_{os.getpid()}'
    sql = f"SET application_name='{app}';\nSET statement_timeout='10s';\n"
    if not terminate:
        sql += r"SELECT sid AS before_sid FROM remote_identity \gset" + '\n'
        sql += f"SELECT oracle_rs_fdw_execute('oracle','CREATE TABLE {TABLE} (ID NUMBER PRIMARY KEY)');\n"
        sql += f"CREATE FOREIGN TABLE cancel_dml(id integer OPTIONS(key 'true')) SERVER oracle OPTIONS(table '{TABLE}');\n"
        sql += "BEGIN; INSERT INTO cancel_dml VALUES (1); SAVEPOINT kept; INSERT INTO cancel_dml VALUES (2);\n"
    for index in range(1 if terminate else 3):
        if index and not terminate:
            sql += "SET statement_timeout='10s';\n"
        sql += "\\set ON_ERROR_STOP off\n" + f"SELECT /* {app}_{index} */ * FROM remote_heavy;\n"
        if not terminate:
            sql += checked_state()
            if index == 0:
                # The failed statement aborts this savepoint. The psql checks
                # above need a healthy transaction, so rollback before them.
                sql = sql.replace(checked_state(), checked_state().replace("\\set ON_ERROR_STOP on", "ROLLBACK TO kept;\n\\set ON_ERROR_STOP on"), 1)
                sql += "COMMIT;\nSELECT count(*)=1 AND min(id)=1 AS dml_ok FROM cancel_dml \\gset\n\\if :dml_ok\n\\echo PASS: cancellation rollback to savepoint preserves earlier DML\n\\else\nSELECT 1/0;\n\\endif\n"
    if not terminate:
        sql += f"SELECT oracle_rs_fdw_execute('oracle','DROP TABLE {TABLE} PURGE');\n"
    (RESULTS / f'{name}.sql').write_text(sql)
    started = time.monotonic()
    proc = subprocess.Popen(['psql','-XAt','-v','ON_ERROR_STOP=1','-d',DB],
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    proc.stdin.write(sql)
    proc.stdin.close()
    try:
        for index in range(1 if terminate else 3):
            deadline = time.monotonic()+8
            while True:
                pid = psql(f"SELECT pid FROM pg_stat_activity WHERE application_name='{app}' AND state='active' AND query LIKE 'SELECT /* {app}_{index} */%' AND clock_timestamp()-query_start > interval '200 ms';", db='postgres').strip()
                if pid:
                    assert pid.isdigit()
                    fn = 'pg_terminate_backend' if terminate else 'pg_cancel_backend'
                    assert psql(f'SELECT {fn}({pid});', db='postgres').strip() == 't'
                    break
                if proc.poll() is not None or time.monotonic()>deadline:
                    raise AssertionError(f'{name}: remote query did not start')
                time.sleep(.03)
        proc.wait(timeout=5)
        output = proc.stdout.read()
        (RESULTS / f'{name}.log').write_text(output)
        if terminate:
            assert proc.returncode != 0 and 'terminating connection due to administrator command' in output, output
        else:
            assert proc.returncode == 0 and output.count('PASS: SQLSTATE')==3, output
        assert time.monotonic()-started < 8
        print(f'PASS: {name}, {time.monotonic()-started:.3f}s', flush=True)
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        if proc.stdout:
            remaining = proc.stdout.read()
            if remaining:
                with (RESULTS / f'{name}.log').open('a') as log:
                    log.write(remaining)


def blackhole_test(executable):
    """Forward login, then blackhole both directions after a tagged SQL request."""
    listener = socket.socket()
    listener.bind(('127.0.0.1',0))
    listener.listen(1)
    listener.settimeout(8)
    errors = []

    def proxy():
        try:
            with listener.accept()[0] as client, socket.create_connection(('127.0.0.1',21521), timeout=3) as server:
                selector = selectors.DefaultSelector()
                selector.register(client,selectors.EVENT_READ,server)
                selector.register(server,selectors.EVENT_READ,client)
                blocked = False
                while True:
                    ready = selector.select(5)
                    if not ready:
                        return
                    for key,_ in ready:
                        data=key.fileobj.recv(65536)
                        if not data:
                            return
                        if not blocked:
                            key.data.sendall(data)
                            if key.fileobj is client and b'rs_m4_blackhole' in data:
                                blocked=True
        except Exception as error:
            errors.append(error)

    worker=threading.Thread(target=proxy,daemon=True)
    worker.start()
    try:
        output=subprocess.check_output([str(executable),f'//127.0.0.1:{listener.getsockname()[1]}/FREEPDB1','1'],stderr=subprocess.STDOUT,text=True,timeout=8)
        (RESULTS/'blackhole-abi.log').write_text(output)
    finally:
        worker.join(timeout=3)
        listener.close()
    assert not errors, errors
    assert not worker.is_alive()
    print('PASS: blackholed network and bounded abort',flush=True)


def main():
    assert os.environ.get('PGHOST') and os.environ.get('PGPORT'), 'Source tests/oracle_fdw_baseline/env.sh first'
    subprocess.run(['createdb',DB],check=True)
    success=False
    try:
        setup=subprocess.check_output([sys.executable,str(ROOT/'dev/test-setup.py'),str(ROOT),'rust'],text=True)
        if os.environ.get('RUST_LOAD_FIRST'):
            setup = f"LOAD '{ROOT}/build/rust/oracle_rs_fdw';\n" + setup
        run_sql('setup',setup+f"\nCREATE FOREIGN TABLE remote_identity(sid text) SERVER oracle OPTIONS(table '(SELECT SYS_CONTEXT(''USERENV'',''SID'') SID FROM DUAL)');\nCREATE FOREIGN TABLE remote_heavy(n numeric) SERVER oracle OPTIONS(table '({HEAVY})');\n")
        if not os.environ.get('RUST_LOAD_FIRST'):
            run_sql('oci-first-connection', 'SELECT count(*) FROM original_dual;')
        sql=r"SELECT sid AS before_sid FROM remote_identity \gset"+'\n'
        for _ in range(3):
            sql += "SET statement_timeout='250ms';\n\\set ON_ERROR_STOP off\nSELECT * FROM remote_heavy;\n"+checked_state()
        output=run_sql('statement-timeout',sql)
        assert output.count('PASS: SQLSTATE')==3,output
        print('PASS: repeated statement_timeout with same Oracle session',flush=True)
        external_cancel()
        external_cancel(terminate=True)
        # A server call which cannot promptly process break must retire the
        # connection after the recovery budget. This also tests reconnect.
        fallback=r"SELECT sid AS before_sid FROM remote_identity \gset"+'\n'
        fallback+="SET statement_timeout='250ms';\n\\set ON_ERROR_STOP off\nSELECT oracle_rs_fdw_execute('oracle','BEGIN DBMS_SESSION.SLEEP(8); END;');\n\\set cancelled_state :SQLSTATE\n\\set ON_ERROR_STOP on\nRESET statement_timeout;\n"
        fallback+=r"SELECT :'cancelled_state'='57014' AND sid<>:'before_sid' AS ok FROM remote_identity \gset"+'\n\\if :ok\n\\echo PASS: recovery timeout discards connection and reconnects\n\\else\nSELECT 1/0;\n\\endif\n'
        started=time.monotonic()
        run_sql('recovery-timeout',fallback)
        assert time.monotonic()-started<5
        executable=RESULTS/'rsdk-cancel'
        subprocess.run([os.environ.get('CC','cc'),'-std=c11','-Wall','-Wextra','-Werror','-I'+str(ROOT/'include'),str(ROOT/'tests/rsdk-cancel.c'),str(ROOT/'sdk/target/release/liboracle_rs_fdw_sdk.a'),'-ldl','-lpthread','-lm','-o',str(executable)],check=True)
        output=subprocess.check_output([str(executable)],stderr=subprocess.STDOUT,text=True,timeout=10)
        (RESULTS/'cancel-abi.log').write_text(output)
        blackhole_test(executable)
        success=True
    finally:
        if success:
            subprocess.run(['dropdb',DB],check=True)
        else:
            print(f'FAILED: database {DB} retained; results: {RESULTS}',file=sys.stderr)
    print(f'PASS: active cancellation: {RESULTS}')

if __name__=='__main__':
    main()
