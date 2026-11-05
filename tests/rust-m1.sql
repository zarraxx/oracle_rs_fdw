\set ON_ERROR_STOP on
CREATE EXTENSION oracle_fdw;
CREATE SCHEMA rust_m1;
-- Load the development .so by path, leaving the installed OCI fork intact.
CREATE FUNCTION rust_m1.diag(name DEFAULT NULL) RETURNS text
AS :'rust_library', 'oracle_rs_fdw_diag' LANGUAGE C STABLE CALLED ON NULL INPUT;
CREATE FUNCTION rust_m1.handler() RETURNS fdw_handler
AS :'rust_library', 'oracle_rs_fdw_handler' LANGUAGE C STRICT;
CREATE FUNCTION rust_m1.validator(text[], oid) RETURNS void
AS :'rust_library', 'oracle_rs_fdw_validator' LANGUAGE C STRICT;
CREATE FUNCTION rust_m1.execute(name, text) RETURNS void
AS :'rust_library', 'oracle_rs_fdw_execute' LANGUAGE C STRICT;
CREATE FOREIGN DATA WRAPPER rust_m1 HANDLER rust_m1.handler VALIDATOR rust_m1.validator;
CREATE SERVER rust_m1 FOREIGN DATA WRAPPER rust_m1 OPTIONS (dbserver '//127.0.0.1:21521/FREEPDB1');
CREATE USER MAPPING FOR CURRENT_USER SERVER rust_m1 OPTIONS (user 'SCOTT', password 'tiger');
SELECT oracle_diag(), rust_m1.diag();
DO $$BEGIN
    IF rust_m1.diag() NOT LIKE '%backend=rust%Rust SDK%capabilities=0x7f%' THEN
        RAISE EXCEPTION 'wrong Rust diagnostic identity';
    END IF;
    PERFORM rust_m1.execute('rust_m1', 'BEGIN NULL; END;');
    BEGIN
        PERFORM rust_m1.execute('rust_m1', $sql$BEGIN RAISE_APPLICATION_ERROR(-20001,'error_probe'); END;$sql$);
        RAISE EXCEPTION 'Oracle error falsely succeeded';
    EXCEPTION WHEN SQLSTATE 'HV00L' THEN
        IF SQLERRM NOT LIKE 'Rust SDK execute failed:%' THEN
            RAISE EXCEPTION 'wrong error path: %', SQLERRM;
        END IF;
    END;
END$$;
-- Same backend survives SDK failure, including repeated failure/subtransactions.
DO $$BEGIN
    FOR n IN 1..20 LOOP
        BEGIN
            PERFORM rust_m1.execute('rust_m1', $sql$BEGIN RAISE_APPLICATION_ERROR(-20001,'error_probe'); END;$sql$);
            RAISE EXCEPTION 'Oracle error falsely succeeded';
        EXCEPTION WHEN SQLSTATE 'HV00L' THEN NULL;
        END;
    END LOOP;
END$$;
SELECT oracle_diag(), rust_m1.diag(), 'Rust M1 PG bridge passed' AS result;
