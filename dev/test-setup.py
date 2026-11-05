#!/usr/bin/env python3
"""Generate isolated FDW test objects for either library without installing it."""
from pathlib import Path
import sys
root,backend=Path(sys.argv[1]),sys.argv[2]
s=(root/'oracle_rs_fdw--0.1.0.sql').read_text()
lib=str(root/'build/rust/oracle_rs_fdw') if backend=='rust' else '$libdir/oracle_fdw'
for symbol in ('handler','validator','close_connections','diag','execute'):
    # Every function has its own AS clause, before its LANGUAGE clause.
    start=s.index('CREATE FUNCTION oracle_rs_fdw_'+symbol+'(')
    end=s.index('LANGUAGE C',start)
    part=s[start:end]
    entry='oracle_rs_fdw_'+symbol if backend=='rust' else ('oracle_fdw_'+symbol if symbol in ('handler','validator') else 'oracle_'+symbol)
    s=s[:start]+part.replace("AS 'MODULE_PATHNAME'",f"AS '{lib}', '{entry}'")+s[end:]
print('\\set ON_ERROR_STOP on')
print('CREATE EXTENSION oracle_fdw;') # Rust run also loads the original extension.
print(s)
print("CREATE SERVER oracle FOREIGN DATA WRAPPER oracle_rs_fdw OPTIONS(dbserver '//127.0.0.1:21521/FREEPDB1',isolation_level 'read_committed',nchar 'true',set_timezone 'true');")
print("CREATE USER MAPPING FOR CURRENT_USER SERVER oracle OPTIONS(user 'SCOTT',password 'tiger');")
print("CREATE SERVER original FOREIGN DATA WRAPPER oracle_fdw OPTIONS(dbserver '//127.0.0.1:21521/FREEPDB1');")
print("CREATE USER MAPPING FOR CURRENT_USER SERVER original OPTIONS(user 'SCOTT',password 'tiger');")
print("CREATE FOREIGN TABLE original_dual(dummy text) SERVER original OPTIONS(table 'DUAL');")
