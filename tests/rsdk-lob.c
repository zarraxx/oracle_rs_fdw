/* Live C -> Rust ABI test: UTF-8 chunks, ownership, invalid offsets, stale handles. */
#include "rsdk.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static RsdkSlice text(const char *s) {
    RsdkSlice v = {(const uint8_t *)s, strlen(s)};
    return v;
}
#define OK(call) do { if ((call) != RSDK_OK) { fprintf(stderr, "%s: %s (Oracle %d)\n", error.operation,error.message,error.oracle_code); assert(0); } } while (0)
int main(void) {
    RsdkError error = {0};
    RsdkConnectOptions connect = {0};
    RsdkOperation op = {0};
    RsdkPrepareOptions prepare = {0};
    RsdkHandle connection=0,statement=0,result=0,batch=0,chunk=0,lob=0,unexpected=0;
    RsdkResultView view;
    char output[128];
    uint64_t offset;
    int status;
    const char *types[] = {"TO_CLOB", "TO_NCLOB"};
    unsigned int i;
    error.abi_version=RSDK_ABI_VERSION; error.struct_size=sizeof(error);
    op.abi_version=RSDK_ABI_VERSION; op.struct_size=sizeof(op); op.operation_id=1;
    op.recovery_timeout_ms=1000; op.poll_interval_ms=50;
    connect.abi_version=RSDK_ABI_VERSION; connect.struct_size=sizeof(connect);
    connect.connect_string=text("//127.0.0.1:21521/FREEPDB1");
    connect.username=text("SCOTT"); connect.password=text("tiger");
    connect.isolation=RSDK_ISO_READ_COMMITTED;
    prepare.abi_version=RSDK_ABI_VERSION; prepare.struct_size=sizeof(prepare);
    prepare.statement_kind=RSDK_STMT_QUERY; prepare.fetch_rows=1;
    OK(rsdk_connect(&connect,&op,&connection,&error));
    for (i=0; i<2; i++) {
        char sql[160];
        snprintf(sql,sizeof(sql),"SELECT %s('😀中文😀abc😀') FROM dual",types[i]);
        OK(rsdk_prepare(connection,text(sql),&prepare,&op,&statement,&error));
        OK(rsdk_execute(statement,NULL,0,&op,&result,&error));
        OK(rsdk_result_release(result,&error));
        OK(rsdk_fetch(statement,1,&op,&batch,&error));
        OK(rsdk_result_view(batch,sizeof(view),&view,&error));
        assert(view.nrows==1 && view.ncols==1 && view.cells[0].flags==0);
        lob=view.cells[0].lob; assert(lob!=0);
        offset=0;
        for (;;) {
            status=rsdk_lob_read(lob,offset,4,&op,&chunk,&error);
            assert(status==RSDK_OK || status==RSDK_EOF);
            OK(rsdk_result_view(chunk,sizeof(view),&view,&error));
            assert(view.kind==RSDK_RESULT_BYTES && view.bytes.len<=4);
            assert(offset+view.bytes.len<sizeof(output));
            memcpy(output+offset,view.bytes.data,view.bytes.len);
            offset+=view.bytes.len;
            assert(rsdk_lob_read(lob,offset,4,&op,&unexpected,&error)==RSDK_ERROR);
            assert(error.kind==RSDK_ERR_HANDLE && unexpected==0);
            OK(rsdk_result_release(chunk,&error));
            if (status==RSDK_EOF) break;
            assert(rsdk_lob_read(lob,offset+1,4,&op,&unexpected,&error)==RSDK_ERROR);
            assert(error.kind==RSDK_ERR_ARGUMENT);
        }
        output[offset]=0;
        assert(strcmp(output,"😀中文😀abc😀")==0);
        OK(rsdk_result_release(batch,&error));
        OK(rsdk_result_release(batch,&error));
        assert(rsdk_lob_read(lob,offset,4,&op,&unexpected,&error)==RSDK_ERROR);
        assert(error.kind==RSDK_ERR_HANDLE);
        OK(rsdk_statement_close(statement,&op,&error));
    }
    OK(rsdk_connection_close(connection,RSDK_CLOSE_GRACEFUL,&op,&error));
    puts("PASS: live C ABI LOB streams, 4-byte UTF-8 chunks, ownership and stale handles");
    return 0;
}
