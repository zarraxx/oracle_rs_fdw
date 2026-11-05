//! Thin driver adapter. Driver objects never cross the C ABI.
use crate::{abi::*, error::Error};
use oracledb::{Connection, Cursor, Metadata, Row, ToDbValue};

pub struct ConnectionState {
    pub connection: Connection,
    pub isolation: u32,
    pub level: u32,
}
pub struct StatementState {
    pub connection: u64,
    pub sql: String,
    pub fetch_rows: u32,
    pub cursor: Option<Cursor>,
}
pub struct LobState {
    pub lob: oracledb::Lob,
    pub offset: u64,
}
pub struct ResultData {
    pub pending_lobs: Vec<(usize, oracledb::Lob)>,
    pub payload: RsdkSlice,
    pub kind: u32,
    pub nrows: u64,
    pub ncols: u64,
    pub affected: u64,
    pub flags: u32,
    pub columns: Vec<RsdkColumn>,
    pub cells: Vec<RsdkValue>,
    storage: Vec<Box<[u8]>>,
}
impl ResultData {
    pub fn new(kind: u32) -> Self {
        Self {
            pending_lobs: Vec::new(),
            payload: RsdkSlice {
                data: std::ptr::null(),
                len: 0,
            },
            kind,
            nrows: 0,
            ncols: 0,
            affected: 0,
            flags: 0,
            columns: Vec::new(),
            cells: Vec::new(),
            storage: Vec::new(),
        }
    }
    pub(crate) fn bytes(&mut self, bytes: Vec<u8>) -> RsdkSlice {
        let bytes = bytes.into_boxed_slice();
        let slice = RsdkSlice {
            data: bytes.as_ptr(),
            len: bytes.len() as u64,
        };
        self.storage.push(bytes);
        slice
    }
    pub fn metadata(metadata: &[Metadata]) -> Self {
        let mut result = Self::new(RSDK_RESULT_META);
        result.ncols = metadata.len() as u64;
        for m in metadata {
            let name = result.bytes(m.name().as_bytes().to_vec());
            let oracle_type_name =
                result.bytes(oracle_name(m.db_type().name()).as_bytes().to_vec());
            result.columns.push(RsdkColumn {
                name,
                oracle_type_name,
                r#type: type_id(m.db_type().name()),
                flags: if m.nullable() { RSDK_COL_NULLABLE } else { 0 }
                    | RSDK_COL_PRECISION_VALID
                    | RSDK_COL_SCALE_VALID,
                precision: i32::from(m.precision()),
                scale: i32::from(m.scale()),
                max_bytes: u64::from(m.buffer_size()),
                max_chars: u64::from(m.max_size()),
            });
        }
        result
    }
    pub fn row(&mut self, mut row: Row, metadata: &[Metadata]) -> Result<(), Error> {
        self.ncols = metadata.len() as u64;
        for (i, meta) in metadata.iter().enumerate() {
            let typ = type_id(meta.db_type().name());
            let mut value = RsdkValue {
                r#type: typ,
                flags: 0,
                bytes: RsdkSlice {
                    data: std::ptr::null(),
                    len: 0,
                },
                f64_value: 0.0,
                lob: 0,
            };
            let bytes = match typ {
                RSDK_TYPE_TEXT | RSDK_TYPE_NUMBER | RSDK_TYPE_LONG => row
                    .get::<Option<String>>(i)
                    .map(|v| v.map(String::into_bytes)),
                RSDK_TYPE_BYTES | RSDK_TYPE_LONG_RAW => row.get::<Option<Vec<u8>>>(i),
                RSDK_TYPE_F32 => row.get::<Option<f32>>(i).map(|v| {
                    v.map(|n| {
                        value.f64_value = n as f64;
                        Vec::new()
                    })
                }),
                RSDK_TYPE_F64 => row.get::<Option<f64>>(i).map(|v| {
                    v.map(|n| {
                        value.f64_value = n;
                        Vec::new()
                    })
                }),
                RSDK_TYPE_DATE
                | RSDK_TYPE_TIMESTAMP
                | RSDK_TYPE_TIMESTAMP_TZ
                | RSDK_TYPE_TIMESTAMP_LTZ => {
                    row.get::<Option<oracledb::OracleTimestamp>>(i).map(|v| {
                        v.map(|n| {
                            // Oracle's BC years have no zero; PostgreSQL input needs an explicit era.
                            format!(
                                "{:04}-{:02}-{:02} {:02}:{:02}:{:02}.{:09}{} {}",
                                n.year().unsigned_abs(),
                                n.month(),
                                n.day(),
                                n.hour(),
                                n.minute(),
                                n.second(),
                                n.nanoseconds(),
                                if n.is_utc() { "+00:00" } else { "" },
                                if n.year() < 0 { "BC" } else { "AD" }
                            )
                            .into_bytes()
                        })
                    })
                }
                RSDK_TYPE_INTERVAL_YM => {
                    row.get::<Option<oracledb::OracleIntervalYM>>(i).map(|v| {
                        v.map(|n| {
                            format!(
                                "{}{}-{:02}",
                                if n.years() < 0 || n.months() < 0 {
                                    "-"
                                } else {
                                    "+"
                                },
                                n.years().unsigned_abs(),
                                n.months().unsigned_abs()
                            )
                            .into_bytes()
                        })
                    })
                }
                RSDK_TYPE_INTERVAL_DS => {
                    row.get::<Option<oracledb::OracleIntervalDS>>(i).map(|v| {
                        v.map(|n| {
                            let negative = n.days() < 0
                                || n.hours() < 0
                                || n.minutes() < 0
                                || n.seconds() < 0
                                || n.nanoseconds() < 0;
                            format!(
                                "{}{} {:02}:{:02}:{:02}.{:09}",
                                if negative { "-" } else { "+" },
                                n.days().unsigned_abs(),
                                n.hours().unsigned_abs(),
                                n.minutes().unsigned_abs(),
                                n.seconds().unsigned_abs(),
                                n.nanoseconds().unsigned_abs()
                            )
                            .into_bytes()
                        })
                    })
                }
                RSDK_TYPE_CLOB | RSDK_TYPE_NCLOB | RSDK_TYPE_BLOB | RSDK_TYPE_BFILE => {
                    row.take::<Option<oracledb::Lob>>(i).map(|v| {
                        v.map(|lob| {
                            self.pending_lobs.push((self.cells.len(), lob));
                            Vec::new()
                        })
                    })
                }
                _ => {
                    return Err(Error::new(
                        RSDK_ERR_UNSUPPORTED,
                        format!("unsupported fetched type {}", meta.db_type().name()),
                    ))
                }
            }
            .map_err(driver_error)?;
            if let Some(bytes) = bytes {
                value.bytes = self.bytes(bytes);
            } else {
                value.flags = RSDK_NULL;
            }
            self.cells.push(value);
        }
        self.nrows += 1;
        Ok(())
    }
}

pub fn lob_error(error: std::io::Error) -> Error {
    let message = error.to_string();
    if let Some(inner) = error.into_inner() {
        if let Ok(error) = inner.downcast::<oracledb::Error>() {
            return driver_error(*error);
        }
    }
    let mut error = Error::new(RSDK_ERR_IO, message);
    error.connection_state = RSDK_CONN_BROKEN;
    error.transaction_state = RSDK_TX_UNKNOWN;
    error
}
pub fn driver_error(error: oracledb::Error) -> Error {
    use oracledb::ErrorKind;
    let code = error.db_error_code().unwrap_or(0) as i32;
    let kind = match error.kind() {
        ErrorKind::DbError(_) => RSDK_ERR_ORACLE,
        ErrorKind::CallTimeoutExceeded => RSDK_ERR_TIMEOUT,
        ErrorKind::DeadConnection
        | ErrorKind::NotConnected
        | ErrorKind::StreamOperation
        | ErrorKind::UnableToRecover
        | ErrorKind::TlsOperation
        | ErrorKind::LockPoisoned => RSDK_ERR_IO,
        ErrorKind::UnsupportedConversion(_, _)
        | ErrorKind::UnsupportedDbType(_)
        | ErrorKind::NotImplemented(_) => RSDK_ERR_UNSUPPORTED,
        _ => RSDK_ERR_PROTOCOL,
    };
    let mut result = Error::new(kind, error.to_string());
    result.oracle_code = code;
    if kind == RSDK_ERR_ORACLE && !matches!(code, 28 | 1012 | 3113 | 3114 | 3135) {
        result.connection_state = RSDK_CONN_READY;
        result.transaction_state = RSDK_TX_ACTIVE;
    } else if matches!(
        kind,
        RSDK_ERR_IO | RSDK_ERR_PROTOCOL | RSDK_ERR_TIMEOUT | RSDK_ERR_ORACLE
    ) {
        result.connection_state = RSDK_CONN_BROKEN;
        result.transaction_state = RSDK_TX_UNKNOWN;
    }
    result
}
pub fn oracle_name(name: &str) -> &str {
    match name.strip_prefix("DB_TYPE_").unwrap_or(name) {
        "TIMESTAMP_TZ" => "TIMESTAMP WITH TIME ZONE",
        "TIMESTAMP_LTZ" => "TIMESTAMP WITH LOCAL TIME ZONE",
        "LONG_RAW" => "LONG RAW",
        "INTERVAL_YM" => "INTERVAL YEAR TO MONTH",
        "INTERVAL_DS" => "INTERVAL DAY TO SECOND",
        other => other,
    }
}
pub fn type_id(name: &str) -> u32 {
    match oracle_name(name) {
        "VARCHAR2" | "VARCHAR" | "CHAR" | "NVARCHAR2" | "NVARCHAR" | "NCHAR" => RSDK_TYPE_TEXT,
        "NUMBER" | "BINARY_INTEGER" => RSDK_TYPE_NUMBER,
        "BINARY_FLOAT" => RSDK_TYPE_F32,
        "BINARY_DOUBLE" => RSDK_TYPE_F64,
        "RAW" => RSDK_TYPE_BYTES,
        "DATE" => RSDK_TYPE_DATE,
        "TIMESTAMP" => RSDK_TYPE_TIMESTAMP,
        "TIMESTAMP WITH TIME ZONE" => RSDK_TYPE_TIMESTAMP_TZ,
        "TIMESTAMP WITH LOCAL TIME ZONE" => RSDK_TYPE_TIMESTAMP_LTZ,
        "CLOB" => RSDK_TYPE_CLOB,
        "NCLOB" => RSDK_TYPE_NCLOB,
        "BLOB" => RSDK_TYPE_BLOB,
        "BFILE" => RSDK_TYPE_BFILE,
        "LONG" => RSDK_TYPE_LONG,
        "XMLTYPE" => RSDK_TYPE_XML,
        "LONG RAW" => RSDK_TYPE_LONG_RAW,
        "INTERVAL YEAR TO MONTH" => RSDK_TYPE_INTERVAL_YM,
        "INTERVAL DAY TO SECOND" => RSDK_TYPE_INTERVAL_DS,
        _ => RSDK_TYPE_UNSUPPORTED,
    }
}
pub fn bind_type(typ: u32, national: bool) -> Result<&'static oracledb::DbType, Error> {
    Ok(match typ {
        RSDK_TYPE_TEXT => {
            if national {
                oracledb::DB_TYPE_NVARCHAR
            } else {
                oracledb::DB_TYPE_VARCHAR
            }
        }
        RSDK_TYPE_NUMBER => oracledb::DB_TYPE_NUMBER,
        RSDK_TYPE_F32 => oracledb::DB_TYPE_BINARY_FLOAT,
        RSDK_TYPE_F64 => oracledb::DB_TYPE_BINARY_DOUBLE,
        RSDK_TYPE_BYTES => oracledb::DB_TYPE_RAW,
        RSDK_TYPE_DATE => oracledb::DB_TYPE_DATE,
        RSDK_TYPE_TIMESTAMP => oracledb::DB_TYPE_TIMESTAMP,
        RSDK_TYPE_TIMESTAMP_TZ => oracledb::DB_TYPE_TIMESTAMP_TZ,
        RSDK_TYPE_TIMESTAMP_LTZ => oracledb::DB_TYPE_TIMESTAMP_LTZ,
        RSDK_TYPE_INTERVAL_YM => oracledb::DB_TYPE_INTERVAL_YM,
        RSDK_TYPE_INTERVAL_DS => oracledb::DB_TYPE_INTERVAL_DS,
        RSDK_TYPE_CLOB => oracledb::DB_TYPE_CLOB,
        RSDK_TYPE_NCLOB => oracledb::DB_TYPE_NCLOB,
        RSDK_TYPE_BLOB => oracledb::DB_TYPE_BLOB,
        RSDK_TYPE_BFILE => oracledb::DB_TYPE_BFILE,
        RSDK_TYPE_LONG => oracledb::DB_TYPE_LONG,
        RSDK_TYPE_LONG_RAW => oracledb::DB_TYPE_LONG_RAW,
        _ => return Err(Error::new(RSDK_ERR_UNSUPPORTED, "unsupported bind type")),
    })
}
// Native NUMBER binding avoids Oracle's implicit decimal/string conversion.
// Date input uses the explicit, fixed NLS formats configured at connect time.
pub unsafe fn bind_value(
    bind: &RsdkBind,
    connection: &Connection,
) -> Result<Box<dyn ToDbValue>, Error> {
    let typ = bind_type(bind.value.r#type, bind.charset_form == RSDK_CHAR_NATIONAL)?;
    if bind.direction == RSDK_BIND_OUT || bind.value.flags & RSDK_NULL != 0 {
        return Ok(Box::new(typ));
    }
    if bind.direction != RSDK_BIND_IN {
        return Err(Error::new(
            RSDK_ERR_UNSUPPORTED,
            "INOUT binds are unsupported",
        ));
    }
    if matches!(
        bind.value.r#type,
        RSDK_TYPE_CLOB | RSDK_TYPE_NCLOB | RSDK_TYPE_BLOB
    ) {
        use std::io::Write;
        let bytes = unsafe { crate::ffi::bytes(bind.value.bytes)? };
        // oracle_fdw's empty input string/bytea semantics are NULL, while
        // EMPTY_CLOB()/EMPTY_BLOB() fetched from Oracle remain nonnull.
        if bytes.is_empty() {
            return Ok(Box::new(typ));
        }
        let mut lob = connection.create_lob(typ).map_err(driver_error)?;
        lob.write_all(bytes).map_err(lob_error)?;
        return Ok(Box::new(lob));
    }
    let text = || unsafe { crate::ffi::utf8(bind.value.bytes) };
    Ok(match bind.value.r#type {
        RSDK_TYPE_NUMBER => Box::new(
            text()?
                .parse::<oracledb::OracleNumber>()
                .map_err(driver_error)?,
        ) as Box<dyn ToDbValue>,
        RSDK_TYPE_F32 => Box::new(bind.value.f64_value as f32),
        RSDK_TYPE_F64 => Box::new(bind.value.f64_value),
        RSDK_TYPE_BYTES => Box::new(unsafe { crate::ffi::bytes(bind.value.bytes)? }.to_vec()),
        RSDK_TYPE_TEXT => {
            // National input is represented with the driver's explicit NVARCHAR wrapper.
            if bind.charset_form == RSDK_CHAR_NATIONAL {
                return Err(Error::new(
                    RSDK_ERR_UNSUPPORTED,
                    "national input adapter not implemented",
                ));
            }
            Box::new(text()?.to_owned())
        }
        _ => Box::new(text()?.to_owned()),
    })
}
