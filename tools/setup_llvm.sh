#!/bin/sh
# setup_llvm.sh — installs LLVM 15 into toolchain/ inside the project, where
# the Makefile looks for it. Nothing outside the project folder is changed;
# deleting toolchain/ removes it again.
#
# The official release package for this machine is downloaded from the LLVM
# project's GitHub releases and checked against its SHA-256, and only what is
# needed to build against LLVM is unpacked: llvm-config, the headers and the
# static libraries (about 200 MB of the 5 GB package).
set -eu

os=$(uname -s)
arch=$(uname -m)
case "$os/$arch" in
    Darwin/arm64)
        version=15.0.7; package=clang+llvm-15.0.7-arm64-apple-darwin22.0
        sha256=867c6afd41158c132ef05a8f1ddaecf476a26b91c85def8e124414f9a9ba188d ;;
    Darwin/x86_64)
        version=15.0.7; package=clang+llvm-15.0.7-x86_64-apple-darwin21.0
        sha256=d16b6d536364c5bec6583d12dd7e6cf841b9f508c4430d9ee886726bd9983f1c ;;
    Linux/x86_64)  # 15.0.7 has no Linux x86-64 package
        version=15.0.6; package=clang+llvm-15.0.6-x86_64-linux-gnu-ubuntu-18.04
        sha256=38bc7f5563642e73e69ac5626724e206d6d539fbef653541b34cae0ba9c3f036 ;;
    *)
        echo "setup_llvm.sh: no LLVM 15 package is set up for $os $arch." >&2
        echo "Install LLVM 15 another way and build with: make LLVM_CONFIG=/path/to/llvm-config" >&2
        exit 1 ;;
esac

toolchain=$(cd "$(dirname "$0")/.." && pwd)/toolchain
dest=$toolchain/llvm-$version
mkdir -p "$toolchain"

if [ ! -x "$dest/bin/llvm-config" ]; then
    url=https://github.com/llvm/llvm-project/releases/download/llvmorg-$version/$package.tar.xz
    archive=$toolchain/$package.tar.xz
    echo "Downloading $package.tar.xz (about 650 MB)"
    # A connection that stalls (under 1 KB/s for 30 s) is dropped and the
    # download resumed where it stopped.
    attempt=1
    until curl -fL --connect-timeout 20 --speed-limit 1024 --speed-time 30 -C - -o "$archive.part" "$url"; do
        if [ "$attempt" -ge 6 ]; then
            echo "setup_llvm.sh: the download failed $attempt times; run the script again to resume it" >&2
            exit 1
        fi
        attempt=$((attempt + 1))
        echo "Download interrupted; resuming (attempt $attempt of 6)"
        sleep 3
    done
    mv "$archive.part" "$archive"

    if command -v sha256sum >/dev/null 2>&1; then
        actual=$(sha256sum "$archive" | cut -d' ' -f1)
    else
        actual=$(shasum -a 256 "$archive" | cut -d' ' -f1)
    fi
    if [ "$actual" != "$sha256" ]; then
        echo "setup_llvm.sh: SHA-256 mismatch for $package.tar.xz (expected $sha256, got $actual)" >&2
        rm -f "$archive"
        exit 1
    fi

    echo "Unpacking into toolchain/llvm-$version"
    rm -rf "$dest.part"
    mkdir -p "$dest.part"
    # GNU tar needs --wildcards for the library pattern; bsdtar (macOS) does not.
    wildcards=
    if tar --version 2>/dev/null | grep -q 'GNU tar'; then wildcards=--wildcards; fi
    tar -xf "$archive" -C "$dest.part" --strip-components=1 $wildcards \
        "$package/bin/llvm-config" "$package/include/llvm" "$package/include/llvm-c" "$package/lib/libLLVM*.a"
    "$dest.part/bin/llvm-config" --version >/dev/null
    rm -rf "$dest"
    mv "$dest.part" "$dest"
    rm -f "$archive"
fi

ln -sfn "llvm-$version" "$toolchain/llvm"
echo "LLVM $("$dest/bin/llvm-config" --version) is ready in toolchain/. Build with: make && make test"
