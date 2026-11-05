/* C owns PostgreSQL memory and ERROR/longjmp; Rust owns all driver objects.
 * No PostgreSQL callback is invoked while a Rust stack is active.
 */
#include "postgres.h"
#include "miscadmin.h"
#include "utils/memutils.h"
#include "utils/builtins.h"
#include "utils/fmgrprotos.h"
#include "catalog/pg_type_d.h"
#include "lib/stringinfo.h"
#include "mb/pg_wchar.h"
#include <signal.h>
#include <limits.h>
#include <string.h>
#include "oracle_rs_fdw.h"
#include "include/rsdk.h"

struct rustConnection
{
    RsdkHandle handle;
    char *target, *user, *password, *timezone;
    oraIsoLevel isolation;
    int level;
    struct rustConnection *next;
};
struct oracleSession
{
    struct rustConnection *connection;
    RsdkHandle statement, batch;
    char *import_table, *import_column;
    const struct oraTable *table;
    int is_select;
    unsigned int fetched_rows, current_row;
};
static struct rustConnection *connections = NULL;
static volatile sig_atomic_t cancel_pending = 0;
static uint64_t next_operation = 0;

static void unsupported(const char *operation)
{
    ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                   errmsg("Rust SDK operation is not implemented: %s", operation)));
}
static RsdkSlice slice(const char *text)
{
    RsdkSlice v = {(const uint8_t *)text, text == NULL ? 0 : strlen(text)};
    return v;
}
static RsdkError new_error(void)
{
    RsdkError e = {0};
    e.abi_version = RSDK_ABI_VERSION; e.struct_size = sizeof(e);
    return e;
}
/* Called by Rust only in normal execution context. Never allocate, ERROR,
 * longjmp, reset PG flags, or call back into the SDK here. */
static uint32_t check_cancel(void *context)
{
    uint32_t reason = 0;
    if (ProcDiePending) return RSDK_CANCEL_TERMINATE;
    if (cancel_pending) { cancel_pending = 0; reason = RSDK_CANCEL_QUERY; }
    if (QueryCancelPending && InterruptHoldoffCount == 0 && QueryCancelHoldoffCount == 0 && CritSectionCount == 0)
        reason |= RSDK_CANCEL_QUERY;
    return reason;
}
static RsdkOperation new_operation(void)
{
    RsdkOperation o = {0};
    if (next_operation == UINT64_MAX) unsupported("operation id exhausted");
    o.abi_version = RSDK_ABI_VERSION; o.struct_size = sizeof(o);
    o.operation_id = ++next_operation; o.recovery_timeout_ms = 2000; o.poll_interval_ms = 50;
    o.check_cancel = check_cancel;
    return o;
}
static void raise_sdk_error(const RsdkError *error)
{
    int code = error->kind == RSDK_ERR_ORACLE ? ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION : ERRCODE_FDW_ERROR;
    if (error->connection_state == RSDK_CONN_BROKEN) oracleCloseConnections();
    CHECK_FOR_INTERRUPTS();
    if (error->kind == RSDK_ERR_PANIC)
        ereport(FATAL, (errcode(ERRCODE_FDW_ERROR), errmsg("Rust driver panicked; backend terminated to discard connection state")));
    if (error->kind == RSDK_ERR_UNSUPPORTED) code = ERRCODE_FEATURE_NOT_SUPPORTED;
    if (error->kind == RSDK_ERR_CANCELLED || error->kind == RSDK_ERR_TIMEOUT) code = ERRCODE_QUERY_CANCELED;
    switch (error->oracle_code)
    {
        case 1: code = ERRCODE_UNIQUE_VIOLATION; break;
        case 1400: code = ERRCODE_NOT_NULL_VIOLATION; break;
        case 2290: code = ERRCODE_CHECK_VIOLATION; break;
        case 2291: case 2292: code = ERRCODE_FOREIGN_KEY_VIOLATION; break;
        case 60: code = ERRCODE_T_R_DEADLOCK_DETECTED; break;
        case 8177: code = ERRCODE_T_R_SERIALIZATION_FAILURE; break;
        case 942: code = ERRCODE_FDW_TABLE_NOT_FOUND; break;
    }
    ereport(ERROR, (errcode(code), errmsg("Rust SDK %s failed: %s",
        (const char *)error->operation, (const char *)error->message),
        errdetail("SDK error kind %u, Oracle code %d, operation " UINT64_FORMAT,
                  error->kind, error->oracle_code, error->operation_id)));
}
#define SDK_CHECK(call) do { if ((call) == RSDK_ERROR) raise_sdk_error(&error); } while (0)
static void transaction(struct rustConnection *c, uint32_t action, int level, int silent)
{
    RsdkTransaction tx = {RSDK_ABI_VERSION, sizeof(tx), action, level};
    RsdkOperation op = new_operation();
    RsdkError error = new_error();
    if (rsdk_transaction(c->handle, &tx, &op, &error) != RSDK_OK)
    {
        if (!silent) raise_sdk_error(&error);
        /* An abort callback cannot throw. Retire failed connections; leave the
         * callback argument allocated until explicit cache shutdown. */
        (void)rsdk_connection_close(c->handle, RSDK_CLOSE_ABORT, &op, &error);
        c->handle = 0;
    }
}

oracleSession *oracleGetSession(const char *connectstring, oraIsoLevel isolation_level,
    char *user, char *password, const char *nls_lang, const char *timezone,
    int have_nchar, const char *tablename, int curlevel)
{
    struct rustConnection *c;
    oracleSession *session;
    RsdkConnectOptions options = {0};
    RsdkOperation op = new_operation();
    RsdkError error = new_error();
    RsdkHandle handle = 0;
    const char *target = connectstring;
    MemoryContext old;
    CHECK_FOR_INTERRUPTS();
    if (GetDatabaseEncoding() != PG_UTF8) unsupported("Rust backend currently requires a UTF8 PostgreSQL database");
    if (target == NULL || target[0] == '\0') target = getenv("TWO_TASK");
    if (target == NULL || target[0] == '\0') unsupported("empty dbserver requires TWO_TASK for thin connections");
    if (timezone == NULL) timezone = "";
    if (strncmp(timezone, "ORA_SDTZ=", 9) == 0) timezone += 9;
    for (c = connections; c != NULL; c = c->next)
        if (c->handle != 0 && c->isolation == isolation_level && strcmp(c->target, target) == 0 &&
            strcmp(c->user, user) == 0 && strcmp(c->password, password) == 0 &&
            strcmp(c->timezone, timezone) == 0) break;
    if (c == NULL)
    {
        /* Allocate/register ownership before connecting so PG OOM cannot leak a live handle. */
        old = MemoryContextSwitchTo(TopMemoryContext);
        c = palloc0(sizeof(*c));
        c->target = pstrdup(target); c->user = pstrdup(user);
        c->password = pstrdup(password); c->timezone = pstrdup(timezone);
        c->isolation = isolation_level;
        MemoryContextSwitchTo(old);
        options.abi_version = RSDK_ABI_VERSION; options.struct_size = sizeof(options);
        options.connect_string = slice(target); options.username = slice(user);
        options.password = slice(password); options.timezone = slice(timezone);
        options.isolation = isolation_level == ORA_TRANS_READ_ONLY ? RSDK_ISO_READ_ONLY :
            (isolation_level == ORA_TRANS_SERIALIZABLE ? RSDK_ISO_SERIALIZABLE : RSDK_ISO_READ_COMMITTED);
        oracleRegisterCallback(c);
        c->next = connections; connections = c;
        if (rsdk_connect(&options, &op, &handle, &error) != RSDK_OK)
        {
            connections = c->next; oracleUnregisterCallback(c);
            pfree(c->target); pfree(c->user); pfree(c->password); pfree(c->timezone); pfree(c);
            raise_sdk_error(&error);
        }
        c->handle = handle;
    }
    transaction(c, RSDK_TX_ENTER, curlevel, 0); c->level = curlevel;
    session = palloc0(sizeof(*session)); session->connection = c;
    return session;
}
void oracleEndTransaction(void *arg, int is_commit, int silent)
{
    struct rustConnection *c = arg;
    if (c->handle == 0 || c->level == 0) return;
    transaction(c, is_commit ? RSDK_TX_COMMIT : RSDK_TX_ROLLBACK, 1, silent);
    c->level = 0;
}
void oracleEndSubtransaction(void *arg, int nest_level, int is_commit)
{
    struct rustConnection *c = arg;
    if (c->handle == 0 || c->level < nest_level) return;
    transaction(c, is_commit ? RSDK_TX_SUBCOMMIT : RSDK_TX_SUBROLLBACK, nest_level, 0);
    c->level = nest_level - 1;
}
void oracleCloseConnections(void)
{
    while (connections != NULL)
    {
        struct rustConnection *c = connections;
        RsdkOperation op = new_operation();
        RsdkError error = new_error();
        connections = c->next;
        oracleUnregisterCallback(c);
        (void)rsdk_connection_close(c->handle, RSDK_CLOSE_ABORT, &op, &error);
        pfree(c->target); pfree(c->user); pfree(c->password); pfree(c->timezone); pfree(c);
    }
}
void oracleShutdown(void) { oracleCloseConnections(); }
/* Signal context: only a flag. Rust sends protocol markers in normal context. */
void oracleCancel(void) { cancel_pending = 1; }
int oracleIsStatementOpen(oracleSession *session) { return session->statement != 0; }
static void release_batch(oracleSession *session)
{
    RsdkError error = new_error();
    if (session->batch != 0)
    {
        SDK_CHECK(rsdk_result_release(session->batch, &error));
        session->batch = 0;
    }
}
void oracleCloseStatement(oracleSession *session)
{
    RsdkOperation op = new_operation();
    RsdkError error = new_error();
    if (session->statement == 0) return;
    release_batch(session);
    SDK_CHECK(rsdk_statement_close(session->statement, &op, &error));
    session->statement = 0;
}
static char *quote_name(const char *s)
{
    StringInfoData q;
    initStringInfo(&q);
    if (*s == '(') return pstrdup(s);
    appendStringInfoChar(&q, '"');
    for (; *s; s++) { if (*s == '"') appendStringInfoChar(&q, '"'); appendStringInfoChar(&q, *s); }
    appendStringInfoChar(&q, '"'); return q.data;
}
static RsdkHandle prepare(oracleSession *session, const char *sql, unsigned int rows, uint32_t kind)
{
    RsdkPrepareOptions options = {0};
    RsdkOperation op = new_operation();
    RsdkError error = new_error();
    RsdkHandle statement = 0;
    options.abi_version = RSDK_ABI_VERSION; options.struct_size = sizeof(options);
    options.statement_kind = kind; options.fetch_rows = rows ? rows : 1;
    SDK_CHECK(rsdk_prepare(session->connection->handle, slice(sql), &options, &op, &statement, &error));
    return statement;
}
static oraType column_type(const RsdkColumn *col)
{
    const char *name = (const char *)col->oracle_type_name.data;
    size_t n = col->oracle_type_name.len;
#define TYPE_IS(s) (n == strlen(s) && memcmp(name, s, n) == 0)
    switch (col->type)
    {
        case RSDK_TYPE_TEXT:
            if (TYPE_IS("NCHAR")) return ORA_TYPE_NCHAR;
            if (TYPE_IS("NVARCHAR") || TYPE_IS("NVARCHAR2")) return ORA_TYPE_NVARCHAR2;
            if (TYPE_IS("CHAR")) return ORA_TYPE_CHAR;
            return ORA_TYPE_VARCHAR2;
        case RSDK_TYPE_NUMBER: return ORA_TYPE_NUMBER;
        case RSDK_TYPE_F32: return ORA_TYPE_BINARYFLOAT;
        case RSDK_TYPE_F64: return ORA_TYPE_BINARYDOUBLE;
        case RSDK_TYPE_BYTES: return ORA_TYPE_RAW;
        case RSDK_TYPE_DATE: return ORA_TYPE_DATE;
        case RSDK_TYPE_TIMESTAMP: return ORA_TYPE_TIMESTAMP;
        case RSDK_TYPE_TIMESTAMP_TZ: return ORA_TYPE_TIMESTAMPTZ;
        case RSDK_TYPE_TIMESTAMP_LTZ: return ORA_TYPE_TIMESTAMPLTZ;
        case RSDK_TYPE_CLOB: return ORA_TYPE_CLOB;
        case RSDK_TYPE_NCLOB: return ORA_TYPE_NCLOB;
        case RSDK_TYPE_BLOB: return ORA_TYPE_BLOB;
        case RSDK_TYPE_BFILE: return ORA_TYPE_BFILE;
        case RSDK_TYPE_XML: return ORA_TYPE_XMLTYPE;
        case RSDK_TYPE_LONG: return ORA_TYPE_LONG;
        case RSDK_TYPE_LONG_RAW: return ORA_TYPE_LONGRAW;
        case RSDK_TYPE_INTERVAL_YM: return ORA_TYPE_INTERVALY2M;
        case RSDK_TYPE_INTERVAL_DS: return ORA_TYPE_INTERVALD2S;
        default: return ORA_TYPE_OTHER;
    }
#undef TYPE_IS
}
struct oraTable *oracleDescribe(oracleSession *session, char *dblink, char *schema, char *table,
    char *pgname, long max_long, int *has_geometry)
{
    struct oraTable *reply = palloc0(sizeof(*reply));
    RsdkHandle statement, metadata = 0;
    RsdkOperation op = new_operation();
    RsdkError error = new_error();
    RsdkResultView view;
    StringInfoData name;
    char *sql;
    int i;
    initStringInfo(&name);
    if (schema != NULL) appendStringInfo(&name, "%s.", quote_name(schema));
    appendStringInfoString(&name, quote_name(table));
    if (dblink != NULL) appendStringInfo(&name, "@%s", quote_name(dblink));
    reply->name = name.data; reply->pgname = pgname;
    sql = psprintf("SELECT * FROM %s", name.data);
    statement = prepare(session, sql, 1, RSDK_STMT_QUERY);
    SDK_CHECK(rsdk_statement_describe(statement, &op, &metadata, &error));
    SDK_CHECK(rsdk_result_view(metadata, sizeof(view), &view, &error));
    reply->ncols = view.ncols; reply->cols = palloc0(sizeof(struct oraColumn *) * reply->ncols);
    *has_geometry = 0;
    for (i = 0; i < reply->ncols; i++)
    {
        const RsdkColumn *m = &view.columns[i];
        struct oraColumn *c = palloc0(sizeof(*c));
        char *raw = pnstrdup((const char *)m->name.data, m->name.len);
        c->name = quote_name(raw); c->oratype = column_type(m); c->scale = m->scale;
        /* Buffers use the original convertTuple ABI, including uint16 lengths. */
        c->val_size = (m->type == RSDK_TYPE_TEXT || m->type == RSDK_TYPE_BYTES) ?
            (int)Min((uint64)65535, Max((uint64)4, m->max_bytes * 4 + 1)) : 512;
        switch (c->oratype)
        {
            case ORA_TYPE_CLOB: case ORA_TYPE_NCLOB: case ORA_TYPE_BLOB:
            case ORA_TYPE_BFILE: case ORA_TYPE_XMLTYPE:
                c->val_size = sizeof(RsdkHandle); break;
            case ORA_TYPE_LONG: case ORA_TYPE_LONGRAW:
                c->val_size = max_long + 5; break;
            default: break;
        }
        reply->cols[i] = c;
    }
    SDK_CHECK(rsdk_result_release(metadata, &error));
    SDK_CHECK(rsdk_statement_close(statement, &op, &error));
    return reply;
}
static uint32_t sdk_type(oraType type)
{
    switch (type)
    {
        case ORA_TYPE_VARCHAR2: case ORA_TYPE_CHAR: case ORA_TYPE_NVARCHAR2: case ORA_TYPE_NCHAR: return RSDK_TYPE_TEXT;
        case ORA_TYPE_NUMBER: case ORA_TYPE_FLOAT: return RSDK_TYPE_NUMBER;
        case ORA_TYPE_BINARYFLOAT: return RSDK_TYPE_F32;
        case ORA_TYPE_BINARYDOUBLE: return RSDK_TYPE_F64;
        case ORA_TYPE_RAW: return RSDK_TYPE_BYTES;
        case ORA_TYPE_DATE: return RSDK_TYPE_DATE;
        case ORA_TYPE_TIMESTAMP: return RSDK_TYPE_TIMESTAMP;
        case ORA_TYPE_TIMESTAMPTZ: return RSDK_TYPE_TIMESTAMP_TZ;
        case ORA_TYPE_TIMESTAMPLTZ: return RSDK_TYPE_TIMESTAMP_LTZ;
        case ORA_TYPE_INTERVALY2M: return RSDK_TYPE_INTERVAL_YM;
        case ORA_TYPE_INTERVALD2S: return RSDK_TYPE_INTERVAL_DS;
        case ORA_TYPE_CLOB: case ORA_TYPE_XMLTYPE: return RSDK_TYPE_CLOB;
        case ORA_TYPE_NCLOB: return RSDK_TYPE_NCLOB;
        case ORA_TYPE_BLOB: return RSDK_TYPE_BLOB;
        case ORA_TYPE_BFILE: return RSDK_TYPE_BFILE;
        case ORA_TYPE_LONG: return RSDK_TYPE_LONG;
        case ORA_TYPE_LONGRAW: return RSDK_TYPE_LONG_RAW;
        default: return RSDK_TYPE_UNSUPPORTED;
    }
}
void oraclePrepareQuery(oracleSession *session, const char *query, const struct oraTable *table,
    unsigned int prefetch, unsigned int lob_prefetch)
{
    int i;
    if (session->statement) oracleCloseStatement(session);
    for (i = 0; i < table->ncols; i++)
        if (table->cols[i]->used && sdk_type(table->cols[i]->oratype) == RSDK_TYPE_UNSUPPORTED)
            unsupported("object or GIS column type");
    session->is_select = strncmp(query, "SELECT", 6) == 0;
    session->statement = prepare(session, query, prefetch, session->is_select ? RSDK_STMT_QUERY : RSDK_STMT_COMMAND);
    session->table = table;
    session->fetched_rows = session->current_row = 0;
}
static void copy_cell(struct oraColumn *col, unsigned int row, const RsdkValue *cell)
{
    char *dest = col->val + (Size)row * col->val_size;
    uint64_t length = cell->bytes.len;
    const uint8_t *data = cell->bytes.data;
    char number[64];
    char *local_time = NULL;
    col->val_null[row] = (cell->flags & RSDK_NULL) ? -1 : 0;
    if (cell->flags & RSDK_NULL) { col->val_len[row] = 0; return; }
    if (cell->lob != 0)
    {
        memcpy(dest, &cell->lob, sizeof(cell->lob));
        col->val_len[row] = sizeof(cell->lob);
        return;
    }
    if (col->oratype == ORA_TYPE_LONG || col->oratype == ORA_TYPE_LONGRAW)
    {
        int32 size;
        if (length + 5 > col->val_size)
            ereport(ERROR, (errcode(ERRCODE_STRING_DATA_RIGHT_TRUNCATION), errmsg("Oracle LONG value exceeds max_long")));
        size = (int32)length;
        memcpy(dest, &size, 4);
        if (size) memcpy(dest + 4, data, size);
        dest[4 + size] = 0;
        col->val_len[row] = 0;
        return;
    }
    if (cell->type == RSDK_TYPE_F32 || cell->type == RSDK_TYPE_F64)
    {
        length = snprintf(number, sizeof(number), cell->type == RSDK_TYPE_F32 ? "%.9g" : "%.17g", cell->f64_value);
        data = (const uint8_t *)number;
    }
    /* Thin driver normalizes TIMESTAMP_TZ to UTC. LTZ SELECTs are generated
     * with AT TIME ZONE sessiontimezone; recover that wall time for PG naive
     * timestamp/date mappings before their input functions discard the zone. */
    if (col->oratype == ORA_TYPE_TIMESTAMPLTZ && cell->type == RSDK_TYPE_TIMESTAMP_TZ &&
        (col->pgtype == TIMESTAMPOID || col->pgtype == DATEOID))
    {
        Datum utc = DirectFunctionCall3(timestamptz_in, CStringGetDatum(pnstrdup((const char *)data, length)), ObjectIdGetDatum(InvalidOid), Int32GetDatum(-1));
        Datum local = DirectFunctionCall1(timestamptz_timestamp, utc);
        local_time = DatumGetCString(DirectFunctionCall1(timestamp_out, local));
        data = (const uint8_t *)local_time; length = strlen(local_time);
    }
    if (cell->type == RSDK_TYPE_BYTES && col->pgtype == UUIDOID)
    {
        static const char hex[] = "0123456789ABCDEF";
        uint64_t j;
        if (length * 2 + 1 > col->val_size) unsupported("RAW UUID buffer size");
        for (j = 0; j < length; j++) { dest[2*j] = hex[data[j] >> 4]; dest[2*j+1] = hex[data[j] & 15]; }
        length *= 2; dest[length] = 0;
    }
    else
    {
        if (length + 1 > col->val_size || length > UINT16_MAX) unsupported("scalar result exceeds C ABI buffer size");
        if (length) memcpy(dest, data, length);
        dest[length] = 0;
    }
    col->val_len[row] = (uint16)length;
    if (local_time != NULL) pfree(local_time);
}
static unsigned int copy_rows(oracleSession *session, RsdkHandle result)
{
    RsdkResultView view;
    RsdkError error = new_error();
    uint64_t row;
    int col, position;
    const struct oraTable *table = session->table;
    SDK_CHECK(rsdk_result_view(result, sizeof(view), &view, &error));
    for (row = 0; row < view.nrows; row++)
    {
        position = 0;
        for (col = 0; col < table->ncols; col++)
            if (table->cols[col]->used)
            {
                if (position >= view.ncols) unsupported("result column count mismatch");
                copy_cell(table->cols[col], row, &view.cells[row * view.ncols + position++]);
            }
    }
    session->batch = result;
    return view.nrows;
}
unsigned int oracleFetchNext(oracleSession *session, unsigned int prefetch)
{
    RsdkHandle batch = 0;
    RsdkOperation op = new_operation();
    RsdkError error = new_error();
    CHECK_FOR_INTERRUPTS();
    if (session->current_row < session->fetched_rows) return ++session->current_row;
    release_batch(session);
    SDK_CHECK(rsdk_fetch(session->statement, prefetch, &op, &batch, &error));
    CHECK_FOR_INTERRUPTS();
    session->fetched_rows = copy_rows(session, batch);
    session->current_row = session->fetched_rows ? 1 : 0;
    return session->current_row;
}
unsigned int oracleExecuteQuery(oracleSession *session, const struct oraTable *table,
    struct paramDesc *params, unsigned int prefetch)
{
    struct paramDesc *p;
    RsdkBind *binds;
    RsdkHandle execution = 0;
    RsdkOperation op = new_operation();
    RsdkError error = new_error();
    RsdkResultView view;
    int count = 0, i = 0;
    uint64_t affected;
    CHECK_FOR_INTERRUPTS();
    for (p = params; p; p = p->next) count++;
    binds = palloc0(sizeof(*binds) * count);
    for (p = params; p; p = p->next, i++)
    {
        RsdkBind *b = &binds[i];
        if (p->colnum >= 0 && sdk_type(table->cols[p->colnum]->oratype) == RSDK_TYPE_UNSUPPORTED)
            unsupported("object or GIS input column type");
        b->name = slice(p->name); b->direction = p->bindType == BIND_OUTPUT ? RSDK_BIND_OUT : RSDK_BIND_IN;
        b->value.type = p->bindType == BIND_NUMBER ? RSDK_TYPE_NUMBER : RSDK_TYPE_TEXT;
        b->value.bytes = slice(NULL);
        if (p->bindType == BIND_OUTPUT)
        {
            struct oraColumn *col = table->cols[p->colnum];
            b->value.type = sdk_type(col->oratype); b->value.bytes = slice(NULL);
            b->output_limit_bytes = col->val_size;
        }
        else if (p->value == NULL) b->value.flags = RSDK_NULL;
        else if (p->bindType == BIND_LONGRAW || p->bindType == BIND_LONG)
        {
            b->value.type = p->bindType == BIND_LONGRAW ? RSDK_TYPE_BYTES : RSDK_TYPE_TEXT;
            b->value.bytes.data = (const uint8_t *)p->value + 4;
            b->value.bytes.len = *(int32 *)p->value;
        }
        else if (p->bindType == BIND_GEOMETRY) unsupported("GIS bind");
        else b->value.bytes = slice(p->value);
        if (p->bindType != BIND_OUTPUT && p->colnum >= 0)
        {
            oraType type = table->cols[p->colnum]->oratype;
            if (type == ORA_TYPE_CLOB || type == ORA_TYPE_NCLOB || type == ORA_TYPE_BLOB || type == ORA_TYPE_XMLTYPE)
                b->value.type = sdk_type(type);
        }
    }
    release_batch(session);
    SDK_CHECK(rsdk_execute(session->statement, binds, count, &op, &execution, &error));
    pfree(binds);
    CHECK_FOR_INTERRUPTS();
    if (session->is_select)
    {
        SDK_CHECK(rsdk_result_release(execution, &error));
        session->fetched_rows = session->current_row = 0;
        return 0;
    }
    SDK_CHECK(rsdk_result_view(execution, sizeof(view), &view, &error));
    affected = view.affected_rows;
    if (view.nrows > 1) unsupported("DML RETURNING more than one row per FDW iteration");
    if (view.nrows) (void)copy_rows(session, execution);
    else SDK_CHECK(rsdk_result_release(execution, &error));
    if (affected > UINT_MAX) unsupported("affected row count exceeds oracle_utils ABI");
    return (unsigned int)affected;
}
void oracleExecuteCall(oracleSession *session, char * const sql)
{
    RsdkHandle statement = prepare(session, sql, 1, RSDK_STMT_COMMAND), result = 0;
    RsdkOperation op = new_operation();
    RsdkError error = new_error();
    SDK_CHECK(rsdk_execute(statement, NULL, 0, &op, &result, &error));
    SDK_CHECK(rsdk_result_release(result, &error));
    SDK_CHECK(rsdk_statement_close(statement, &op, &error));
}
void oracleServerVersion(oracleSession *session, int *major, int *minor, int *update, int *patch, int *port_patch)
{
    uint32_t version[5];
    RsdkOperation op = new_operation();
    RsdkError error = new_error();
    SDK_CHECK(rsdk_server_version(session->connection->handle, &op, version, &error));
    *major = version[0]; *minor = version[1]; *update = version[2]; *patch = version[3]; *port_patch = version[4];
}
/* Parse without execution, then read the real library-cache plan, as OCI did. */
void oracleExplain(oracleSession *session, const char *query, int *nrows, char ***plan)
{
    const char *id_sql = "SELECT sql_id, child_number FROM (SELECT sql_id, child_number FROM v$sql WHERE sql_text LIKE :sql ORDER BY last_active_time DESC) WHERE rownum=1";
    const char *plan_sql =
        "SELECT rtrim(lpad(' ',2*level-2)||operation||' '||options||' '||object_name||' '"
        "||CASE WHEN access_predicates IS NULL THEN NULL ELSE '(condition '||access_predicates||')' END"
        "||' '||CASE WHEN filter_predicates IS NULL THEN NULL ELSE '(filter '||filter_predicates||')' END)"
        " FROM v$sql_plan"
        " CONNECT BY prior id = parent_id AND prior sql_id = sql_id AND prior child_number = child_number"
        " START WITH id=0 AND sql_id=:sql_id AND child_number=:child_number ORDER BY id";
    RsdkHandle statement, result = 0;
    RsdkOperation op = new_operation();
    RsdkError error = new_error();
    RsdkResultView view;
    RsdkBind binds[2] = {{0}};
    char *prefix, *sql_id, *child;
    const char *end = strchr(query + 7, ' ');
    uint64_t row;
    uint32_t last;
    if (end == NULL) unsupported("EXPLAIN query prefix");
    prefix = psprintf("%.*s%%", (int)(end - query), query);
    statement = prepare(session, query, 64, RSDK_STMT_QUERY);
    SDK_CHECK(rsdk_statement_describe(statement, &op, &result, &error));
    SDK_CHECK(rsdk_result_release(result, &error));
    SDK_CHECK(rsdk_statement_close(statement, &op, &error));
    statement = prepare(session, id_sql, 1, RSDK_STMT_QUERY);
    binds[0].name = slice("sql"); binds[0].direction = RSDK_BIND_IN;
    binds[0].value.type = RSDK_TYPE_TEXT; binds[0].value.bytes = slice(prefix);
    SDK_CHECK(rsdk_execute(statement, binds, 1, &op, &result, &error));
    SDK_CHECK(rsdk_result_release(result, &error));
    SDK_CHECK(rsdk_fetch(statement, 1, &op, &result, &error));
    SDK_CHECK(rsdk_result_view(result, sizeof(view), &view, &error));
    if (view.nrows != 1) unsupported("Oracle plan not found in V$SQL");
    sql_id = pnstrdup((const char *)view.cells[0].bytes.data, view.cells[0].bytes.len);
    child = pnstrdup((const char *)view.cells[1].bytes.data, view.cells[1].bytes.len);
    SDK_CHECK(rsdk_result_release(result, &error));
    SDK_CHECK(rsdk_statement_close(statement, &op, &error));
    statement = prepare(session, plan_sql, 64, RSDK_STMT_QUERY);
    binds[0].name = slice("sql_id"); binds[0].value.bytes = slice(sql_id);
    binds[1].name = slice("child_number"); binds[1].direction = RSDK_BIND_IN;
    binds[1].value.type = RSDK_TYPE_NUMBER; binds[1].value.bytes = slice(child);
    SDK_CHECK(rsdk_execute(statement, binds, 2, &op, &result, &error));
    SDK_CHECK(rsdk_result_release(result, &error));
    *nrows = 0; *plan = NULL;
    do
    {
        SDK_CHECK(rsdk_fetch(statement, 64, &op, &result, &error));
        SDK_CHECK(rsdk_result_view(result, sizeof(view), &view, &error));
        last = view.flags & RSDK_RESULT_LAST;
        for (row = 0; row < view.nrows; row++)
        {
            *plan = *nrows ? repalloc(*plan, sizeof(char *) * (*nrows + 1)) : palloc(sizeof(char *));
            (*plan)[(*nrows)++] = pnstrdup((const char *)view.cells[row].bytes.data, view.cells[row].bytes.len);
        }
        SDK_CHECK(rsdk_result_release(result, &error));
    } while (!last);
    SDK_CHECK(rsdk_statement_close(statement, &op, &error));
}

void oracleGetLob(oracleSession *session, void *locptr, oraType type, char **value, long *length)
{
    RsdkHandle lob, chunk = 0;
    RsdkOperation op = new_operation();
    RsdkError error = new_error();
    RsdkResultView view;
    StringInfoData data;
    uint32_t last;
    memcpy(&lob, locptr, sizeof(lob));
    initStringInfo(&data);
    do
    {
        CHECK_FOR_INTERRUPTS();
        SDK_CHECK(rsdk_lob_read(lob, data.len, 65536, &op, &chunk, &error));
        SDK_CHECK(rsdk_result_view(chunk, sizeof(view), &view, &error));
        last = view.flags & RSDK_RESULT_LAST;
        /* StringInfo enforces MaxAllocSize and preserves embedded binary NULs. */
        appendBinaryStringInfo(&data, (const char *)view.bytes.data, view.bytes.len);
        SDK_CHECK(rsdk_result_release(chunk, &error));
    } while (!last);
    *value = data.data; *length = data.len;
}
void oracleClientVersion(int *major, int *minor, int *update, int *patch, int *port_patch)
{
    /* Internal sentinel only. SQL diagnostics never label it as OCI. */
    *major = *minor = *update = *patch = *port_patch = 0;
}

void *oracleGetGeometryType(oracleSession *session) { unsupported("GIS"); return NULL; }
int oracleGetImportColumn(oracleSession *session, char *dblink, char *schema, char *limit_to,
    char **tabname, char **colname, oraType *type, int *charlen, int *precision, int *scale,
    int *nullable, int *key, int skip_tables, int skip_views, int skip_matviews)
{
	const char * const column_query_template =
		"SELECT col.table_name, col.column_name, col.data_type, col.data_type_owner,\n"
		"       col.char_length, col.data_precision, col.data_scale, col.nullable,\n"
		"       CASE WHEN primkey_col.position IS NOT NULL THEN 1 ELSE 0 END AS primary_key\n"
		"FROM all_tab_columns%s col,\n"
		"     (SELECT con.table_name, cons_col.column_name, cons_col.position\n"
		"      FROM all_constraints%s con, all_cons_columns%s cons_col\n"
		"      WHERE con.owner = cons_col.owner AND con.table_name = cons_col.table_name\n"
		"        AND con.constraint_name = cons_col.constraint_name\n"
		"        AND con.constraint_type = 'P' AND con.owner = :nsp) primkey_col,\n"
		"     (SELECT owner, object_name,\n"
		"             /* materialized views show up as TABLE and as MATERIALIZED VIEW */\n"
		"             min(object_type) AS object_type\n"
		"           FROM all_objects%s\n"
		"           WHERE object_type <> 'INDEX'\n"
		"           GROUP BY owner, object_name) obj\n"
		"WHERE col.table_name = primkey_col.table_name(+)\n"
		"  AND col.column_name = primkey_col.column_name(+)\n"
		"  AND col.owner = :nsp\n"
		"  AND col.table_name = obj.object_name AND obj.owner = :nsp\n"
		"  AND obj.object_type IN ('silly'%s)\n"
		"%s%s%sORDER BY col.table_name, col.column_id";
    RsdkHandle result = 0;
    RsdkOperation op = new_operation();
    RsdkError error = new_error();
    RsdkResultView view;
    RsdkBind bind = {0};
    char *typename, *typeowner;
    bind.name = slice("nsp"); bind.direction = RSDK_BIND_IN;
    bind.value.type = RSDK_TYPE_TEXT; bind.value.bytes = slice(schema);
    if (session->statement == 0)
    {
        char *suffix = dblink == NULL ? "" : psprintf("@%s", quote_name(dblink));
        char *sql;
        StringInfoData objects;
        int count;
        /* Check the same remote database as the dictionary query. */
        sql = psprintf("SELECT COUNT(*) FROM all_users%s WHERE username=:nsp", suffix);
        session->statement = prepare(session, sql, 1, RSDK_STMT_QUERY);
        SDK_CHECK(rsdk_execute(session->statement, &bind, 1, &op, &result, &error));
        SDK_CHECK(rsdk_result_release(result, &error));
        SDK_CHECK(rsdk_fetch(session->statement, 1, &op, &result, &error));
        SDK_CHECK(rsdk_result_view(result, sizeof(view), &view, &error));
        if (view.nrows != 1) unsupported("invalid schema existence result");
        count = atoi(pnstrdup((const char *)view.cells[0].bytes.data, view.cells[0].bytes.len));
        SDK_CHECK(rsdk_result_release(result, &error));
        oracleCloseStatement(session);
        if (count == 0) return -1;
        initStringInfo(&objects);
        if (!skip_tables) appendStringInfoString(&objects, ", 'TABLE'");
        if (!skip_views) appendStringInfoString(&objects, ", 'VIEW'");
        if (!skip_matviews) appendStringInfoString(&objects, ", 'MATERIALIZED VIEW'");
        sql = psprintf(column_query_template, suffix, suffix, suffix, suffix, objects.data,
            limit_to == NULL ? "" : "  AND upper(col.table_name) IN (",
            limit_to == NULL ? "" : limit_to, limit_to == NULL ? "" : ")\n");
        session->statement = prepare(session, sql, 50, RSDK_STMT_QUERY);
        SDK_CHECK(rsdk_execute(session->statement, &bind, 1, &op, &result, &error));
        SDK_CHECK(rsdk_result_release(result, &error));
    }
    SDK_CHECK(rsdk_fetch(session->statement, 1, &op, &result, &error));
    SDK_CHECK(rsdk_result_view(result, sizeof(view), &view, &error));
    if (view.nrows == 0)
    {
        SDK_CHECK(rsdk_result_release(result, &error));
        oracleCloseStatement(session);
        return 0;
    }
    if (view.ncols != 9) unsupported("invalid import dictionary result");
    if (session->import_table) pfree(session->import_table);
    if (session->import_column) pfree(session->import_column);
#define IMPORT_TEXT(i) ((view.cells[i].flags & RSDK_NULL) ? pstrdup("") : pnstrdup((const char *)view.cells[i].bytes.data, view.cells[i].bytes.len))
#define IMPORT_INT(i) ((view.cells[i].flags & RSDK_NULL) ? 0 : atoi(IMPORT_TEXT(i)))
    *tabname = session->import_table = IMPORT_TEXT(0);
    *colname = session->import_column = IMPORT_TEXT(1);
    typename = IMPORT_TEXT(2); typeowner = IMPORT_TEXT(3);
    *charlen = IMPORT_INT(4); *precision = IMPORT_INT(5); *scale = IMPORT_INT(6);
    *nullable = view.cells[7].bytes.len == 1 && view.cells[7].bytes.data[0] == 'Y';
    *key = IMPORT_INT(8);
#undef IMPORT_TEXT
#undef IMPORT_INT
		/* figure out correct data type */
		if (strncmp(typename, "VARCHAR", 7) == 0)
			*type = ORA_TYPE_VARCHAR2;
		else if (strcmp(typename, "NUMBER") == 0)
			*type = ORA_TYPE_NUMBER;
		else if (strcmp(typename, "DATE") == 0)
			*type = ORA_TYPE_DATE;
		else if (strcmp(typename, "CHAR") == 0)
			*type = ORA_TYPE_CHAR;
		else if (strncmp(typename, "TIMESTAMP", 9) == 0)
		{
			if (strlen(typename) < 17)
				*type = ORA_TYPE_TIMESTAMP;
			else
				*type = ORA_TYPE_TIMESTAMPTZ;
		}
		else if (strcmp(typename, "RAW") == 0)
			*type = ORA_TYPE_RAW;
		else if (strcmp(typename, "BLOB") == 0)
			*type = ORA_TYPE_BLOB;
		else if (strcmp(typename, "CLOB") == 0)
			*type = ORA_TYPE_CLOB;
		else if (strcmp(typename, "NCLOB") == 0)
			*type = ORA_TYPE_NCLOB;
		else if (strcmp(typename, "BFILE") == 0)
			*type = ORA_TYPE_BFILE;
		else if (strcmp(typename, "LONG") == 0)
			*type = ORA_TYPE_LONG;
		else if (strcmp(typename, "LONG RAW") == 0)
			*type = ORA_TYPE_LONGRAW;
		else if (strcmp(typename, "SDO_GEOMETRY") == 0
				&& typeowner[0] != 0 && strcmp(typeowner, "MDSYS") == 0)
			*type = ORA_TYPE_GEOMETRY;
		else if (strcmp(typename, "XMLTYPE") == 0
				&& typeowner[0] != 0
				&& (strcmp(typeowner, "PUBLIC") == 0 || strcmp(typeowner, "SYS") == 0))
			*type = ORA_TYPE_XMLTYPE;
		else if (strcmp(typename, "FLOAT") == 0)
			*type = ORA_TYPE_FLOAT;
		else if (strncmp(typename, "NVARCHAR", 8) == 0)
			*type = ORA_TYPE_NVARCHAR2;
		else if (strcmp(typename, "NCHAR") == 0)
			*type = ORA_TYPE_NCHAR;
		else if (strncmp(typename, "INTERVAL DAY", 12) == 0)
			*type = ORA_TYPE_INTERVALD2S;
		else if (strncmp(typename, "INTERVAL YEAR", 13) == 0)
			*type = ORA_TYPE_INTERVALY2M;
		else if (strcmp(typename, "BINARY_FLOAT") == 0)
			*type = ORA_TYPE_BINARYFLOAT;
		else if (strcmp(typename, "BINARY_DOUBLE") == 0)
			*type = ORA_TYPE_BINARYDOUBLE;
		else
			*type = ORA_TYPE_OTHER;

    pfree(typename); pfree(typeowner);
    SDK_CHECK(rsdk_result_release(result, &error));
    return 1;
}

/* GIS implementation is not linked on the Rust path. */
ora_geometry *oracleEWKBToGeom(oracleSession *s, unsigned int length, char *data) { unsupported("GIS"); return NULL; }
unsigned int oracleGetEWKBLen(oracleSession *s, ora_geometry *g) { unsupported("GIS"); return 0; }
char *oracleFillEWKB(oracleSession *s, ora_geometry *g, unsigned int size, char *dest) { unsupported("GIS"); return NULL; }
void oracleGeometryFree(oracleSession *s, ora_geometry *g) { unsupported("GIS"); }
void oracleGeometryAlloc(oracleSession *s, ora_geometry *g) { unsupported("GIS"); }
