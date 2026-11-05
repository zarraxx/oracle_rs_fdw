/* Native C -> Rust error/lifecycle integration, no PostgreSQL or Oracle. */
#include "rsdk.h"
#include <assert.h>
#include <string.h>

int main(void)
{
    RsdkError error = {0};
    RsdkConnectOptions options = {0};
    RsdkOperation op = {0};
    RsdkHandle handle = 77;
    uint64_t first = 0, second = 0;
    error.abi_version = RSDK_ABI_VERSION;
    error.struct_size = sizeof(error);
    assert(rsdk_monotonic_now_ns(&first, &error) == RSDK_OK);
    assert(rsdk_monotonic_now_ns(&second, &error) == RSDK_OK);
    assert(first > 0 && second >= first && error.kind == 0);
    assert(rsdk_connect(NULL, NULL, &handle, &error) == RSDK_ERROR);
    assert(handle == 0 && error.kind == RSDK_ERR_ARGUMENT);
    options.abi_version = RSDK_ABI_VERSION;
    options.struct_size = sizeof(options);
    options.isolation = RSDK_ISO_SERIALIZABLE;
    op.abi_version = RSDK_ABI_VERSION;
    op.struct_size = sizeof(op);
    op.operation_id = 1;
    op.poll_interval_ms = 50;
    op.recovery_timeout_ms = 1000;
    assert(rsdk_connect(&options, &op, &handle, &error) == RSDK_ERROR);
    assert(error.kind == RSDK_ERR_ARGUMENT && handle == 0);
    assert(error.operation_id == op.operation_id);
    assert(strcmp((const char *)error.operation, "connect") == 0);
    assert(rsdk_result_release(0, &error) == RSDK_ERROR);
    assert(error.kind == RSDK_ERR_HANDLE);
    assert(rsdk_monotonic_now_ns(&first, &error) == RSDK_OK);
    assert(error.kind == 0 && error.message[0] == 0);
    return 0;
}
