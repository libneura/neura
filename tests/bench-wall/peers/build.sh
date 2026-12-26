#!/usr/bin/env bash
# Keep generated files outside the checkout. No package downloads or installs.
set -euo pipefail
if [[ $# -ne 3 ]]; then
    echo 'usage: build.sh OUT NEURA_COMPILER NEURA_RUNTIME_BUILD' >&2
    exit 2
fi
mkdir -p "$1"
out=$(realpath "$1")
compiler=$(realpath "$2")
runtime=$(realpath "$3")
cd "$(dirname "$0")"
mkdir -p "$out"/{images,java,run}
chmod 700 "$out/run"
export HOME="$out" XDG_RUNTIME_DIR="$out/run" GOCACHE="$out/gocache" GOPATH="$out/gopath"
export DOTNET_CLI_HOME="$out" DOTNET_CLI_TELEMETRY_OPTOUT=1 DOTNET_NOLOGO=1
export DOTNET_GENERATE_ASPNET_CERTIFICATE=false DOTNET_CLI_WORKLOAD_UPDATE_NOTIFY_DISABLE=1
export CGO_ENABLED=0 GOTOOLCHAIN=local GOPROXY=off GOAMD64="${GOAMD64:-v1}"
{
    go version
    go env GOAMD64
    rustc --version --verbose
    dotnet --version
    dotnet --list-runtimes | cut -d' ' -f1-2
    java --version
    "${CXX:-c++}" --version
    "$compiler" --version
} > "$out/versions.txt"

"${CC:-cc}" -O2 -std=c11 measure.c -o "$out/measure"
go build -trimpath -pgo=off -o "$out/go-peer" workloads.go
rustc --edition=2024 -C opt-level=3 -C lto=fat -C codegen-units=1 -C target-cpu=native \
    workloads.rs -o "$out/rust-peer"
dotnet build Peers.csproj -c Release --artifacts-path "$out/csharp" --source "$out" --disable-build-servers
java -m jdk.compiler/com.sun.tools.javac.Main -d "$out/java" Warm.java ../java/*.java
for name in collatz mandelbrot string-building text-split parse-results hash-map object-churn binary-trees \
    closures dispatch fannkuch matrix-multiply nbody sha256 sieve sort spectral-norm; do
    "$compiler" build "../neura/$name.nra" -o "$out/images/$name.nvr"
done
bash build-warm.sh "$out" "$runtime"
