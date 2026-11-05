\set ON_ERROR_STOP on
SET timezone='UTC';
SET intervalstyle='postgres';
SET client_min_messages=warning;
-- Only RS_M3_* Oracle objects are touched. OCI and Rust execute this identical suite.
DO $$DECLARE name text; BEGIN
  FOREACH name IN ARRAY ARRAY['RS_M3_TYPES','RS_M3_LONG','RS_M3_RAW','RS_M3_FILE'] LOOP
    BEGIN PERFORM oracle_rs_fdw_execute('oracle','DROP TABLE '||name||' PURGE'); EXCEPTION WHEN OTHERS THEN NULL; END;
  END LOOP;
  BEGIN PERFORM oracle_rs_fdw_execute('oracle','DROP VIEW RS_M3_VIEW'); EXCEPTION WHEN OTHERS THEN NULL; END;
  BEGIN PERFORM oracle_rs_fdw_execute('oracle','DROP MATERIALIZED VIEW RS_M3_MAT'); EXCEPTION WHEN OTHERS THEN NULL; END;
END$$;
SELECT oracle_rs_fdw_execute('oracle','CREATE TABLE RS_M3_TYPES(id NUMBER(5) PRIMARY KEY,c CLOB,n NCLOB,b BLOB,ids INTERVAL DAY(9) TO SECOND(9),iym INTERVAL YEAR(9) TO MONTH,x XMLTYPE,vc VARCHAR2(20 CHAR) NOT NULL)');
SELECT oracle_rs_fdw_execute('oracle','CREATE TABLE RS_M3_LONG(id NUMBER PRIMARY KEY,v LONG)');
SELECT oracle_rs_fdw_execute('oracle','CREATE TABLE RS_M3_RAW(id NUMBER PRIMARY KEY,v LONG RAW)');
CREATE FOREIGN TABLE complex(id int OPTIONS(key 'true'),c text,n text,b bytea,ids interval,iym interval,x xml,vc varchar(20)) SERVER oracle OPTIONS(table 'RS_M3_TYPES',prefetch '2',max_long '500000');
CREATE FOREIGN TABLE longs(id int OPTIONS(key 'true'),v text) SERVER oracle OPTIONS(table 'RS_M3_LONG',prefetch '2',max_long '500000');
CREATE FOREIGN TABLE raws(id int OPTIONS(key 'true'),v bytea) SERVER oracle OPTIONS(table 'RS_M3_RAW',prefetch '2',max_long '500000');
INSERT INTO complex(id,c,n,b,ids,iym,x,vc) VALUES(1,'中文😀 clob','中文😀 nclob','\x000180ff','-2 days -12 hours -30 minutes -0.000001 seconds','-2 years -6 months','<根>中文😀</根>','one') RETURNING id,c,n,b,ids,iym,x;
INSERT INTO complex(id,c,n,b,ids,iym,x,vc) VALUES(2,NULL,NULL,NULL,NULL,NULL,NULL,'two') RETURNING id,c,n,b,ids,iym,x;
INSERT INTO complex(id,c,n,b,ids,iym,x,vc) VALUES(3,'','','','-0.000001 seconds','-6 months','<empty/>','three') RETURNING id,c,n,b,ids,iym,x;
-- Common OCI/Rust write range; large-value coverage is in rust-large-values.sql.
WITH r AS (INSERT INTO complex(id,c,n,b,ids,iym,x,vc) VALUES(4,repeat('中文😀a',500),repeat('国文😀b',500),decode(repeat('000180ff',500),'hex'),'1 day 02:00:30.000001','3 years','<large>中文😀</large>','four') RETURNING *)
SELECT id,length(c),md5(c),length(n),md5(n),length(b),md5(b),ids,iym,length(x::text),md5(x::text) FROM r;
SELECT id,length(c),md5(c),length(n),md5(n),length(b),md5(b),ids,iym,length(x::text),md5(x::text),vc FROM complex ORDER BY id;
DO $$DECLARE r record; BEGIN
  SELECT * INTO STRICT r FROM complex WHERE id=4;
  IF r.c IS DISTINCT FROM repeat('中文😀a',500) OR r.n IS DISTINCT FROM repeat('国文😀b',500) OR r.b IS DISTINCT FROM decode(repeat('000180ff',500),'hex') OR rtrim(r.x::text,E'\n') IS DISTINCT FROM '<large>中文😀</large>' THEN RAISE EXCEPTION 'large LOB/XML mismatch'; END IF;
END$$;
BEGIN;
WITH r AS (UPDATE complex SET c=c||'更😀',n=n||'改😀',b=b||'\x00'::bytea,ids='-23:59:59.999999',iym='-11 months',x='<changed>中文</changed>' WHERE id=4 RETURNING *)
SELECT id,length(c),md5(c),length(n),md5(n),length(b),md5(b),ids,iym,x FROM r;
SAVEPOINT s;
DELETE FROM complex WHERE id=4 RETURNING id,length(c),length(n),length(b),ids,iym,x;
ROLLBACK TO s;
SELECT id,length(c),length(n),length(b),ids,iym,x FROM complex WHERE id=4;
ROLLBACK;
-- NULL -> empty LOB -> nonempty; empty Oracle LOB is distinct from NULL.
SELECT oracle_rs_fdw_execute('oracle','UPDATE RS_M3_TYPES SET c=EMPTY_CLOB(),n=EMPTY_CLOB(),b=EMPTY_BLOB() WHERE id=2');
SELECT id,c IS NULL,length(c),n IS NULL,length(n),b IS NULL,length(b) FROM complex WHERE id=2;
SELECT oracle_rs_fdw_execute('oracle','CREATE TABLE RS_M3_FILE(id NUMBER PRIMARY KEY,f BFILE)');
SELECT oracle_rs_fdw_execute('oracle','INSERT INTO RS_M3_FILE VALUES(1,BFILENAME(''RS_M3_DIR'',''fixture.bin''))');
SELECT oracle_rs_fdw_execute('oracle','INSERT INTO RS_M3_FILE VALUES(2,NULL)');
CREATE FOREIGN TABLE files(id int,f bytea) SERVER oracle OPTIONS(table 'RS_M3_FILE',prefetch '2');
SELECT id,encode(f,'hex') FROM files ORDER BY id;
INSERT INTO longs VALUES(1,repeat('中文😀x',500)),(2,NULL),(3,'short');
INSERT INTO raws VALUES(1,decode(repeat('000180ff',500),'hex')),(2,NULL),(3,'\x00');
SELECT id,length(v),md5(v) FROM longs ORDER BY id;
SELECT id,length(v),md5(v) FROM raws ORDER BY id;
DO $$BEGIN
  IF (SELECT v FROM longs WHERE id=1) IS DISTINCT FROM repeat('中文😀x',500) OR (SELECT v FROM raws WHERE id=1) IS DISTINCT FROM decode(repeat('000180ff',500),'hex') THEN RAISE EXCEPTION 'LONG mismatch'; END IF;
END$$;
BEGIN;
UPDATE longs SET v='changed中文' WHERE id=3;
UPDATE raws SET v='\xff0001' WHERE id=3;
SELECT * FROM longs WHERE id=3;
SELECT * FROM raws WHERE id=3;
ROLLBACK;
-- Import table/view/materialized view with PK, nullability, types, case and filters.
SELECT oracle_rs_fdw_execute('oracle','CREATE VIEW RS_M3_VIEW AS SELECT id,vc FROM RS_M3_TYPES');
SELECT oracle_rs_fdw_execute('oracle','CREATE MATERIALIZED VIEW RS_M3_MAT AS SELECT id,vc FROM RS_M3_TYPES');
CREATE SCHEMA imp;
IMPORT FOREIGN SCHEMA "SCOTT" LIMIT TO (rs_m3_types,rs_m3_view,rs_m3_mat,rs_m3_long,rs_m3_raw,rs_m3_file) FROM SERVER oracle INTO imp OPTIONS(case 'lower',collation 'C',skip_views 'true',max_long '500000',prefetch '2');
IMPORT FOREIGN SCHEMA "SCOTT" LIMIT TO (rs_m3_types,rs_m3_view,rs_m3_mat) FROM SERVER oracle INTO imp OPTIONS(case 'lower',skip_tables 'true',skip_matviews 'true');
SELECT t.relname,a.attname,format_type(a.atttypid,a.atttypmod),a.attnotnull,a.attfdwoptions,co.collname
FROM pg_class t JOIN pg_attribute a ON a.attrelid=t.oid LEFT JOIN pg_collation co ON co.oid=a.attcollation WHERE t.relnamespace='imp'::regnamespace AND a.attnum>0 ORDER BY t.relname,a.attnum;
SELECT t.relname,ft.ftoptions FROM pg_foreign_table ft JOIN pg_class t ON ft.ftrelid=t.oid WHERE t.relnamespace='imp'::regnamespace ORDER BY t.relname;
SELECT id,length(c),md5(c),length(n),md5(n),length(b),md5(b),ids,iym,length(x::text),md5(x::text),vc FROM imp.rs_m3_types ORDER BY id;
SELECT id,encode(f,'hex') FROM imp.rs_m3_file ORDER BY id;
SELECT * FROM imp.rs_m3_view ORDER BY id;
SELECT * FROM imp.rs_m3_mat ORDER BY id;
SELECT id,length(v),md5(v) FROM imp.rs_m3_long ORDER BY id;
SELECT id,length(v),md5(v) FROM imp.rs_m3_raw ORDER BY id;
CREATE SCHEMA impcase;
IMPORT FOREIGN SCHEMA "SCOTT" LIMIT TO ("RS_M3_VIEW") FROM SERVER oracle INTO impcase OPTIONS(case 'keep');
SELECT * FROM impcase."RS_M3_VIEW" ORDER BY "ID";
CREATE SCHEMA empty;
IMPORT FOREIGN SCHEMA "SCOTT" LIMIT TO (rs_m3_types) FROM SERVER oracle INTO empty OPTIONS(skip_tables 'true',skip_views 'true',skip_matviews 'true');
SELECT count(*) FROM pg_class WHERE relnamespace='empty'::regnamespace;
-- Missing schema is a defined FDW error, and connection remains usable.
DO $$BEGIN
  BEGIN
    EXECUTE 'IMPORT FOREIGN SCHEMA "RS_M3_MISSING" FROM SERVER oracle INTO empty';
    RAISE EXCEPTION 'missing schema was accepted';
  EXCEPTION WHEN fdw_schema_not_found THEN NULL;
  END;
END$$;
SELECT count(*) FROM complex;
SELECT * FROM original_dual;
SELECT oracle_rs_fdw_execute('oracle','DROP MATERIALIZED VIEW RS_M3_MAT');
SELECT oracle_rs_fdw_execute('oracle','DROP VIEW RS_M3_VIEW');
SELECT oracle_rs_fdw_execute('oracle','DROP TABLE RS_M3_TYPES PURGE');
SELECT oracle_rs_fdw_execute('oracle','DROP TABLE RS_M3_LONG PURGE');
SELECT oracle_rs_fdw_execute('oracle','DROP TABLE RS_M3_RAW PURGE');
SELECT oracle_rs_fdw_execute('oracle','DROP TABLE RS_M3_FILE PURGE');
SELECT oracle_rs_fdw_close_connections();
