use crate::abi::*;
use std::mem::size_of;
use std::panic::{catch_unwind, AssertUnwindSafe};

#[derive(Debug)]
pub struct Error {
    pub kind: u32,
    pub cancel_reason: u32,
    pub uncertain_commit: bool,
    pub message: String,
    pub operation_id: u64,
    pub oracle_code: i32,
    pub connection_state: u32,
    pub transaction_state: u32,
}

impl Error {
    pub fn new(kind: u32, message: impl Into<String>) -> Self {
        Self {
            kind,
            cancel_reason: 0,
            uncertain_commit: false,
            message: message.into(),
            operation_id: 0,
            oracle_code: 0,
            connection_state: RSDK_CONN_NONE,
            transaction_state: RSDK_TX_IDLE,
        }
    }
}

pub fn empty() -> RsdkError {
    RsdkError {
        abi_version: RSDK_ABI_VERSION,
        struct_size: size_of::<RsdkError>() as u32,
        kind: 0,
        oracle_code: 0,
        connection_state: RSDK_CONN_NONE,
        transaction_state: RSDK_TX_IDLE,
        cancel_reason: 0,
        flags: 0,
        operation_id: 0,
        operation: [0; 64],
        message: [0; 1024],
        detail: [0; 2048],
    }
}

fn text<const N: usize>(dest: &mut [u8; N], source: &str) -> bool {
    let mut end = source.len().min(N - 1);
    if let Some(nul) = source.as_bytes().iter().position(|byte| *byte == 0) {
        end = end.min(nul);
    }
    while !source.is_char_boundary(end) {
        end -= 1;
    }
    dest[..end].copy_from_slice(&source.as_bytes()[..end]);
    end != source.len()
}

/// Caller provides aligned, live, initialized error storage, disjoint from all
/// other parameters. Only the two header fields are read before validation.
///
/// # Safety
/// `output` must satisfy the storage and non-aliasing contract above.
pub unsafe fn boundary(
    output: *mut RsdkError,
    operation: &str,
    body: impl FnOnce() -> Result<i32, Error>,
) -> i32 {
    if output.is_null() {
        return RSDK_ERROR;
    }
    // SAFETY: storage contract above. Avoid making an aliasing Rust reference.
    let version = unsafe { std::ptr::addr_of!((*output).abi_version).read() };
    let size = unsafe { std::ptr::addr_of!((*output).struct_size).read() };
    if version != RSDK_ABI_VERSION || size as usize != size_of::<RsdkError>() {
        return RSDK_ERROR;
    }
    let mut report = empty();
    let result = catch_unwind(AssertUnwindSafe(body));
    let failure = match result {
        Ok(Ok(status)) => {
            unsafe { output.write(report) };
            return status;
        }
        Ok(Err(error)) => error,
        Err(_) => Error::new(RSDK_ERR_PANIC, "Rust SDK panic; operation aborted"),
    };
    report.kind = failure.kind;
    report.cancel_reason = failure.cancel_reason;
    report.oracle_code = failure.oracle_code;
    report.connection_state = failure.connection_state;
    report.transaction_state = failure.transaction_state;
    report.operation_id = failure.operation_id;
    if text(&mut report.operation, operation) | text(&mut report.message, &failure.message) {
        report.flags |= RSDK_ERROR_TRUNCATED;
    }
    unsafe { output.write(report) };
    RSDK_ERROR
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn utf8_truncation_is_terminated_and_marked() {
        let mut error = empty();
        let status = unsafe {
            boundary(&mut error, "test", || {
                Err(Error::new(RSDK_ERR_ARGUMENT, "中".repeat(600)))
            })
        };
        assert_eq!(status, RSDK_ERROR);
        assert_eq!(error.flags, RSDK_ERROR_TRUNCATED);
        let end = error.message.iter().position(|b| *b == 0).unwrap();
        assert!(std::str::from_utf8(&error.message[..end]).is_ok());
        assert_eq!(end, 1023);
    }
    #[test]
    fn panic_returns_error_and_next_call_clears_it() {
        let mut error = empty();
        assert_eq!(
            unsafe { boundary(&mut error, "injected", || panic!("injected")) },
            RSDK_ERROR
        );
        assert_eq!(error.kind, RSDK_ERR_PANIC);
        assert_eq!(
            unsafe { boundary(&mut error, "ok", || Ok(RSDK_OK)) },
            RSDK_OK
        );
        assert_eq!(error.kind, 0);
        assert!(error.message.iter().all(|b| *b == 0));
    }
    #[test]
    fn invalid_envelope_is_untouched() {
        let mut error = empty();
        error.abi_version = 99;
        assert_eq!(
            unsafe { boundary(&mut error, "test", || panic!("must not run")) },
            RSDK_ERROR
        );
        assert_eq!(error.abi_version, 99);
    }
}
