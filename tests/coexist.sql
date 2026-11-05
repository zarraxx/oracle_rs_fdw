\set ON_ERROR_STOP on
SET client_min_messages = warning;

-- One psql connection per invocation: both libraries live in the same backend.
\if :rs_first
CREATE EXTENSION oracle_rs_fdw;
CREATE EXTENSION oracle_fdw;
SELECT oracle_rs_fdw_diag();
SELECT oracle_diag();
\else
CREATE EXTENSION oracle_fdw;
CREATE EXTENSION oracle_rs_fdw;
SELECT oracle_diag();
SELECT oracle_rs_fdw_diag();
\endif

CREATE FUNCTION pg_temp.expect(ok boolean, label text) RETURNS void
LANGUAGE plpgsql AS $$BEGIN
    IF ok IS DISTINCT FROM true THEN
        RAISE EXCEPTION 'coexist assertion failed: %', label;
    END IF;
END$$;

SELECT pg_temp.expect(
    (SELECT count(*) = 2 FROM pg_extension WHERE extname IN ('oracle_fdw', 'oracle_rs_fdw')),
    'both extensions installed in public');
SELECT pg_temp.expect(oracle_diag() LIKE 'oracle_fdw 2.9.0,%', 'legacy diagnostic identity');
SELECT pg_temp.expect(oracle_rs_fdw_diag() LIKE 'oracle_rs_fdw 0.1.0-dev%backend=oci%', 'fork diagnostic identity');

CREATE SERVER legacy_oracle FOREIGN DATA WRAPPER oracle_fdw
    OPTIONS (dbserver '//127.0.0.1:21521/FREEPDB1', isolation_level 'read_committed');
CREATE SERVER rs_oracle FOREIGN DATA WRAPPER oracle_rs_fdw
    OPTIONS (dbserver '//127.0.0.1:21521/FREEPDB1', isolation_level 'read_committed');
CREATE USER MAPPING FOR CURRENT_USER SERVER legacy_oracle OPTIONS (user 'SCOTT', password 'tiger');
CREATE USER MAPPING FOR CURRENT_USER SERVER rs_oracle OPTIONS (user 'SCOTT', password 'tiger');
CREATE SCHEMA legacy_test;
CREATE SCHEMA rs_test;

-- A fresh, test-specific remote object. CREATE fails rather than replacing an
-- existing object. Successful tests drop their own remote table at the end.
\if :rs_first
SELECT oracle_rs_fdw_execute('rs_oracle', 'CREATE TABLE ' || :'remote_table' ||
    ' (id NUMBER(10) PRIMARY KEY, val VARCHAR2(64 CHAR), num NUMBER(30,10), lb BLOB, lc CLOB)');
\else
SELECT oracle_execute('legacy_oracle', 'CREATE TABLE ' || :'remote_table' ||
    ' (id NUMBER(10) PRIMARY KEY, val VARCHAR2(64 CHAR), num NUMBER(30,10), lb BLOB, lc CLOB)');
\endif

CREATE FOREIGN TABLE legacy_test.probe (
    id integer OPTIONS (key 'true'), val text, num numeric(30,10), lb bytea, lc text
) SERVER legacy_oracle OPTIONS (schema 'SCOTT', table :'remote_table');
CREATE FOREIGN TABLE rs_test.probe (
    id integer OPTIONS (key 'true'), val text, num numeric(30,10), lb bytea, lc text
) SERVER rs_oracle OPTIONS (schema 'SCOTT', table :'remote_table');
CREATE FOREIGN TABLE legacy_test.session_id (sid integer) SERVER legacy_oracle
    OPTIONS (table '(SELECT TO_NUMBER(SYS_CONTEXT(''USERENV'', ''SID'')) AS SID FROM dual)');
CREATE FOREIGN TABLE rs_test.session_id (sid integer) SERVER rs_oracle
    OPTIONS (table '(SELECT TO_NUMBER(SYS_CONTEXT(''USERENV'', ''SID'')) AS SID FROM dual)');

\if :rs_first
SELECT count(*) FROM rs_test.probe;
SELECT count(*) FROM legacy_test.probe;
\else
SELECT count(*) FROM legacy_test.probe;
SELECT count(*) FROM rs_test.probe;
\endif
SELECT pg_temp.expect(
    (SELECT l.sid <> r.sid FROM legacy_test.session_id l CROSS JOIN rs_test.session_id r),
    'independent Oracle sessions in one PG backend');
SELECT pg_backend_pid(), l.sid AS legacy_oracle_sid, r.sid AS fork_oracle_sid
    FROM legacy_test.session_id l CROSS JOIN rs_test.session_id r;

INSERT INTO legacy_test.probe VALUES
    (1, '来自原版', 12345678901234567890.1234567890, '\x000102ff', repeat('原', 3000));
SELECT pg_temp.expect(
    (SELECT val = '来自原版' AND num = 12345678901234567890.1234567890
        AND lb = '\x000102ff'::bytea AND lc = repeat('原', 3000)
     FROM rs_test.probe WHERE id = 1), 'legacy write / fork read, exact numeric, UTF8 and LOB');
INSERT INTO rs_test.probe VALUES
    (2, '来自fork', -9876543210987654321.0123456789, '\xdeadbeef', repeat('新', 3000));
SELECT pg_temp.expect(
    (SELECT val = '来自fork' AND num = -9876543210987654321.0123456789
        AND lb = '\xdeadbeef'::bytea AND lc = repeat('新', 3000)
     FROM legacy_test.probe WHERE id = 2), 'fork write / legacy read');
WITH changed AS (
    UPDATE rs_test.probe SET val = val || '_updated' WHERE id = 2 RETURNING id
)
SELECT pg_temp.expect((SELECT count(*) = 1 FROM changed), 'fork UPDATE RETURNING');

BEGIN;
INSERT INTO legacy_test.probe(id, val) VALUES (3, 'legacy uncommitted');
INSERT INTO rs_test.probe(id, val) VALUES (4, 'fork uncommitted');
SELECT pg_temp.expect((SELECT count(*) = 3 FROM legacy_test.probe), 'legacy private transaction');
SELECT pg_temp.expect((SELECT count(*) = 3 FROM rs_test.probe), 'fork private transaction');
ROLLBACK;
SELECT pg_temp.expect((SELECT count(*) = 2 FROM legacy_test.probe), 'legacy rollback');
SELECT pg_temp.expect((SELECT count(*) = 2 FROM rs_test.probe), 'fork rollback');

BEGIN;
SAVEPOINT fork_savepoint;
INSERT INTO rs_test.probe(id, val) VALUES (5, 'savepoint rollback');
ROLLBACK TO fork_savepoint;
SELECT pg_temp.expect((SELECT count(*) = 2 FROM rs_test.probe), 'fork subtransaction rollback');
COMMIT;

SELECT sid AS legacy_sid FROM legacy_test.session_id \gset
SELECT oracle_rs_fdw_close_connections();
SELECT pg_temp.expect((SELECT sid = :legacy_sid FROM legacy_test.session_id), 'fork close preserves legacy cache');
SELECT sid AS fork_sid FROM rs_test.session_id \gset
SELECT oracle_close_connections();
SELECT pg_temp.expect((SELECT sid = :fork_sid FROM rs_test.session_id), 'legacy close preserves fork cache');
SELECT pg_temp.expect((SELECT count(*) = 2 FROM legacy_test.probe), 'legacy reconnect');

DROP EXTENSION oracle_rs_fdw CASCADE;
SELECT pg_temp.expect((SELECT count(*) = 2 FROM legacy_test.probe), 'legacy works after fork extension drop');
SELECT oracle_execute('legacy_oracle', 'DROP TABLE ' || :'remote_table' || ' PURGE');
SELECT 'coexist assertions passed' AS result;
