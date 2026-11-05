MODULE_big = oracle_rs_fdw
BACKEND ?= oci
ifeq ($(BACKEND),oci)
OBJS = oracle_rs_fdw.o oracle_oci_utils.o oracle_gis.o
else ifeq ($(BACKEND),rust)
OBJS = oracle_rs_fdw.o oracle_rust_utils.o
RSDK_ARCHIVE = $(abspath $(srcdir))/sdk/target/release/liboracle_rs_fdw_sdk.a
else
$(error Unknown BACKEND=$(BACKEND), expected oci or rust)
endif
EXTENSION = oracle_rs_fdw
DATA = oracle_rs_fdw--0.1.0.sql
DOCS = README.md UPSTREAM_README.md
REGRESS = oracle_rs_fdw oracle_rs_gis oracle_rs_import oracle_rs_join
REGRESS_OPTS = --dbname=oracle_rs_fdw_regression

# try to find Instant Client installations installed in standard paths
FIND_INCLUDE := $(wildcard /usr/include/oracle/*/client64 /usr/include/oracle/*/client)
FIND_LIBDIRS := $(wildcard /usr/lib/oracle/*/client64/lib /usr/lib/oracle/*/client/lib)

FIND_CPPFLAGS = $(foreach DIR,$(FIND_INCLUDE),-I$(DIR))
FIND_LDFLAGS = $(foreach DIR,$(FIND_LIBDIRS),-L$(DIR))

# add include and library paths for both Instant Client and regular Client
PG_CPPFLAGS = -I"$(ORACLE_HOME)/sdk/include" -I"$(ORACLE_HOME)/oci/include" -I"$(ORACLE_HOME)/rdbms/public" -I"$(ORACLE_HOME)/" $(FIND_CPPFLAGS)
ifeq ($(BACKEND),oci)
SHLIB_LINK = -L"$(ORACLE_HOME)/" -L"$(ORACLE_HOME)/bin" -L"$(ORACLE_HOME)/lib" -L"$(ORACLE_HOME)/lib/amd64" $(FIND_LDFLAGS) -l$(ORACLE_SHLIB)
else
PG_CPPFLAGS = -DORACLE_RS_BACKEND_RUST
SHLIB_LINK = $(RSDK_ARCHIVE) -ldl -lpthread -lm
endif

# don't build LLVM byte code
override with_llvm := no

ifdef NO_PGXS
subdir = contrib/oracle_rs_fdw
top_builddir = ../..
include $(top_builddir)/src/Makefile.global
include $(top_srcdir)/contrib/contrib-global.mk
else
PG_CONFIG = pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
endif

ifeq ($(BACKEND),rust)
# Use independent directories per backend. Cargo decides whether Rust sources
# need rebuilding; a phony prerequisite prevents a stale archive after edits.
RSDK_ARCHIVE := $(abspath $(srcdir))/sdk/target/release/liboracle_rs_fdw_sdk.a
.PHONY: rsdk-staticlib
rsdk-staticlib:
	bash "$(abspath $(srcdir))/dev/prepare-driver.sh"
	CARGO_TARGET_DIR="$(abspath $(srcdir))/sdk/target" RUSTFLAGS="-C relocation-model=pic" cargo build --offline --locked --release --manifest-path "$(srcdir)/sdk/Cargo.toml"
$(RSDK_ARCHIVE): rsdk-staticlib
oracle_rs_fdw.so: $(RSDK_ARCHIVE) rsdk-staticlib
endif

# Preserve the oracle_utils C ABI inside this module while preventing ELF
# symbol interposition with an oracle_fdw.so loaded in the same backend.
# This first development baseline targets Linux; other platforms need an
# equivalent export policy before coexistence can be claimed there.
ifeq ($(PORTNAME),linux)
SHLIB_LINK += -Wl,--version-script=$(srcdir)/oracle_rs_fdw.exports
oracle_rs_fdw.so: $(srcdir)/oracle_rs_fdw.exports
else
$(error oracle_rs_fdw currently requires Linux ELF export isolation)
endif

# Oracle's shared library is oci.dll on Windows and libclntsh elsewhere
ifeq ($(PORTNAME),win32)
ORACLE_SHLIB=oci
else
ifeq ($(PORTNAME),cygwin)
ORACLE_SHLIB=oci
else
ORACLE_SHLIB=clntsh
endif
endif
