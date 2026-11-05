/* Private C/Rust contract, draft ABI 1. Native 64-bit C ABI (LP64/LLP64).
 * See docs/STATICLIB_ABI.md. No PostgreSQL or OCI headers are required.
 * M4 adds scoped cancellation to thin connection/query/DML/RETURNING/LOBs.
 * Interruptible transport is not enabled; consult capabilities.
 */
#ifndef ORACLE_RS_FDW_RSDK_H
#define ORACLE_RS_FDW_RSDK_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define RSDK_ABI_VERSION 1u
#define RSDK_OK 0
#define RSDK_EOF 1
#define RSDK_ERROR (-1)
#define RSDK_INVALID_HANDLE 0u

/* Integer constants, never C enums or Rust default-layout enums in the ABI. */
#define RSDK_ERR_ARGUMENT 1u
#define RSDK_ERR_ABI 2u
#define RSDK_ERR_HANDLE 3u
#define RSDK_ERR_UNSUPPORTED 4u
#define RSDK_ERR_CONNECT 5u
#define RSDK_ERR_ORACLE 6u
#define RSDK_ERR_IO 7u
#define RSDK_ERR_PROTOCOL 8u
#define RSDK_ERR_CANCELLED 9u
#define RSDK_ERR_TIMEOUT 10u
#define RSDK_ERR_RESOURCE 11u
#define RSDK_ERR_PANIC 12u
#define RSDK_CONN_NONE 0u
#define RSDK_CONN_READY 1u
#define RSDK_CONN_BROKEN 2u
#define RSDK_TX_IDLE 0u
#define RSDK_TX_ACTIVE 1u
#define RSDK_TX_FAILED 2u
#define RSDK_TX_UNKNOWN 3u
#define RSDK_CANCEL_QUERY 1u
#define RSDK_CANCEL_TIMEOUT 2u
#define RSDK_CANCEL_TERMINATE 4u
#define RSDK_ERROR_TRUNCATED 1u

#define RSDK_CAP_CONNECT (1ull << 0)
#define RSDK_CAP_QUERY (1ull << 1)
#define RSDK_CAP_TRANSACTION (1ull << 2)
#define RSDK_CAP_DML (1ull << 3)
#define RSDK_CAP_RETURNING (1ull << 4)
#define RSDK_CAP_LOB (1ull << 5)
#define RSDK_CAP_CANCEL (1ull << 6)
#define RSDK_CAP_TCPS (1ull << 7)

#define RSDK_TYPE_TEXT 1u
#define RSDK_TYPE_NUMBER 2u
#define RSDK_TYPE_F32 3u
#define RSDK_TYPE_F64 4u
#define RSDK_TYPE_BYTES 5u
#define RSDK_TYPE_DATE 6u
#define RSDK_TYPE_TIMESTAMP 7u
#define RSDK_TYPE_TIMESTAMP_TZ 8u
#define RSDK_TYPE_TIMESTAMP_LTZ 9u
#define RSDK_TYPE_INTERVAL_YM 10u
#define RSDK_TYPE_INTERVAL_DS 11u
#define RSDK_TYPE_CLOB 12u
#define RSDK_TYPE_NCLOB 13u
#define RSDK_TYPE_BLOB 14u
#define RSDK_TYPE_BFILE 15u
#define RSDK_TYPE_LONG 16u
#define RSDK_TYPE_LONG_RAW 17u
#define RSDK_TYPE_XML 18u
#define RSDK_TYPE_UNSUPPORTED 255u
#define RSDK_CHAR_DEFAULT 0u
#define RSDK_CHAR_NATIONAL 1u
#define RSDK_BIND_IN 1u
#define RSDK_BIND_OUT 2u
#define RSDK_BIND_INOUT 3u
#define RSDK_NULL 1u
#define RSDK_COL_NULLABLE 1u
#define RSDK_COL_PRIMARY_KEY 2u
#define RSDK_COL_CHAR_LENGTH 4u
#define RSDK_COL_PRECISION_VALID 8u
#define RSDK_COL_SCALE_VALID 16u
#define RSDK_ISO_READ_COMMITTED 1u
#define RSDK_ISO_READ_ONLY 2u
#define RSDK_ISO_SERIALIZABLE 3u
#define RSDK_STMT_QUERY 1u
#define RSDK_STMT_COMMAND 2u
#define RSDK_STMT_RETURNING 3u
#define RSDK_RESULT_META 1u
#define RSDK_RESULT_ROWS 2u
#define RSDK_RESULT_EXECUTION 3u
#define RSDK_RESULT_BYTES 4u
#define RSDK_RESULT_AFFECTED_VALID 1u
#define RSDK_RESULT_LAST 2u
#define RSDK_TX_ENTER 1u
#define RSDK_TX_SUBCOMMIT 2u
#define RSDK_TX_SUBROLLBACK 3u
#define RSDK_TX_COMMIT 4u
#define RSDK_TX_ROLLBACK 5u
#define RSDK_CLOSE_GRACEFUL 1u
#define RSDK_CLOSE_ABORT 2u
#define RSDK_WAKE_NONE 0u
#define RSDK_WAKE_POSIX_FD 1u
/* Reserved ABI value; unsupported. */
#define RSDK_WAKE_WINDOWS_EVENT 2u
#define RSDK_BYTE_ORDER_LE 1u
#define RSDK_BYTE_ORDER_BE 2u

typedef uint64_t RsdkHandle;
typedef int32_t RsdkStatus;
/* Normal execution context only; no allocation, ERROR/longjmp or reentry.
 * Returns the OR of RSDK_CANCEL_* for THIS operation, never clears PG flags. */
typedef uint32_t (*RsdkCheckCancel)(void *context);

typedef struct RsdkSlice {
    const uint8_t *data;
    uint64_t len;
} RsdkSlice;

typedef struct RsdkAbiInfo {
    uint32_t abi_version;
    uint32_t struct_size;
    uint64_t capabilities;
    uint32_t pointer_bits;
    uint32_t byte_order;
    uint8_t sdk_version[64];
    uint8_t driver_revision[64];
} RsdkAbiInfo;

/* This exact fixed-size envelope is bootstrapped by rsdk_get_abi_info. */
typedef struct RsdkError {
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t kind;
    int32_t oracle_code;
    uint32_t connection_state;
    uint32_t transaction_state;
    uint32_t cancel_reason;
    uint32_t flags;
    uint64_t operation_id;
    uint8_t operation[64];
    uint8_t message[1024];
    uint8_t detail[2048];
} RsdkError;

/* Borrowed for one synchronous call; deadlines are absolute SDK monotonic
 * nanoseconds (rsdk_monotonic_now_ns), 0 = no user deadline.
 * recovery_timeout_ms MUST be nonzero; poll_interval_ms is 1..100.
 * M4 implements NONE/0 polling. Other wake kinds return UNSUPPORTED.
 * See docs/M4_CANCEL.md for cancellation coverage and connect/TLS limits.
 * wake_kind=NONE disables a wake source; cancel callback is still polled.
 * wake_handle is reserved in the current Linux polling implementation.
 */
typedef struct RsdkOperation {
    uint32_t abi_version;
    uint32_t struct_size;
    uint64_t operation_id;
    uint64_t deadline_ns;
    uint32_t recovery_timeout_ms;
    uint32_t poll_interval_ms;
    uint32_t wake_kind;
    uint32_t reserved;
    uint64_t wake_handle;
    RsdkCheckCancel check_cancel;
    void *cancel_context;
} RsdkOperation;

/* Creates ONE physical connection; cache identity belongs to the C bridge. */
typedef struct RsdkConnectOptions {
    uint32_t abi_version;
    uint32_t struct_size;
    RsdkSlice connect_string;
    RsdkSlice username;
    RsdkSlice password;
    RsdkSlice timezone;
    uint32_t isolation;
    uint32_t reserved;
} RsdkConnectOptions;

/* Payload is selected by type; null is independent of empty bytes.
 * f64_value is used only for F32/F64; lob only for fetched LOBs.
 * All other supported non-LOB payloads use bytes. Unused fields MUST be zero.
 */
typedef struct RsdkValue {
    uint32_t type;
    uint32_t flags;
    RsdkSlice bytes;
    double f64_value;
    RsdkHandle lob;
} RsdkValue;

typedef struct RsdkBind {
    RsdkSlice name;
    uint32_t direction;
    uint32_t charset_form;
    uint64_t output_limit_bytes;
    RsdkValue value;
} RsdkBind;

typedef struct RsdkColumn {
    RsdkSlice name;
    RsdkSlice oracle_type_name;
    uint32_t type;
    uint32_t flags;
    int32_t precision;
    int32_t scale;
    uint64_t max_bytes;
    uint64_t max_chars;
} RsdkColumn;

typedef struct RsdkPrepareOptions {
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t statement_kind;
    uint32_t fetch_rows;
    uint64_t lob_prefetch_bytes;
    uint64_t max_long_bytes;
} RsdkPrepareOptions;

/* Borrowed view owned by a result handle; row-major cells[row*ncols+col].
 * Returned pointers are immutable. They survive unrelated API calls, and
 * become invalid ONLY on result_release / parent force destruction.
 */
typedef struct RsdkResultView {
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t kind;
    uint32_t flags;
    uint64_t nrows;
    uint64_t ncols;
    uint64_t affected_rows;
    const RsdkColumn *columns;
    const RsdkValue *cells;
    RsdkSlice bytes;
} RsdkResultView;

/* Explicit Oracle transaction level; level 1 = root, >=2 = PG subtransaction.
 * C bridge assigns the levels; SDK owns savepoint names and remote ordering.
 */
typedef struct RsdkTransaction {
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t action;
    uint32_t level;
} RsdkTransaction;

/* Implemented now. Bootstrap: output size is a separate argument; never read
 * uninitialized output memory. Error reporting is NOT needed for negotiation.
 * On failure (wrong version/size/null), return RSDK_ERROR without writing.
 */
RsdkStatus rsdk_get_abi_info(uint32_t requested_abi, uint32_t info_size,
                           RsdkAbiInfo *info);

/* See docs/M3_TYPES_IMPORT.md and docs/M4_CANCEL.md for current limits.
 * Every non-bootstrap call requires an initialized RsdkError with ABI/size.
 * On success clear the error, preserving its header; on failure populate it.
 * Handle outputs are written 0 on failure; other output structs stay unchanged.
 */
RsdkStatus rsdk_monotonic_now_ns(uint64_t *now_ns, RsdkError *error);
RsdkStatus rsdk_connect(const RsdkConnectOptions *options,
                       const RsdkOperation *op, RsdkHandle *connection, RsdkError *error);
/* ABORT is local-only: shutdown transport before cascading resource release.
 * It ignores op (which may be NULL); it never sends protocol close messages. */
RsdkStatus rsdk_connection_close(RsdkHandle connection, uint32_t mode,
                                const RsdkOperation *op, RsdkError *error);
RsdkStatus rsdk_server_version(RsdkHandle connection, const RsdkOperation *op,
                              uint32_t version[5], RsdkError *error);
RsdkStatus rsdk_prepare(RsdkHandle connection, RsdkSlice sql,
                       const RsdkPrepareOptions *options, const RsdkOperation *op,
                       RsdkHandle *statement, RsdkError *error);
RsdkStatus rsdk_statement_describe(RsdkHandle statement, const RsdkOperation *op,
                                  RsdkHandle *metadata, RsdkError *error);
RsdkStatus rsdk_execute(RsdkHandle statement, const RsdkBind *binds, uint64_t count,
                       const RsdkOperation *op, RsdkHandle *execution, RsdkError *error);
RsdkStatus rsdk_fetch(RsdkHandle statement, uint32_t max_rows,
                     const RsdkOperation *op, RsdkHandle *batch, RsdkError *error);
RsdkStatus rsdk_statement_close(RsdkHandle statement, const RsdkOperation *op,
                               RsdkError *error);
RsdkStatus rsdk_result_view(RsdkHandle result, uint32_t view_size,
                           RsdkResultView *view, RsdkError *error);
RsdkStatus rsdk_result_release(RsdkHandle result, RsdkError *error);
RsdkStatus rsdk_transaction(RsdkHandle connection, const RsdkTransaction *request,
                           const RsdkOperation *op, RsdkError *error);
/* LOB offset/length are BYTES in SDK's byte stream (UTF-8 for CLOB/NCLOB).
 * Forward-only: byte_offset must equal the number of bytes already returned.
 * max_bytes is 4..16777216. Chunks never split a UTF-8 character.
 * Result owns its LOB handles; releasing it invalidates them and their chunks.
 * Release a chunk before reading the next one. Empty chunk + LAST marks EOF.
 */
RsdkStatus rsdk_lob_read(RsdkHandle lob, uint64_t byte_offset, uint64_t max_bytes,
                        const RsdkOperation *op, RsdkHandle *chunk, RsdkError *error);

#ifdef __cplusplus
}
#endif
#endif
