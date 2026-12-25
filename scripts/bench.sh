#!/usr/bin/env bash
# Run the myalloc vs glibc malloc benchmarks (builds first if needed).
set -euo pipefail

cd "$(dirname "$0")/.."
make bench
