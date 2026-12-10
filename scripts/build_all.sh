#!/usr/bin/env bash
set -euo pipefail

# Build, test, and install all csilk-ai packages in topological dependency order
# against an installed csilk prefix.
#
# Usage:
#   ./scripts/build_all.sh [--shared] [--tidy] [--fuzzers] [--fuzz-time N] [--benchmarks] [PREFIX]

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

BUILD_SHARED="OFF"
TIDY=0
FUZZERS=0
FUZZ_TIME=30
BENCHMARKS=0
PREFIX=""

while [ $# -gt 0 ]; do
  case "$1" in
    --shared)
      BUILD_SHARED="ON"
      ;;
    --tidy)
      TIDY=1
      ;;
    --fuzzers)
      FUZZERS=1
      ;;
    --fuzz-time)
      shift
      FUZZ_TIME="${1:?--fuzz-time requires a value (seconds)}"
      ;;
    --benchmarks)
      BENCHMARKS=1
      ;;
    -h|--help)
      echo "Usage: $0 [--shared] [--tidy] [--fuzzers] [--fuzz-time N] [--benchmarks] [PREFIX]"
      exit 0
      ;;
    *)
      PREFIX="$1"
      ;;
  esac
  shift
done

if [ -z "$PREFIX" ]; then
  PREFIX="${CSILK_PREFIX:-/tmp/csilk-prefix}"
fi

BUILD_ROOT="${CSILK_AI_BUILD_ROOT:-/tmp/csilk-ai-build}"
mkdir -p "$PREFIX" "$BUILD_ROOT"

NPROC="$(nproc 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"
PACKAGES=(vector raft ai workflow mcp)

for pkg in "${PACKAGES[@]}"; do
  echo "============================================================"
  echo "==> Building & testing packages/$pkg (prefix=$PREFIX)"
  echo "============================================================"
  src="$REPO_ROOT/packages/$pkg"
  bld="$BUILD_ROOT/$pkg"
  cmake -B "$bld" -S "$src" \
    -DCMAKE_PREFIX_PATH="$PREFIX" \
    -DCSILK_BUILD_SHARED="$BUILD_SHARED" \
    -DCSILK_BUILD_TESTS=ON \
    -DCSILK_BUILD_FUZZERS="$FUZZERS" \
    -DCSILK_BUILD_BENCHMARKS="$BENCHMARKS" \
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
  cmake --build "$bld" -j"$NPROC"
  ctest --test-dir "$bld" --output-on-failure --timeout 90

  if [ "$TIDY" -eq 1 ]; then
    command -v clang-tidy >/dev/null || { echo "clang-tidy not found" >&2; exit 1; }
    mapfile -t tidy_sources < <(find "$src/src" -name '*.c' | sort)
    echo "==> clang-tidy packages/$pkg (${#tidy_sources[@]} files)"
    clang-tidy --quiet \
      --warnings-as-errors='*' \
      --extra-arg=-Wno-everything \
      --extra-arg=-std=gnu23 \
      -p "$bld" \
      "${tidy_sources[@]}"
  fi

  if [ "$FUZZERS" -eq 1 ]; then
    fuzz_corpus="$(mktemp -d)"
    if [ -d "$src/fuzz/corpus" ]; then
      cp -r "$src/fuzz/corpus/." "$fuzz_corpus/"
    fi
    mapfile -t fuzz_bins < <(find "$bld" -maxdepth 1 -type f -name 'fuzz_*' | sort)
    for bin in "${fuzz_bins[@]}"; do
      echo "==> Smoke-running $(basename "$bin") for ${FUZZ_TIME}s"
      "$bin" -max_total_time="$FUZZ_TIME" "$fuzz_corpus"
    done
    rm -rf "$fuzz_corpus"
  fi

  if [ "$BENCHMARKS" -eq 1 ]; then
    mapfile -t bench_bins < <(find "$bld" -maxdepth 1 -type f -name 'bench_*' | sort)
    for bin in "${bench_bins[@]}"; do
      echo "==> Running $(basename "$bin")"
      "$bin"
    done
  fi

  cmake --install "$bld" --prefix "$PREFIX"
done

echo "✅ All csilk-ai packages built, tested, and installed to $PREFIX"
