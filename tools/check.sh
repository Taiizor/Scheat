#!/bin/sh
# Everything CI does, on your own machine. usage: tools/check.sh [STEP...]
# Steps (default: all but the last two): c sanitizers rust go csharp versions windows fuzz
#   windows  builds with MinGW-w64 and runs the tests under Wine
#   fuzz     runs the fuzzers for five minutes; needs Clang
set -eu
cd "$(dirname "$0")/.."
OUT=${OUT:-$PWD/out/check}
mkdir -p "$OUT"
jobs=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)
build() { # name, further CMake options
    name=$1
    shift
    cmake -S c -B "$OUT/$name" "$@" > /dev/null
    cmake --build "$OUT/$name" --parallel "$jobs" > "$OUT/$name.log" 2>&1 || { cat "$OUT/$name.log"; exit 1; }
}
[ $# -gt 0 ] || set -- c sanitizers rust go csharp versions
for step; do
    echo "== $step"
    case $step in
    c)
        build c -DCMAKE_C_FLAGS=-Werror
        ctest --test-dir "$OUT/c" --output-on-failure -j 2
        ;;
    sanitizers)
        build asan -DSCHEAT_SANITIZE=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo
        ctest --test-dir "$OUT/asan" --output-on-failure -j 2
        build tsan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_C_FLAGS=-fsanitize=thread
        ctest --test-dir "$OUT/tsan" --output-on-failure -R "threads|limits|api"
        ;;
    rust) (cd rust && cargo fmt --check && cargo clippy --all-targets -- -D warnings && cargo test --release) ;;
    go) (cd go && test -z "$(gofmt -l .)" && go vet ./... && go test -timeout 30m ./...) ;;
    csharp) (cd csharp && dotnet build -c Release && dotnet test -c Release --no-build) ;;
    versions) python3 tools/version.py ;;
    windows)
        build windows -DCMAKE_SYSTEM_NAME=Windows -DCMAKE_C_COMPILER=x86_64-w64-mingw32-gcc -DCMAKE_EXE_LINKER_FLAGS=-static
        wine "$OUT/windows/tests/scheat-tests.exe"
        printf '#!/bin/sh\nexec wine "%s" "$@"\n' "$OUT/windows/scheat.exe" > "$OUT/scheat-wine"
        chmod +x "$OUT/scheat-wine"
        WINDOWS=1 LC_ALL=C.UTF-8 sh c/tests/cli_test.sh "$OUT/scheat-wine"
        ;;
    fuzz)
        build fuzz -DCMAKE_C_COMPILER=clang -DSCHEAT_BUILD_FUZZERS=ON -DSCHEAT_SANITIZE=ON -DSCHEAT_BUILD_TESTS=OFF -DSCHEAT_BUILD_CLI=OFF -DCMAKE_BUILD_TYPE=RelWithDebInfo
        (cd "$OUT" && "$OLDPWD/tools/fuzz.sh" "$OUT/fuzz" 300)
        ;;
    *)
        echo "unknown step: $step"
        exit 2
        ;;
    esac
done
echo "== all checks passed"
