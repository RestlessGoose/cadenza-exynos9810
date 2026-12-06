#!/bin/sh
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
out=${1:?usage: build.sh OUTPUT_DIRECTORY}
ndk=${ANDROID_NDK_HOME:-"$HOME/android-ndk-r30"}
toolchain="$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin"
mkdir -p "$out"
"$toolchain/aarch64-linux-android24-clang" -O2 -Wall -Wextra -Werror -fPIE -pie -pthread \
    "$here/ext4-session.c" -o "$out/ext4-session"
"$toolchain/armv7a-linux-androideabi24-clang" -O2 -Wall -Wextra -Werror -fPIE -pie \
    "$here/ext4-compat.c" -o "$out/ext4-compat"
cp "$here/run-ext4.sh" "$out/run-ext4.sh"
(
    cd "$out"
    sha256sum ext4-session ext4-compat run-ext4.sh > SHA256SUMS
)
