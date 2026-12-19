#!/bin/sh
# Build a Rust crate natively for unoq (OpenBSD arm64 ABI):
#   tools/rust/build.sh <crate dir> [cargo args...]
# Needs rustup's nightly with rust-src (std is built from source: the
# target is tier 3).  panic=abort; the unwinder is two stubs
# (libexecinfo.a), libc++abi.a is empty.  Output:
#   <crate>/target-unoq/aarch64-unknown-openbsd/release/
set -e
T=$(cd "$(dirname "$0")" && pwd)
L=$T/../../obj/rust
mkdir -p "$L"
if [ ! -f "$L/libexecinfo.a" ]; then
	"$T/../xcc" -O2 -c "$T/unwstub.c" -o "$L/unwstub.o"
	llvm-ar rc "$L/libexecinfo.a" "$L/unwstub.o"
	llvm-ar rc "$L/libc++abi.a"
fi
cd "$1"; shift
RUSTFLAGS="-C panic=abort -C relocation-model=static -L $L" \
CC_aarch64_unknown_openbsd=$T/../xcc AR_aarch64_unknown_openbsd=llvm-ar \
CARGO_TARGET_AARCH64_UNKNOWN_OPENBSD_LINKER=$T/xcc-rust \
exec cargo +nightly build --release --target aarch64-unknown-openbsd \
    -Zbuild-std=std,panic_abort --target-dir target-unoq "$@"
