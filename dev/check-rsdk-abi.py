#!/usr/bin/env python3
"""Cross-compiler layout and C-to-Rust archive-link verification; no DB needed."""
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("bindings", ROOT / "dev/rsdk-bindings.py")
bindings = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bindings)


def run(args, **kwargs):
    return subprocess.check_output(args, text=True, **kwargs)


def main():
    run(["python3", str(ROOT / "dev/rsdk-bindings.py"), "--check"])
    _, structs = bindings.definitions()
    c = ['#include "rsdk.h"', '#include <stddef.h>', '#include <stdio.h>',
         '#include <string.h>', '#include <assert.h>',
         '_Static_assert(sizeof(void *) == 8, "64-bit pointers required");',
         'int main(void) {']
    # Compile the exact ABI module used by the SDK. Do not depend on Cargo's
    # internal rlib/dependency directory layout (changed in newer toolchains).
    # The C executable below still links and calls the actual SDK archive.
    rust = ['#[allow(dead_code)]',
            f'#[path = {json.dumps(str(ROOT / "sdk/src/abi.rs"))}] mod abi;',
            'use abi::*;', 'use std::mem::{size_of, align_of, offset_of};', 'fn main() {']
    for name, fields in structs:
        c.append(f'printf("{name} %zu %zu\\n", sizeof({name}), _Alignof({name}));')
        rust.append(f'println!("{name} {{}} {{}}", size_of::<{name}>(), align_of::<{name}>());')
        for field, _ in fields:
            c.append(f'printf("{name}.{field} %zu\\n", offsetof({name}, {field}));')
            rust_field = "r#type" if field == "type" else field
            rust.append(f'println!("{name}.{field} {{}}", offset_of!({name}, {rust_field}));')
    c.extend([
        'RsdkAbiInfo info, before;',
        'memset(&info, 0x5a, sizeof(info)); before = info;',
        'assert(rsdk_get_abi_info(999, sizeof(info), &info) == RSDK_ERROR);',
        'assert(memcmp(&info, &before, sizeof(info)) == 0);',
        'assert(rsdk_get_abi_info(1, sizeof(info)-1, &info) == RSDK_ERROR);',
        'assert(memcmp(&info, &before, sizeof(info)) == 0);',
        'assert(rsdk_get_abi_info(1, sizeof(info), NULL) == RSDK_ERROR);',
        'assert(rsdk_get_abi_info(1, sizeof(info), &info) == RSDK_OK);',
        'assert(info.abi_version == 1 && info.struct_size == sizeof(info));',
        'assert(info.pointer_bits == 64 && info.capabilities == 127);',
        'assert(info.byte_order == RSDK_BYTE_ORDER_LE || info.byte_order == RSDK_BYTE_ORDER_BE);',
        'assert(strcmp((const char *)info.sdk_version, "0.5.0-beta7") == 0);',
        'assert(info.driver_revision[0] != 0);', 'return 0; }'])
    rust.append('}')
    with tempfile.TemporaryDirectory(prefix="rsdk-abi-") as tmp:
        temp = Path(tmp)
        target = ROOT / "sdk/target"
        env = dict(os.environ, CARGO_TARGET_DIR=str(target),
                   RUSTFLAGS="-C relocation-model=pic")
        subprocess.run(["cargo", "build", "--offline", "--locked", "--release",
                        "--manifest-path", str(ROOT / "sdk/Cargo.toml")], env=env, check=True)
        (temp / "layout.c").write_text("\n".join(c))
        (temp / "layout.rs").write_text("\n".join(rust))
        cc = os.environ.get("CC", "cc")
        run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I" + str(ROOT / "include"),
             str(temp / "layout.c"), str(target / "release/liboracle_rs_fdw_sdk.a"),
             "-ldl", "-lpthread", "-lm", "-o", str(temp / "c-layout")])
        run([cc, "-std=c++11", "-x", "c++", "-fsyntax-only", "-I" + str(ROOT / "include"),
             "-include", "rsdk.h", "/dev/null"])
        run(["rustc", "--edition=2021", str(temp / "layout.rs"),
             "-o", str(temp / "rust-layout")])
        c_out = run([str(temp / "c-layout")])
        rust_out = run([str(temp / "rust-layout")])
        if c_out != rust_out:
            raise AssertionError("C/Rust layout mismatch\nC:\n" + c_out + "Rust:\n" + rust_out)
        print(c_out, end="")
        print(f"PASS: {len(structs)} struct sizes/alignments, all field offsets, C++ header, C -> Rust staticlib negotiation.")
        run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I" + str(ROOT / "include"),
             str(ROOT / "tests/rsdk-m1.c"), str(target / "release/liboracle_rs_fdw_sdk.a"),
             "-ldl", "-lpthread", "-lm", "-o", str(temp / "m1")])
        run([str(temp / "m1")])
        print("PASS: C -> Rust M1 clock, argument validation, invalid connect, invalid handle and error reset.")
        # Compile-only assertions: no target libc, linker, emulator or Oracle
        # needed. These check C layouts, NOT Rust target codegen or execution.
        cross = ['#include "rsdk.h"', '#include <stddef.h>',
                 '_Static_assert(sizeof(void *) == 8, "64-bit pointers");']
        for line in c_out.splitlines():
            parts = line.split()
            if "." in parts[0]:
                name, field = parts[0].split(".")
                cross.append(f'_Static_assert(offsetof({name}, {field}) == {parts[1]}, "{name}.{field}");')
            else:
                name, size, align = parts
                cross.append(f'_Static_assert(sizeof({name}) == {size} && _Alignof({name}) == {align}, "{name}");')
        (temp / "cross.c").write_text("\n".join(cross))
        targets = ["x86_64-unknown-linux-gnu", "aarch64-unknown-linux-gnu",
                   "riscv64-unknown-linux-gnu", "loongarch64-unknown-linux-gnu"]
        for triple in targets:
            run(["clang", "--target=" + triple, "-std=c11", "-ffreestanding",
                 "-fsyntax-only", "-I" + str(ROOT / "include"), str(temp / "cross.c")])
            print("PASS (C compile-only layout): " + triple)


if __name__ == "__main__":
    main()
