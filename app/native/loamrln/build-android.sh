#!/usr/bin/env bash
# Build libloamrln.so for arm64-v8a and drop it next to liblogosdelivery.so (../logosdelivery/arm64-v8a/).
set -euo pipefail
cd "$(dirname "$0")"
NDK=${ANDROID_NDK_HOME:-$HOME/Android/Sdk/ndk/27.1.12297006}
TC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin
TRIPLE=aarch64-linux-android; API=24
export CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER=$TC/${TRIPLE}${API}-clang
export CC_aarch64_linux_android=$TC/${TRIPLE}${API}-clang
export AR_aarch64_linux_android=$TC/llvm-ar
cargo build --release --lib --target $TRIPLE -j 3
cp target/$TRIPLE/release/libloamrln.so ../logosdelivery/arm64-v8a/libloamrln.so
readelf -d ../logosdelivery/arm64-v8a/libloamrln.so | grep SONAME
readelf -lW ../logosdelivery/arm64-v8a/libloamrln.so | awk '/LOAD/{print "LOAD align", $NF}' | sort -u
