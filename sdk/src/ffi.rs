//! Synchronous, panic-contained ABI entrypoints. No PostgreSQL calls here.
use crate::{
    abi::*,
    driver::*,
    error::{self, Error},
    handle::Registry,
};
use std::{cell::RefCell, io::Read, mem::size_of, sync::OnceLock, time::Instant};
const CONNECTION: u32 = 1;
const STATEMENT: u32 = 2;
const RESULT: u32 = 3;
const LOB: u32 = 4;
enum Object {
    Connection(ConnectionState),
    Statement(StatementState),
    Result(ResultData),
    Lob(LobState),
}
thread_local! { static OBJECTS: RefCell<Registry<Object>> = RefCell::new(Registry::default()); }
fn argument(message: &str) -> Error {
    Error::new(RSDK_ERR_ARGUMENT, message)
}
pub(crate) unsafe fn bytes<'a>(slice: RsdkSlice) -> Result<&'a [u8], Error> {
    if slice.len == 0 {
        return Ok(&[]);
    }
    if slice.data.is_null() || slice.len > isize::MAX as u64 {
        return Err(argument("invalid slice"));
    }
    Ok(unsafe { std::slice::from_raw_parts(slice.data, slice.len as usize) })
}
pub(crate) unsafe fn utf8<'a>(slice: RsdkSlice) -> Result<&'a str, Error> {
    let bytes = unsafe { bytes(slice)? };
    if bytes.contains(&0) {
        return Err(argument("embedded NUL in text"));
    }
    std::str::from_utf8(bytes).map_err(|_| argument("invalid UTF-8 text"))
}
fn now() -> Result<u64, Error> {
    static EPOCH: OnceLock<Instant> = OnceLock::new();
    u64::try_from(EPOCH.get_or_init(Instant::now).elapsed().as_nanos() + 1)
        .map_err(|_| Error::new(RSDK_ERR_RESOURCE, "clock overflow"))
}
unsafe fn operation(op: *const RsdkOperation) -> Result<Operation, Error> {
    if op.is_null() {
        return Err(argument("missing operation"));
    }
    let op = unsafe { &*op };
    if op.abi_version != RSDK_ABI_VERSION || op.struct_size as usize != size_of::<RsdkOperation>() {
        return Err(Error::new(RSDK_ERR_ABI, "operation ABI mismatch"));
    }
    if op.operation_id == 0
        || op.reserved != 0
        || op.recovery_timeout_ms == 0
        || !(1..=100).contains(&op.poll_interval_ms)
    {
        return Err(argument("invalid operation settings"));
    }
    // Polling mode is portable; OS wake handles are reserved for a later adapter.
    if op.wake_kind != RSDK_WAKE_NONE || op.wake_handle != 0 {
        return Err(Error::new(
            RSDK_ERR_UNSUPPORTED,
            "OS wake handles are not supported; use the polling callback",
        ));
    }
    let deadline = if op.deadline_ns == 0 {
        None
    } else {
        let remaining = op.deadline_ns.saturating_sub(now()?);
        Some(
            Instant::now()
                .checked_add(std::time::Duration::from_nanos(remaining))
                .ok_or_else(|| argument("deadline overflow"))?,
        )
    };
    let callback = op.check_cancel.map(|check| {
        let context = op.cancel_context;
        Box::new(move || unsafe { check(context) }) as oracledb::interrupt::CancelCheck
    });
    let guard = oracledb::interrupt::InterruptGuard::new(
        callback,
        deadline,
        std::time::Duration::from_millis(op.poll_interval_ms.into()),
        std::time::Duration::from_millis(op.recovery_timeout_ms.into()),
    );
    let control = Operation {
        id: op.operation_id,
        guard,
    };
    if let Err(error) = oracledb::interrupt::check() {
        return control.finish(Err(driver_error(error)));
    }
    Ok(control)
}
struct Operation {
    id: u64,
    guard: oracledb::interrupt::InterruptGuard,
}
impl Operation {
    fn finish<T>(&self, result: Result<T, Error>) -> Result<T, Error> {
        let status = self.guard.status();
        if status.reason == 0 {
            return result.map_err(|mut e| {
                e.operation_id = self.id;
                e
            });
        }
        let mut error = match result {
            Err(e) => e,
            Ok(_) => Error::new(RSDK_ERR_CANCELLED, "operation cancelled"),
        };
        error.kind = if status.reason & RSDK_CANCEL_TIMEOUT != 0
            && status.reason & RSDK_CANCEL_TERMINATE == 0
        {
            RSDK_ERR_TIMEOUT
        } else {
            RSDK_ERR_CANCELLED
        };
        error.cancel_reason = status.reason;
        error.operation_id = self.id;
        error.connection_state = if error.uncertain_commit
            || (error.kind == RSDK_ERR_ORACLE && error.connection_state == RSDK_CONN_BROKEN)
            || status.failed
            || (status.in_flight && !status.recovered)
        {
            RSDK_CONN_BROKEN
        } else {
            RSDK_CONN_READY
        };
        error.transaction_state = if error.connection_state == RSDK_CONN_BROKEN {
            RSDK_TX_UNKNOWN
        } else {
            RSDK_TX_ACTIVE
        };
        if error.message.is_empty() {
            error.message = "operation cancelled".into();
        }
        Err(error)
    }
}

unsafe fn call(
    error: *mut RsdkError,
    name: &str,
    op: *const RsdkOperation,
    body: impl FnOnce(&mut Registry<Object>) -> Result<i32, Error>,
) -> i32 {
    unsafe {
        error::boundary(error, name, || {
            let control = operation(op)?;
            control.finish(OBJECTS.with(|r| body(&mut r.borrow_mut())))
        })
    }
}
fn conn(r: &Registry<Object>, h: u64) -> Result<&ConnectionState, Error> {
    match r.get(h, CONNECTION)? {
        Object::Connection(c) => Ok(c),
        _ => unreachable!(),
    }
}
fn stmt(r: &Registry<Object>, h: u64) -> Result<&StatementState, Error> {
    match r.get(h, STATEMENT)? {
        Object::Statement(s) => Ok(s),
        _ => unreachable!(),
    }
}
fn insert_result(
    r: &mut Registry<Object>,
    parent: u64,
    mut data: ResultData,
) -> Result<u64, Error> {
    oracledb::interrupt::check().map_err(driver_error)?;
    let lobs = std::mem::take(&mut data.pending_lobs);
    let result = r.insert(RESULT, parent, Object::Result(data))?;
    for (index, lob) in lobs {
        let handle = match r.insert(LOB, result, Object::Lob(LobState { lob, offset: 0 })) {
            Ok(h) => h,
            Err(e) => {
                r.release_tree(result, RESULT)?;
                return Err(e);
            }
        };
        if let Object::Result(data) = r.get_mut(result, RESULT)? {
            data.cells[index].lob = handle;
        }
    }
    Ok(result)
}
fn no_results(r: &Registry<Object>, h: u64) -> Result<(), Error> {
    if !r.children(h).is_empty() {
        return Err(Error::new(
            RSDK_ERR_HANDLE,
            "release statement results first",
        ));
    }
    Ok(())
}
unsafe fn output(out: *mut u64) -> Result<(), Error> {
    if out.is_null() {
        return Err(argument("null handle output"));
    }
    unsafe { out.write(0) };
    Ok(())
}
/// # Safety
/// Pointers must satisfy the initialized storage and disjoint borrowing contract in rsdk.h.
#[no_mangle]
pub unsafe extern "C" fn rsdk_monotonic_now_ns(out: *mut u64, error: *mut RsdkError) -> i32 {
    unsafe {
        error::boundary(error, "monotonic_now_ns", || {
            if out.is_null() {
                return Err(argument("null clock output"));
            }
            out.write(now()?);
            Ok(RSDK_OK)
        })
    }
}
/// # Safety
/// Pointers must satisfy the initialized storage and disjoint borrowing contract in rsdk.h.
#[no_mangle]
pub unsafe extern "C" fn rsdk_connect(
    options: *const RsdkConnectOptions,
    op: *const RsdkOperation,
    out: *mut u64,
    error: *mut RsdkError,
) -> i32 {
    unsafe {
        error::boundary(error, "connect", || {
            output(out)?;
            let control = operation(op)?;
            let connect = || {
                if options.is_null() {
                    return Err(argument("missing connection options"));
                }
                let o = &*options;
                if o.abi_version != RSDK_ABI_VERSION
                    || o.struct_size as usize != size_of::<RsdkConnectOptions>()
                {
                    return Err(Error::new(RSDK_ERR_ABI, "connection options ABI mismatch"));
                }
                if o.reserved != 0
                    || !matches!(
                        o.isolation,
                        RSDK_ISO_READ_COMMITTED | RSDK_ISO_READ_ONLY | RSDK_ISO_SERIALIZABLE
                    )
                {
                    return Err(argument("invalid connection options"));
                }
                let target = utf8(o.connect_string)?;
                if target.is_empty() {
                    return Err(argument(
                        "empty connect string (C bridge must resolve TWO_TASK)",
                    ));
                }
                let config = oracledb::Config::default()
                    .set_connect_string(target)
                    .map_err(driver_error)?
                    .set_credentials(utf8(o.username)?, utf8(o.password)?);
                let connection = oracledb::connect(config).map_err(driver_error)?;
                for sql in ["ALTER SESSION SET NLS_NUMERIC_CHARACTERS = '.,'", "ALTER SESSION SET NLS_DATE_FORMAT = 'YYYY-MM-DD HH24:MI:SS BC'",
                "ALTER SESSION SET NLS_TIMESTAMP_FORMAT = 'YYYY-MM-DD HH24:MI:SS.FF9 BC'",
                "ALTER SESSION SET NLS_TIMESTAMP_TZ_FORMAT = 'YYYY-MM-DD HH24:MI:SS.FF9TZH:TZM BC'"] {
                connection.execute(sql, &[]).map_err(driver_error)?;
            }
                let timezone = match utf8(o.timezone)? {
                    "Etc/UTC" | "Etc/GMT" => "UTC",
                    zone => zone,
                };
                if !timezone.is_empty() {
                    connection
                        .execute(
                            &format!(
                                "ALTER SESSION SET TIME_ZONE = '{}'",
                                timezone.replace('\'', "''")
                            ),
                            &[],
                        )
                        .map_err(driver_error)?;
                }
                oracledb::interrupt::check().map_err(driver_error)?;
                OBJECTS.with(|r| {
                    r.borrow_mut().insert(
                        CONNECTION,
                        0,
                        Object::Connection(ConnectionState {
                            connection,
                            isolation: o.isolation,
                            level: 0,
                        }),
                    )
                })
            };
            let h = control.finish(connect())?;
            out.write(h);
            Ok(RSDK_OK)
        })
    }
}
/// # Safety
/// Pointers must satisfy the initialized storage and disjoint borrowing contract in rsdk.h.
#[no_mangle]
pub unsafe extern "C" fn rsdk_prepare(
    connection: u64,
    sql: RsdkSlice,
    options: *const RsdkPrepareOptions,
    op: *const RsdkOperation,
    out: *mut u64,
    error: *mut RsdkError,
) -> i32 {
    unsafe {
        error::boundary(error, "prepare", || {
            output(out)?;
            let control = operation(op)?;
            if options.is_null() {
                return Err(argument("missing prepare options"));
            }
            let o = &*options;
            if o.abi_version != RSDK_ABI_VERSION
                || o.struct_size as usize != size_of::<RsdkPrepareOptions>()
            {
                return Err(Error::new(RSDK_ERR_ABI, "prepare ABI mismatch"));
            }
            if o.fetch_rows == 0
                || !matches!(
                    o.statement_kind,
                    RSDK_STMT_QUERY | RSDK_STMT_COMMAND | RSDK_STMT_RETURNING
                )
            {
                return Err(argument("invalid prepare settings"));
            }
            let sql = utf8(sql)?.to_owned();
            control.finish(OBJECTS.with(|r| {
                let mut r = r.borrow_mut();
                conn(&r, connection)?;
                let h = r.insert(
                    STATEMENT,
                    connection,
                    Object::Statement(StatementState {
                        connection,
                        sql,
                        fetch_rows: o.fetch_rows,
                        cursor: None,
                    }),
                )?;
                out.write(h);
                Ok(RSDK_OK)
            }))
        })
    }
}
/// # Safety
/// Pointers must satisfy the initialized storage and disjoint borrowing contract in rsdk.h.
#[no_mangle]
pub unsafe extern "C" fn rsdk_statement_describe(
    statement: u64,
    op: *const RsdkOperation,
    out: *mut u64,
    error: *mut RsdkError,
) -> i32 {
    unsafe {
        error::boundary(error, "statement_describe", || {
            output(out)?;
            call_result(op, |r| {
                no_results(r, statement)?;
                let s = stmt(r, statement)?;
                let mut prepared = conn(r, s.connection)?
                    .connection
                    .statement(&s.sql)
                    .map_err(driver_error)?
                    .fetch_lobs()
                    .build()
                    .map_err(driver_error)?;
                // Only SELECT may be described: the driver parse API executes DDL.
                if !prepared.is_query() {
                    return Err(argument("describe requires SELECT"));
                }
                prepared.ensure_fully_parsed().map_err(driver_error)?;
                let data = ResultData::metadata(prepared.out_metadata());
                out.write(insert_result(r, statement, data)?);
                Ok(RSDK_OK)
            })
        })
    }
}
unsafe fn call_result(
    op: *const RsdkOperation,
    body: impl FnOnce(&mut Registry<Object>) -> Result<i32, Error>,
) -> Result<i32, Error> {
    let control = unsafe { operation(op)? };
    control.finish(OBJECTS.with(|r| body(&mut r.borrow_mut())))
}
/// # Safety
/// Pointers must satisfy the initialized storage and disjoint borrowing contract in rsdk.h.
#[no_mangle]
pub unsafe extern "C" fn rsdk_execute(
    statement: u64,
    binds: *const RsdkBind,
    count: u64,
    op: *const RsdkOperation,
    out: *mut u64,
    error: *mut RsdkError,
) -> i32 {
    unsafe {
        error::boundary(error, "execute", || {
            output(out)?;
            if count > isize::MAX as u64 / size_of::<RsdkBind>() as u64
                || (count != 0 && binds.is_null())
            {
                return Err(argument("invalid binds"));
            }
            let binds = if count == 0 {
                &[][..]
            } else {
                std::slice::from_raw_parts(binds, count as usize)
            };
            call_result(op, |r| {
                no_results(r, statement)?;
                // Drop an old cursor before creating a replacement (rescan).
                if let Object::Statement(s) = r.get_mut(statement, STATEMENT)? {
                    s.cursor = None;
                }
                let s = stmt(r, statement)?;
                let values = binds
                    .iter()
                    .map(|b| bind_value(b, &conn(r, s.connection)?.connection))
                    .collect::<Result<Vec<_>, _>>()?;
                let names = binds
                    .iter()
                    .map(|b| utf8(b.name).map(|s| s.trim_start_matches(':')))
                    .collect::<Result<Vec<_>, _>>()?;
                let named: Vec<(&str, &dyn oracledb::ToDbValue)> = names
                    .iter()
                    .zip(&values)
                    .map(|(n, v)| (*n, v.as_ref()))
                    .collect();
                let mut prepared = conn(r, s.connection)?
                    .connection
                    .statement(&s.sql)
                    .map_err(driver_error)?
                    .fetch_array_size(s.fetch_rows)
                    .prefetch_rows(s.fetch_rows)
                    .fetch_lobs()
                    .build()
                    .map_err(driver_error)?;
                let mut data = ResultData::new(RSDK_RESULT_EXECUTION);
                if prepared.is_query() {
                    let cursor = prepared.query_named(&named).map_err(driver_error)?;
                    if let Object::Statement(s) = r.get_mut(statement, STATEMENT)? {
                        s.cursor = Some(cursor);
                    }
                } else {
                    let mut execution = prepared.execute_named(&named).map_err(driver_error)?;
                    data.affected = execution.rows_affected();
                    data.flags = RSDK_RESULT_AFFECTED_VALID;
                    let metadata = prepared.out_metadata();
                    for row in execution.returned_data() {
                        data.row(row, metadata)?;
                    }
                }
                out.write(insert_result(r, statement, data)?);
                Ok(RSDK_OK)
            })
        })
    }
}
/// # Safety
/// Pointers must satisfy the initialized storage and disjoint borrowing contract in rsdk.h.
#[no_mangle]
pub unsafe extern "C" fn rsdk_fetch(
    statement: u64,
    max_rows: u32,
    op: *const RsdkOperation,
    out: *mut u64,
    error: *mut RsdkError,
) -> i32 {
    unsafe {
        error::boundary(error, "fetch", || {
            output(out)?;
            if max_rows == 0 {
                return Err(argument("zero fetch size"));
            }
            call_result(op, |r| {
                no_results(r, statement)?;
                let mut data = ResultData::new(RSDK_RESULT_ROWS);
                if let Object::Statement(s) = r.get_mut(statement, STATEMENT)? {
                    let cursor = s
                        .cursor
                        .as_mut()
                        .ok_or_else(|| argument("statement has no active query"))?;
                    let metadata = cursor.columns().to_vec();
                    data.ncols = metadata.len() as u64;
                    for _ in 0..max_rows {
                        match cursor.next() {
                            Some(row) => data.row(row.map_err(driver_error)?, &metadata)?,
                            None => {
                                data.flags |= RSDK_RESULT_LAST;
                                break;
                            }
                        }
                    }
                }
                let status = if data.nrows == 0 { RSDK_EOF } else { RSDK_OK };
                out.write(insert_result(r, statement, data)?);
                Ok(status)
            })
        })
    }
}
/// # Safety
/// Pointers must satisfy the initialized storage and disjoint borrowing contract in rsdk.h.
#[no_mangle]
pub unsafe extern "C" fn rsdk_result_view(
    result: u64,
    view_size: u32,
    out: *mut RsdkResultView,
    error: *mut RsdkError,
) -> i32 {
    unsafe {
        error::boundary(error, "result_view", || {
            if out.is_null() || view_size as usize != size_of::<RsdkResultView>() {
                return Err(argument("invalid view output"));
            }
            OBJECTS.with(|r| {
                let r = r.borrow();
                let Object::Result(d) = r.get(result, RESULT)? else {
                    unreachable!()
                };
                out.write(RsdkResultView {
                    abi_version: RSDK_ABI_VERSION,
                    struct_size: view_size,
                    kind: d.kind,
                    flags: d.flags,
                    nrows: d.nrows,
                    ncols: d.ncols,
                    affected_rows: d.affected,
                    columns: d.columns.as_ptr(),
                    cells: d.cells.as_ptr(),
                    bytes: d.payload,
                });
                Ok(RSDK_OK)
            })
        })
    }
}
/// # Safety
/// Pointers must satisfy the initialized storage and disjoint borrowing contract in rsdk.h.
#[no_mangle]
pub unsafe extern "C" fn rsdk_result_release(result: u64, error: *mut RsdkError) -> i32 {
    unsafe {
        error::boundary(error, "result_release", || {
            OBJECTS.with(|r| r.borrow_mut().release_tree(result, RESULT))?;
            Ok(RSDK_OK)
        })
    }
}
/// # Safety
/// Pointers must satisfy the initialized storage and disjoint borrowing contract in rsdk.h.
#[no_mangle]
pub unsafe extern "C" fn rsdk_statement_close(
    statement: u64,
    op: *const RsdkOperation,
    error: *mut RsdkError,
) -> i32 {
    unsafe {
        call(error, "statement_close", op, |r| {
            r.release(statement, STATEMENT)?;
            Ok(RSDK_OK)
        })
    }
}
/// # Safety
/// Pointers must satisfy the initialized storage and disjoint borrowing contract in rsdk.h.
#[no_mangle]
pub unsafe extern "C" fn rsdk_connection_close(
    connection: u64,
    mode: u32,
    op: *const RsdkOperation,
    error: *mut RsdkError,
) -> i32 {
    if mode == RSDK_CLOSE_ABORT {
        return unsafe {
            error::boundary(error, "connection_close", || {
                OBJECTS.with(|r| {
                    let mut r = r.borrow_mut();
                    if let Ok(c) = conn(&r, connection) {
                        let _ = c.connection.abort();
                    }
                    r.release_tree(connection, CONNECTION)?;
                    Ok(RSDK_OK)
                })
            })
        };
    }
    unsafe {
        call(error, "connection_close", op, |r| {
            if !matches!(mode, RSDK_CLOSE_ABORT | RSDK_CLOSE_GRACEFUL) {
                return Err(argument("invalid close mode"));
            }
            if mode == RSDK_CLOSE_GRACEFUL {
                r.release(connection, CONNECTION)?;
            } else {
                r.release_tree(connection, CONNECTION)?;
            }
            Ok(RSDK_OK)
        })
    }
}
/// # Safety
/// Pointers must satisfy the initialized storage and disjoint borrowing contract in rsdk.h.
#[no_mangle]
pub unsafe extern "C" fn rsdk_server_version(
    connection: u64,
    op: *const RsdkOperation,
    out: *mut u32,
    error: *mut RsdkError,
) -> i32 {
    unsafe {
        call(error, "server_version", op, |r| {
            if out.is_null() {
                return Err(argument("null version output"));
            }
            let v = conn(r, connection)?
                .connection
                .version()
                .map_err(driver_error)?;
            let parts: Vec<u32> = v
                .to_string()
                .split('.')
                .map(|v| v.parse().unwrap_or(0))
                .collect();
            for i in 0..5 {
                out.add(i).write(*parts.get(i).unwrap_or(&0));
            }
            Ok(RSDK_OK)
        })
    }
}
/// # Safety
/// Pointers must satisfy the initialized storage and disjoint borrowing contract in rsdk.h.
#[no_mangle]
pub unsafe extern "C" fn rsdk_transaction(
    connection: u64,
    request: *const RsdkTransaction,
    op: *const RsdkOperation,
    error: *mut RsdkError,
) -> i32 {
    unsafe {
        call(error, "transaction", op, |r| {
            if request.is_null() {
                return Err(argument("missing transaction request"));
            }
            let req = &*request;
            if req.abi_version != RSDK_ABI_VERSION
                || req.struct_size as usize != size_of::<RsdkTransaction>()
            {
                return Err(Error::new(RSDK_ERR_ABI, "transaction ABI mismatch"));
            }
            if matches!(req.action, RSDK_TX_COMMIT | RSDK_TX_ROLLBACK) {
                for (h, k) in r.children(connection) {
                    r.release_tree(h, k)?;
                }
            }
            let Object::Connection(c) = r.get_mut(connection, CONNECTION)? else {
                unreachable!()
            };
            match req.action {
                RSDK_TX_ENTER => {
                    if req.level == 0 {
                        return Err(argument("invalid transaction level"));
                    }
                    if c.level == 0 {
                        let sql = match c.isolation {
                            RSDK_ISO_READ_ONLY => "SET TRANSACTION READ ONLY",
                            RSDK_ISO_SERIALIZABLE => "SET TRANSACTION ISOLATION LEVEL SERIALIZABLE",
                            _ => "SET TRANSACTION ISOLATION LEVEL READ COMMITTED",
                        };
                        c.connection.execute(sql, &[]).map_err(driver_error)?;
                        c.level = 1;
                    }
                    while c.level < req.level {
                        let level = c.level + 1;
                        if c.isolation != RSDK_ISO_READ_ONLY {
                            c.connection
                                .execute(&format!("SAVEPOINT rsdk_s{level}"), &[])
                                .map_err(driver_error)?;
                        }
                        c.level = level;
                    }
                }
                RSDK_TX_SUBCOMMIT | RSDK_TX_SUBROLLBACK => {
                    if req.level < 2 {
                        return Err(argument("invalid subtransaction level"));
                    }
                    if c.level >= req.level {
                        if req.action == RSDK_TX_SUBROLLBACK && c.isolation != RSDK_ISO_READ_ONLY {
                            c.connection
                                .execute(&format!("ROLLBACK TO SAVEPOINT rsdk_s{}", req.level), &[])
                                .map_err(driver_error)?;
                        }
                        c.level = req.level - 1;
                    }
                }
                RSDK_TX_COMMIT | RSDK_TX_ROLLBACK => {
                    if c.level != 0 {
                        let result = if req.action == RSDK_TX_COMMIT {
                            c.connection.commit()
                        } else {
                            c.connection.rollback()
                        };
                        if let Err(e) = result {
                            let mut e = driver_error(e);
                            // A failed COMMIT may have reached the server. Never
                            // promise rollback or reuse an uncertain session.
                            if req.action == RSDK_TX_COMMIT {
                                let _ = c.connection.abort();
                                e.uncertain_commit = true;
                                e.connection_state = RSDK_CONN_BROKEN;
                                e.transaction_state = RSDK_TX_UNKNOWN;
                            }
                            return Err(e);
                        }
                        c.level = 0;
                    }
                }
                _ => return Err(argument("invalid transaction action")),
            }
            Ok(RSDK_OK)
        })
    }
}

/// # Safety
/// Pointers follow the contract in rsdk.h. LOBs are forward byte streams.
#[no_mangle]
pub unsafe extern "C" fn rsdk_lob_read(
    lob: u64,
    offset: u64,
    max_bytes: u64,
    op: *const RsdkOperation,
    out: *mut u64,
    error: *mut RsdkError,
) -> i32 {
    unsafe {
        error::boundary(error, "lob_read", || {
            output(out)?;
            call_result(op, |r| {
                if !(4..=16_777_216).contains(&max_bytes) {
                    return Err(argument("LOB chunk must be between 4 bytes and 16 MiB"));
                }
                no_results(r, lob)?;
                let Object::Lob(state) = r.get_mut(lob, LOB)? else {
                    unreachable!()
                };
                if offset != state.offset {
                    return Err(argument("LOB reads must use the next byte offset"));
                }
                let mut bytes = vec![0; max_bytes as usize];
                let n = state.lob.read(&mut bytes).map_err(lob_error)?;
                state.offset = state
                    .offset
                    .checked_add(n as u64)
                    .ok_or_else(|| argument("LOB offset overflow"))?;
                bytes.truncate(n);
                let mut data = ResultData::new(RSDK_RESULT_BYTES);
                data.payload = data.bytes(bytes);
                if n == 0 {
                    data.flags = RSDK_RESULT_LAST;
                }
                out.write(insert_result(r, lob, data)?);
                Ok(if n == 0 { RSDK_EOF } else { RSDK_OK })
            })
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    fn op() -> RsdkOperation {
        RsdkOperation {
            abi_version: RSDK_ABI_VERSION,
            struct_size: size_of::<RsdkOperation>() as u32,
            operation_id: 7,
            deadline_ns: 0,
            recovery_timeout_ms: 2000,
            poll_interval_ms: 50,
            wake_kind: 0,
            reserved: 0,
            wake_handle: 0,
            check_cancel: None,
            cancel_context: std::ptr::null_mut(),
        }
    }
    #[test]
    fn immutable_result_survives_unrelated_allocation_and_stale_close() {
        let mut e = error::empty();
        let make = || {
            OBJECTS.with(|r| {
                let mut data = ResultData::new(RSDK_RESULT_ROWS);
                let bytes = data.bytes(vec![0, 128, 255]);
                data.nrows = 1;
                data.ncols = 1;
                data.cells.push(RsdkValue {
                    r#type: RSDK_TYPE_BYTES,
                    flags: 0,
                    bytes,
                    f64_value: 0.0,
                    lob: 0,
                });
                r.borrow_mut()
                    .insert(RESULT, 0, Object::Result(data))
                    .unwrap()
            })
        };
        let old = make();
        let mut view = std::mem::MaybeUninit::<RsdkResultView>::uninit();
        assert_eq!(
            unsafe {
                rsdk_result_view(
                    old,
                    size_of::<RsdkResultView>() as u32,
                    view.as_mut_ptr(),
                    &mut e,
                )
            },
            RSDK_OK
        );
        let first = unsafe { view.assume_init() };
        let other = make();
        assert_eq!(
            unsafe {
                rsdk_result_view(
                    old,
                    size_of::<RsdkResultView>() as u32,
                    view.as_mut_ptr(),
                    &mut e,
                )
            },
            RSDK_OK
        );
        let second = unsafe { view.assume_init() };
        assert_eq!(first.cells, second.cells);
        // The view was borrowed across allocation/movement of registry slots.
        let payload = unsafe { bytes((*first.cells).bytes).unwrap() };
        assert_eq!(payload, &[0, 128, 255]);
        assert_eq!(unsafe { rsdk_result_release(old, &mut e) }, RSDK_OK);
        let reused = make();
        assert_eq!(unsafe { rsdk_result_release(old, &mut e) }, RSDK_OK);
        assert_eq!(
            unsafe {
                rsdk_result_view(
                    reused,
                    size_of::<RsdkResultView>() as u32,
                    view.as_mut_ptr(),
                    &mut e,
                )
            },
            RSDK_OK
        );
        assert_eq!(
            unsafe {
                rsdk_result_view(
                    old,
                    size_of::<RsdkResultView>() as u32,
                    view.as_mut_ptr(),
                    &mut e,
                )
            },
            RSDK_ERROR
        );
        assert_eq!(e.kind, RSDK_ERR_HANDLE);
        unsafe {
            rsdk_result_release(other, &mut e);
            rsdk_result_release(reused, &mut e);
        }
    }
    #[test]
    fn expired_deadline_and_bad_inputs_cannot_reach_transport() {
        let mut e = error::empty();
        let mut handle = 99;
        assert_eq!(
            unsafe { rsdk_connect(std::ptr::null(), std::ptr::null(), &mut handle, &mut e) },
            RSDK_ERROR
        );
        assert_eq!(handle, 0);
        let mut op = op();
        op.deadline_ns = 1;
        assert_eq!(
            unsafe { rsdk_fetch(0, 1, &op, &mut handle, &mut e) },
            RSDK_ERROR
        );
        assert_eq!(e.kind, RSDK_ERR_TIMEOUT);
        assert_eq!(e.cancel_reason, RSDK_CANCEL_TIMEOUT);
        assert_eq!(e.connection_state, RSDK_CONN_READY);
        assert_eq!(handle, 0);
        op.deadline_ns = 0;
        assert_eq!(
            unsafe { rsdk_lob_read(0, 0, 4, &op, &mut handle, &mut e) },
            RSDK_ERROR
        );
        assert_eq!(e.kind, RSDK_ERR_HANDLE);
        assert_eq!(e.operation_id, 7);
    }
}
