\set ON_ERROR_STOP on
DO $$BEGIN PERFORM oracle_rs_fdw_execute('oracle','DROP TABLE SCOTT.RS_BASIC_TYPES PURGE');EXCEPTION WHEN OTHERS THEN NULL;END$$;
SELECT oracle_rs_fdw_execute('oracle','CREATE TABLE SCOTT.RS_BASIC_TYPES (id NUMBER(5) PRIMARY KEY,c CHAR(10 CHAR), nc NCHAR(10),vc VARCHAR2(10 CHAR),nvc NVARCHAR2(10),r RAW(10),u RAW(16),b NUMBER(1),num NUMBER(7,5),fl BINARY_FLOAT, db BINARY_DOUBLE, d DATE, ts TIMESTAMP WITH TIME ZONE)');
CREATE FOREIGN TABLE basic (id integer OPTIONS (key 'true') NOT NULL,c char(10),nc char(10),vc varchar(10),nvc varchar(10),r bytea,u uuid,b boolean,num numeric(7,5),fl float4,db float8,d date,ts timestamptz) SERVER oracle OPTIONS (table 'RS_BASIC_TYPES',prefetch '2');
INSERT INTO basic VALUES(1,'fixed char','nat''l char','varlena','nat''l var',bytea('\xDEADBEEF'),uuid('055e26fa-f1d8-771f-e053-1645990add93'),true,3.14159,3.14159,3.14159,'1968-10-20','2009-01-26 15:02:54.893532 PST') RETURNING *;
INSERT INTO basic VALUES(3,E'a\u001B\u0007\u000D\u007Fb',E'a\u001B\u0007\u000D\u007Fb','中文','中文',bytea('\xDEADF00D'),uuid('055f3b32-a02c-4532-e053-1645990a6db2'),false,-2.71828,-2.71828,-2.71828,'0044-03-15 BC','0044-03-15 12:00:00 BC') RETURNING *;
INSERT INTO basic(id,c) VALUES(2,NULL),(4,'short');
SELECT * FROM basic ORDER BY id;
BEGIN;
UPDATE basic SET num=1.23456,vc='updated' WHERE id=1 RETURNING *;
SAVEPOINT s;
DELETE FROM basic WHERE id=2 RETURNING id,c;
ROLLBACK TO s;
SELECT id FROM basic ORDER BY id;
ROLLBACK;
SELECT id,num,vc FROM basic ORDER BY id;
-- Error paths assert SQLSTATE instead of version-dependent message wording.
CREATE FUNCTION expect_error(sql text, state text) RETURNS text LANGUAGE plpgsql AS $$
BEGIN
  BEGIN
    EXECUTE sql;
  EXCEPTION WHEN OTHERS THEN
    IF SQLSTATE = state THEN RETURN state; END IF;
    RAISE;
  END;
  RAISE EXCEPTION 'expected SQLSTATE % for %',state,sql;
END$$;
SELECT expect_error('INSERT INTO basic(id,c) VALUES(1,''duplicate'')','23505');
SELECT count(*) AS rows_after_error FROM basic;
-- The duplicate insert fails inside the subtransaction after prior DML.
BEGIN;
DELETE FROM basic WHERE id=2;
SAVEPOINT one;
SELECT expect_error('INSERT INTO basic(id,c) VALUES(1,''duplicate'')','23505');
ROLLBACK TO one;
INSERT INTO basic(id,c) VALUES(2,'c');
ROLLBACK TO one;
COMMIT;
SELECT id,c FROM basic ORDER BY id;
INSERT INTO basic(id,c) VALUES(2,NULL);
-- Empty Oracle character values map to NULL; binary zeroes remain bytes.
INSERT INTO basic(id,vc,r) VALUES(5,'','\x000100') RETURNING id,vc,r;
DELETE FROM basic WHERE id=5;
SELECT oracle_rs_fdw_execute('oracle','UPDATE RS_BASIC_TYPES SET b=2 WHERE id=1');
SELECT id,b FROM basic ORDER BY id;
CREATE FOREIGN TABLE shorty(id integer OPTIONS(key 'true') NOT NULL,c char(10)) SERVER oracle OPTIONS(table 'RS_BASIC_TYPES',prefetch '1');
CREATE FOREIGN TABLE longy(id integer OPTIONS(key 'true') NOT NULL,c char(10),nc char(10),vc varchar(10),nvc varchar(10),r bytea,u uuid,b boolean,num numeric(7,5),fl float4,db float8,d date,ts timestamptz,x integer) SERVER oracle OPTIONS(table 'RS_BASIC_TYPES',prefetch '3');
SELECT id,x FROM longy ORDER BY id;
SELECT expect_error('UPDATE longy SET x=NULL WHERE id=1','HV00L');
BEGIN;
ALTER FOREIGN TABLE basic ALTER COLUMN d TYPE timestamp(0) without time zone;
UPDATE basic SET d='1968-10-10 12:00:00' WHERE id=1 RETURNING d;
ROLLBACK;
SELECT vc FROM basic WHERE id IN(1,3,4) ORDER BY id;
EXPLAIN(COSTS OFF) SELECT vc FROM basic WHERE id IN(1,3,4) ORDER BY id;
SELECT id FROM basic WHERE vc=ANY(ARRAY['short',(SELECT 'varlena'::varchar)]) ORDER BY id;
SELECT id FROM basic WHERE nullif(id,1) IS NULL ORDER BY id;
SELECT id FROM basic WHERE coalesce(d,current_date)=current_date ORDER BY id;
DELETE FROM basic WHERE false;
UPDATE shorty SET c=NULL WHERE false RETURNING *;
SELECT id FROM basic WHERE vc=ANY('{zzzzz}'::name[]);
INSERT INTO shorty VALUES(5,'return me') RETURNING shorty;
UPDATE shorty SET c='changed' WHERE id=5 RETURNING shorty;
DELETE FROM shorty WHERE id=5 RETURNING shorty;
CREATE FOREIGN TABLE gen(id integer OPTIONS(key 'true') NOT NULL,c char(10) GENERATED ALWAYS AS('nr '||id::text) STORED) SERVER oracle OPTIONS(table 'RS_BASIC_TYPES');
INSERT INTO gen(id) VALUES(5);
SELECT id,c FROM gen WHERE id=5;
UPDATE gen SET id=6 WHERE id=5;
SELECT id,c FROM gen WHERE id=6;
DELETE FROM gen WHERE id=6;
DROP FOREIGN TABLE gen;
-- NUL in an Oracle string: reject by default, strip only by explicit option.
SELECT oracle_rs_fdw_execute('oracle','INSERT INTO RS_BASIC_TYPES(id,vc) VALUES(5,''has''||chr(0)||''zeros'')');
SELECT expect_error('SELECT vc FROM basic WHERE id=5','22021');
ALTER FOREIGN TABLE basic ALTER vc OPTIONS(ADD strip_zeros 'yes');
SELECT vc FROM basic WHERE id=5;
ALTER FOREIGN TABLE basic ALTER vc OPTIONS(DROP strip_zeros);
DELETE FROM basic WHERE id=5;
-- Populate V$SQL with the identical SELECT before the upstream plan lookup.
SELECT * FROM shorty;
EXPLAIN(VERBOSE,COSTS OFF) SELECT * FROM shorty;
PREPARE stmt(integer,date,timestamp,uuid) AS SELECT d FROM basic WHERE id=$1 AND d<$2 AND ts<$3 AND u=$4;
EXECUTE stmt(1,'2011-03-09','2011-03-09 05:00:00','055e26fa-f1d8-771f-e053-1645990add93');
EXECUTE stmt(1,'2011-03-09','2011-03-09 05:00:00','055e26fa-f1d8-771f-e053-1645990add93');
EXECUTE stmt(1,'2011-03-09','2011-03-09 05:00:00','055e26fa-f1d8-771f-e053-1645990add93');
EXECUTE stmt(1,'2011-03-09','2011-03-09 05:00:00','055e26fa-f1d8-771f-e053-1645990add93');
EXECUTE stmt(1,'2011-03-09','2011-03-09 05:00:00','055e26fa-f1d8-771f-e053-1645990add93');
EXECUTE stmt(1,'2011-03-09','2011-03-09 05:00:00','055e26fa-f1d8-771f-e053-1645990add93');
DEALLOCATE stmt;
SELECT id FROM basic WHERE vc=(SELECT NULL::text);
BEGIN;
SET LOCAL plan_cache_mode=force_generic_plan;
PREPARE tenpar(char,char,varchar,varchar,varchar,varchar,text,text,float8,integer) AS
SELECT id FROM basic WHERE c>$1 AND nc>$2 AND vc>$3 AND nvc>$4 AND vc<$5 AND nvc<$6 AND c>$7 AND nc>$8 AND fl=$9 AND id=$10;
EXECUTE tenpar('','','','','','','','',0,1);
ROLLBACK;
SELECT id FROM basic WHERE d<current_date AND ts<now() AND ts<current_timestamp AND ts<'now'::timestamp ORDER BY id;
CREATE FOREIGN TABLE qtest(id integer OPTIONS(key 'true') NOT NULL,vc varchar(10),num numeric(7,5)) SERVER oracle OPTIONS(table '(SELECT id,vc,num FROM RS_BASIC_TYPES)');
INSERT INTO qtest VALUES(5,'via query',-12.5);
ALTER FOREIGN TABLE qtest OPTIONS(SET table '(SELECT id,SUBSTR(vc,1,3),num FROM RS_BASIC_TYPES)');
SELECT * FROM qtest ORDER BY id;
DELETE FROM qtest WHERE id=5;
BEGIN;
COPY basic FROM STDIN;
666	cöpy	variation	dynamo	ünicode	\\xdeadf00d	9a0cf1eb-02e2-4b1f-bbe0-449fa4a99969	\N	0.11111	0.43211	0.01010	2100-01-29	2050-04-01 19:30:00
777	fdjkl	r89809rew	^ß[]#~	\N	\\x00	fe288446-05f6-4074-9e9e-6ee41af7b377	FALSE	10	1002	1003	2019-05-01	2019-05-01 0:00:00
\.
SELECT id,c,nc,vc,nvc,r FROM basic WHERE id>=666 ORDER BY id;
ROLLBACK;
BEGIN;
CREATE TABLE shortpart(id integer NOT NULL,c char(10)) PARTITION BY LIST(id);
ALTER TABLE shortpart ATTACH PARTITION shorty FOR VALUES IN(1,2,3,4,5,6,7,8,9);
INSERT INTO shortpart VALUES(6,'returnme') RETURNING *;
ROLLBACK;
CREATE FUNCTION shorttrig() RETURNS trigger LANGUAGE plpgsql AS $$BEGIN NEW.c:='modified';RETURN NEW;END$$;
CREATE TRIGGER shorttrig BEFORE UPDATE ON shorty FOR EACH ROW EXECUTE FUNCTION shorttrig();
BEGIN;
UPDATE shorty SET id=id+1 WHERE id=4 RETURNING id,c;
ROLLBACK;
DROP TRIGGER shorttrig ON shorty;
CREATE TRIGGER shorttrig AFTER INSERT ON shorty FOR EACH ROW EXECUTE FUNCTION shorttrig();
BEGIN;
COPY shorty FROM STDIN;
42	hammer
753	rom
0	\N
\.
SELECT id,c FROM shorty WHERE id IN(0,42,753) ORDER BY id;
ROLLBACK;
SELECT id FROM basic ORDER BY length(vc),CASE WHEN vc IS NULL THEN 0 ELSE 1 END,ts DESC NULLS FIRST FOR UPDATE;
SELECT id FROM basic WHERE vc NOT IN(SELECT * FROM(VALUES('short'),('other'))q) ORDER BY id;
BEGIN;
SET LOCAL plan_cache_mode=force_generic_plan;
PREPARE arraypar(varchar[]) AS SELECT id FROM basic WHERE vc=ANY($1) ORDER BY id;
EXECUTE arraypar('{varlena,nonsense}');
EXECUTE arraypar('{varlena,nonsense}');
ROLLBACK;
ANALYZE basic;
ANALYZE longy;
ANALYZE shorty;
-- Complex columns remain unselected; metadata must not prevent basic reads.
CREATE FOREIGN TABLE mixed(id integer,vc text,payload text,gap interval) SERVER oracle OPTIONS(table '(SELECT id,vc,TO_CLOB(NULL) payload,CAST(NULL AS INTERVAL DAY TO SECOND) gap FROM RS_BASIC_TYPES)');
SELECT id,vc FROM mixed ORDER BY id;
-- Large integer and full 38-digit decimal must not pass through float64.
CREATE FOREIGN TABLE exact_numbers(i numeric,n numeric) SERVER oracle OPTIONS(table '(SELECT CAST(9223372036854775807 AS NUMBER) i,CAST(123456789012345678901234567890.12345678 AS NUMBER) n FROM dual)');
SELECT * FROM exact_numbers;
DO $$BEGIN PERFORM oracle_rs_fdw_execute('oracle','DROP TABLE SCOTT.RS_BASIC_TIMES PURGE');EXCEPTION WHEN OTHERS THEN NULL;END$$;
SELECT oracle_rs_fdw_execute('oracle','CREATE TABLE SCOTT.RS_BASIC_TIMES(id NUMBER(5) PRIMARY KEY,ts1 TIMESTAMP WITH LOCAL TIME ZONE,ts2 TIMESTAMP WITH LOCAL TIME ZONE,ts3 TIMESTAMP WITH LOCAL TIME ZONE)');
CREATE FOREIGN TABLE typetest2(id integer OPTIONS(key 'yes'),ts1 timestamptz,ts2 timestamp,ts3 date) SERVER oracle OPTIONS(table 'RS_BASIC_TIMES');
INSERT INTO typetest2 VALUES(2,'2020-12-31 00:00:00 UTC','2020-12-31 00:00:00','2020-12-31');
SELECT * FROM typetest2 ORDER BY id;
SELECT oracle_rs_fdw_close_connections();
BEGIN;
SET LOCAL timezone='Asia/Kolkata';
INSERT INTO typetest2 VALUES(3,'2020-12-31 00:00:00 UTC','2020-12-31 00:00:00','2020-12-31');
SELECT * FROM typetest2 ORDER BY id;
COMMIT;
SELECT oracle_rs_fdw_close_connections();
ALTER SERVER oracle OPTIONS(SET isolation_level 'read_only');
SELECT expect_error('DELETE FROM shorty','HV00L');
ALTER SERVER oracle OPTIONS(SET isolation_level 'serializable');
SELECT oracle_rs_fdw_close_connections();
BEGIN;
UPDATE shorty SET c='serial' WHERE id=1 RETURNING id,c;
ROLLBACK;
SELECT id,c FROM shorty ORDER BY id;
-- Cleanup is scoped to the two development Oracle objects.
SELECT oracle_rs_fdw_execute('oracle','DROP TABLE SCOTT.RS_BASIC_TIMES PURGE');
SELECT oracle_rs_fdw_execute('oracle','DROP TABLE SCOTT.RS_BASIC_TYPES PURGE');
SELECT * FROM original_dual;
SELECT 'basic type suite passed' AS result;
