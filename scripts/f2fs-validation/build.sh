#!/bin/sh
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
out=${1:?usage: build.sh OUTPUT_DIRECTORY}
ndk=${ANDROID_NDK_HOME:-"$HOME/android-ndk-r30"}
toolchain="$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin"
mkdir -p "$out"
"$toolchain/aarch64-linux-android28-clang" -O2 -Wall -Wextra -Werror -static \
    "$here/f2fs-session.c" -o "$out/f2fs-session"
"$toolchain/armv7a-linux-androideabi28-clang" -O2 -Wall -Wextra -Werror -static \
    "$here/f2fs-compat.c" -o "$out/f2fs-compat"
cp "$here/run-f2fs.sh" "$out/run-f2fs.sh"
(
    cd "$out"
    sha256sum f2fs-session f2fs-compat run-f2fs.sh > SHA256SUMS
)
