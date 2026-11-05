//! Thin Oracle driver behind the private, fixed-width C ABI.
#![deny(unsafe_op_in_unsafe_fn)]
pub mod abi;
mod driver;
pub mod error;
mod ffi;
pub mod handle;

/// Bootstrap negotiation. The caller must provide aligned, writable storage
/// for one RsdkAbiInfo, disjoint from all borrowed inputs. Invalid nonnull
/// pointers cannot be validated by this API and are caller UB.
///
/// # Safety
/// When nonnull and size/version match, `info` must meet that storage contract.
#[no_mangle]
pub unsafe extern "C" fn rsdk_get_abi_info(
    requested_abi: u32,
    info_size: u32,
    info: *mut abi::RsdkAbiInfo,
) -> i32 {
    if requested_abi != abi::RSDK_ABI_VERSION
        || info_size as usize != core::mem::size_of::<abi::RsdkAbiInfo>()
        || info.is_null()
    {
        return abi::RSDK_ERROR;
    }
    // No allocation, callbacks, indexing by caller data, or panicking paths.
    let mut value = abi::RsdkAbiInfo {
        abi_version: abi::RSDK_ABI_VERSION,
        struct_size: core::mem::size_of::<abi::RsdkAbiInfo>() as u32,
        capabilities: abi::RSDK_CAP_CONNECT
            | abi::RSDK_CAP_QUERY
            | abi::RSDK_CAP_TRANSACTION
            | abi::RSDK_CAP_DML
            | abi::RSDK_CAP_RETURNING
            | abi::RSDK_CAP_LOB
            | abi::RSDK_CAP_CANCEL,
        pointer_bits: usize::BITS,
        byte_order: if cfg!(target_endian = "little") {
            abi::RSDK_BYTE_ORDER_LE
        } else {
            abi::RSDK_BYTE_ORDER_BE
        },
        sdk_version: [0; 64],
        driver_revision: [0; 64],
    };
    let version = b"0.4.0-cancel";
    value.sdk_version[..version.len()].copy_from_slice(version);
    let revision = b"e258557c38f52467f3f59d727c22390ed80144ec+fdw-m4";
    value.driver_revision[..revision.len()].copy_from_slice(revision);
    // SAFETY: caller supplies a valid aligned output; we initialize every field.
    unsafe { info.write(value) };
    abi::RSDK_OK
}
