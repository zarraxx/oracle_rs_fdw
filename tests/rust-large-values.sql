\set ON_ERROR_STOP on
SET client_min_messages=warning;
SET timezone='UTC';
DO $$DECLARE n text; BEGIN
  FOREACH n IN ARRAY ARRAY['RS_M3_LARGE','RS_M3_LARGE_LONG','RS_M3_LARGE_RAW'] LOOP
    BEGIN PERFORM oracle_rs_fdw_execute('oracle','DROP TABLE '||n||' PURGE'); EXCEPTION WHEN OTHERS THEN NULL; END;
  END LOOP;
END$$;
SELECT oracle_rs_fdw_execute('oracle','CREATE TABLE RS_M3_LARGE(id NUMBER PRIMARY KEY,c CLOB,n NCLOB,b BLOB,x XMLTYPE,vc VARCHAR2(20))');
SELECT oracle_rs_fdw_execute('oracle','CREATE TABLE RS_M3_LARGE_LONG(id NUMBER PRIMARY KEY,v LONG)');
SELECT oracle_rs_fdw_execute('oracle','CREATE TABLE RS_M3_LARGE_RAW(id NUMBER PRIMARY KEY,v LONG RAW)');
CREATE FOREIGN TABLE large_values(id int OPTIONS(key 'true'),c text,n text,b bytea,x xml,vc text) SERVER oracle OPTIONS(table 'RS_M3_LARGE',prefetch '2',max_long '600000');
CREATE FOREIGN TABLE large_longs(id int OPTIONS(key 'true'),v text) SERVER oracle OPTIONS(table 'RS_M3_LARGE_LONG',prefetch '2',max_long '600000');
CREATE FOREIGN TABLE large_raws(id int OPTIONS(key 'true'),v bytea) SERVER oracle OPTIONS(table 'RS_M3_LARGE_RAW',prefetch '2',max_long '600000');
CREATE FUNCTION assert_large(r large_values) RETURNS boolean LANGUAGE plpgsql AS $$BEGIN
  IF r.c IS DISTINCT FROM repeat('中文😀a',20000) OR r.n IS DISTINCT FROM repeat('国文😀b',18000) OR r.b IS DISTINCT FROM decode(repeat('000180ff',40000),'hex') OR rtrim(r.x::text,E'\n') IS DISTINCT FROM '<large>'||repeat('中文😀',15000)||'</large>' THEN RAISE EXCEPTION 'large value mismatch id=%',r.id; END IF;
  RETURN true;
END$$;
WITH r AS (INSERT INTO large_values VALUES(1,repeat('中文😀a',20000),repeat('国文😀b',18000),decode(repeat('000180ff',40000),'hex'),('<large>'||repeat('中文😀',15000)||'</large>')::xml,'one') RETURNING *)
SELECT id,assert_large(r),length(c),md5(c),length(n),md5(n),length(b),md5(b),length(x::text),md5(x::text) FROM r;
INSERT INTO large_values SELECT i,c,n,b,x,i::text FROM large_values CROSS JOIN generate_series(2,4) i WHERE id=1;
SELECT id,assert_large(r) FROM large_values r ORDER BY id;
BEGIN;
WITH r AS (UPDATE large_values SET c=repeat('中文😀a',20000),n=repeat('国文😀b',18000),b=decode(repeat('000180ff',40000),'hex'),x=('<large>'||repeat('中文😀',15000)||'</large>')::xml WHERE id=3 RETURNING *) SELECT id,assert_large(r) FROM r;
SAVEPOINT s;
WITH r AS (DELETE FROM large_values WHERE id=3 RETURNING *) SELECT id,assert_large(r) FROM r;
ROLLBACK TO s;
SELECT id,assert_large(r) FROM large_values r WHERE id=3;
ROLLBACK;
INSERT INTO large_longs VALUES(1,repeat('中文😀x',20000)),(2,NULL),(3,'short');
INSERT INTO large_raws VALUES(1,decode(repeat('000180ff',40000),'hex')),(2,NULL),(3,'\x000180ff');
DO $$BEGIN
  IF (SELECT v FROM large_longs WHERE id=1) IS DISTINCT FROM repeat('中文😀x',20000) OR (SELECT v FROM large_raws WHERE id=1) IS DISTINCT FROM decode(repeat('000180ff',40000),'hex') THEN RAISE EXCEPTION 'large LONG mismatch'; END IF;
END$$;
SELECT id,length(v),md5(v) FROM large_longs ORDER BY id;
SELECT id,length(v),md5(v) FROM large_raws ORDER BY id;
-- A LOB I/O failure preserves its Oracle code and allows recovery.
CREATE FOREIGN TABLE missing_file(f bytea) SERVER oracle OPTIONS(table '(SELECT BFILENAME(''RS_M3_DIR'',''absent.bin'') AS F FROM DUAL)');
DO $$BEGIN
  BEGIN
    PERFORM f FROM missing_file;
    RAISE EXCEPTION 'missing BFILE accepted';
  EXCEPTION WHEN SQLSTATE 'HV00L' THEN
    IF SQLERRM NOT LIKE '%ORA-22288%' THEN RAISE; END IF;
  END;
END$$;
SELECT assert_large(r) FROM large_values r WHERE id=1;
-- Overflow fails explicitly and does not leave the connection unusable.
CREATE FOREIGN TABLE too_short(id int,v text) SERVER oracle OPTIONS(table 'RS_M3_LARGE_LONG',max_long '10');
DO $$BEGIN
  BEGIN
    PERFORM v FROM too_short WHERE id=1;
    RAISE EXCEPTION 'max_long overflow accepted';
  EXCEPTION WHEN string_data_right_truncation THEN NULL;
  END;
END$$;
SELECT assert_large(r) FROM large_values r WHERE id=1;
CREATE SCHEMA large_imp;
IMPORT FOREIGN SCHEMA "SCOTT" LIMIT TO(rs_m3_large,rs_m3_large_long,rs_m3_large_raw) FROM SERVER oracle INTO large_imp OPTIONS(case 'lower',max_long '600000',prefetch '3');
SELECT id,length(c),md5(c),length(n),md5(n),length(b),md5(b),length(x::text),md5(x::text) FROM large_imp.rs_m3_large ORDER BY id;
SELECT id,length(v),md5(v) FROM large_imp.rs_m3_large_long ORDER BY id;
SELECT id,length(v),md5(v) FROM large_imp.rs_m3_large_raw ORDER BY id;
-- Deferred locators are released repeatedly across scans/rescans/transactions.
DO $$DECLARE i int; BEGIN
  FOR i IN 1..20 LOOP
    IF (SELECT length(c) FROM large_values WHERE id=1) <> 80000 THEN RAISE EXCEPTION 'rescan mismatch'; END IF;
  END LOOP;
END$$;
SELECT oracle_rs_fdw_execute('oracle','DROP TABLE RS_M3_LARGE PURGE');
SELECT oracle_rs_fdw_execute('oracle','DROP TABLE RS_M3_LARGE_LONG PURGE');
SELECT oracle_rs_fdw_execute('oracle','DROP TABLE RS_M3_LARGE_RAW PURGE');
SELECT oracle_rs_fdw_close_connections();
SELECT 'large value suite passed' AS result;
