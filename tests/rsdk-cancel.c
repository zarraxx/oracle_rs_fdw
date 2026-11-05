/* Live C ABI cancellation: callback/deadline, real ORA-01013, recovery and abort. */
#define _POSIX_C_SOURCE 200809L
#include "rsdk.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
static uint64_t monotonic_ns(void) {
    struct timespec t;
    assert(clock_gettime(CLOCK_MONOTONIC, &t)==0);
    return (uint64_t)t.tv_sec*1000000000u+(uint64_t)t.tv_nsec;
}
struct Cancel { uint64_t at; uint32_t reason; };
/* No SDK reentry or PG calls. Test-only clock replaces a signal-set flag. */
static uint32_t cancelled(void *context) {
    const struct Cancel *c=context;
    return monotonic_ns()>=c->at ? c->reason : 0;
}
static RsdkSlice text(const char *s) { RsdkSlice v={(const uint8_t *)s,strlen(s)}; return v; }
#define OK(call) do { if ((call)!=RSDK_OK) { fprintf(stderr,"%s: %s (Oracle %d)\n",error.operation,error.message,error.oracle_code); abort(); } } while (0)
int main(int argc, char **argv) {
    RsdkError error={0};
    RsdkConnectOptions config={0};
    RsdkOperation op={0};
    RsdkPrepareOptions prepare={0};
    RsdkHandle connection=0, statement=0, result=0;
    struct Cancel cancel={0,0};
    uint64_t start,elapsed;
    int mode=argc>2 ? atoi(argv[2]) : 0;
    unsigned int i;
    error.abi_version=RSDK_ABI_VERSION; error.struct_size=sizeof(error);
    config.abi_version=RSDK_ABI_VERSION; config.struct_size=sizeof(config);
    config.connect_string=text(argc>1 ? argv[1] : "//127.0.0.1:21521/FREEPDB1");
    config.username=text("SCOTT"); config.password=text("tiger"); config.isolation=RSDK_ISO_READ_COMMITTED;
    op.abi_version=RSDK_ABI_VERSION; op.struct_size=sizeof(op); op.operation_id=1;
    op.poll_interval_ms=20; op.recovery_timeout_ms=500;
    prepare.abi_version=RSDK_ABI_VERSION; prepare.struct_size=sizeof(prepare);
    prepare.fetch_rows=1; prepare.statement_kind=RSDK_STMT_QUERY;
    OK(rsdk_connect(&config,&op,&connection,&error));
    for(i=0;i<(mode ? 1u : 4u);i++) {
        OK(rsdk_prepare(connection,text("SELECT /* rs_m4_blackhole */ COUNT(*) FROM ALL_OBJECTS a CROSS JOIN ALL_OBJECTS b CROSS JOIN ALL_OBJECTS c"),&prepare,&op,&statement,&error));
        start=monotonic_ns();
        if(i==0) { OK(rsdk_monotonic_now_ns(&op.deadline_ns,&error)); op.deadline_ns+=250000000; }
        else { cancel.at=start+(i==3 ? 0 : 250000000); cancel.reason=i==2 ? RSDK_CANCEL_TERMINATE : RSDK_CANCEL_QUERY;
               op.check_cancel=cancelled; op.cancel_context=&cancel; }
        op.operation_id++;
        assert(rsdk_execute(statement,NULL,0,&op,&result,&error)==RSDK_ERROR);
        elapsed=monotonic_ns()-start;
        assert(result==0 && error.operation_id==op.operation_id);
        assert(error.kind==(i==0 ? RSDK_ERR_TIMEOUT : RSDK_ERR_CANCELLED));
        assert(error.cancel_reason==(i==0 ? RSDK_CANCEL_TIMEOUT : cancel.reason));
        assert(elapsed<3000000000u);
        if(mode) {
            assert(error.connection_state==RSDK_CONN_BROKEN && error.transaction_state==RSDK_TX_UNKNOWN);
            assert(error.oracle_code==0); /* Never invent ORA-01013 after network loss. */
            start=monotonic_ns();
            OK(rsdk_connection_close(connection,RSDK_CLOSE_ABORT,NULL,&error));
            assert(monotonic_ns()-start<100000000u);
            puts("PASS: blackholed recovery bounded; BROKEN/UNKNOWN; no-I/O ABORT with NULL operation");
            return 0;
        }
        fprintf(stderr,"case=%u state=%u oracle=%d msg=%s\n",i,error.connection_state,error.oracle_code,error.message);
        assert(error.connection_state==RSDK_CONN_READY);
        assert(error.oracle_code==(i==3 ? 0 : 1013));
        printf("cancel case=%u oracle=%d state=%u reason=%u elapsed_ms=%llu\n",i,error.oracle_code,error.connection_state,error.cancel_reason,(unsigned long long)(elapsed/1000000));
        op.deadline_ns=0; op.check_cancel=NULL; op.cancel_context=NULL;
        OK(rsdk_statement_close(statement,&op,&error));
        /* A successful next round trip proves the break response was drained. */
        prepare.statement_kind=RSDK_STMT_COMMAND;
        OK(rsdk_prepare(connection,text("BEGIN NULL; END;"),&prepare,&op,&statement,&error));
        OK(rsdk_execute(statement,NULL,0,&op,&result,&error));
        OK(rsdk_result_release(result,&error));
        OK(rsdk_statement_close(statement,&op,&error));
        prepare.statement_kind=RSDK_STMT_QUERY;
    }
    /* The first row is prefetched; the second requires an actual FETCH RPC. */
    OK(rsdk_prepare(connection,text("SELECT CASE WHEN level=1 THEN 1 ELSE (SELECT COUNT(*) FROM ALL_OBJECTS a CROSS JOIN ALL_OBJECTS b CROSS JOIN ALL_OBJECTS c) END FROM DUAL CONNECT BY level<=2"),&prepare,&op,&statement,&error));
    OK(rsdk_execute(statement,NULL,0,&op,&result,&error));
    OK(rsdk_result_release(result,&error));
    OK(rsdk_fetch(statement,1,&op,&result,&error));
    OK(rsdk_result_release(result,&error));
    OK(rsdk_monotonic_now_ns(&op.deadline_ns,&error)); op.deadline_ns+=250000000;
    start=monotonic_ns();
    assert(rsdk_fetch(statement,1,&op,&result,&error)==RSDK_ERROR);
    assert(error.kind==RSDK_ERR_TIMEOUT && error.oracle_code==1013);
    assert(error.connection_state==RSDK_CONN_READY && result==0);
    assert(monotonic_ns()-start<3000000000u);
    op.deadline_ns=0;
    OK(rsdk_statement_close(statement,&op,&error));
    puts("PASS: cancellation during FETCH RPC with a prefetched first row");
    OK(rsdk_connection_close(connection,RSDK_CLOSE_GRACEFUL,&op,&error));
    puts("PASS: deadline, query/terminate callbacks, pre-cancel, real Oracle error and session reuse");
    return 0;
}
