#!/bin/bash
# P6 (Roadmap): regenerates every table from scratch, building the gcc preset first, then running
# tools/eval/run_all.py; arguments pass through (--runs, --only)
set -euo pipefail
cd "$(dirname "$0")/../.."
mkdir -p build
for preset in gcc; do
	cmake --workflow --preset "$preset" --fresh > "build/$preset.log" 2>&1 ||
		{ echo "the $preset preset failed: build/$preset.log" >&2; exit 1; }
done
exec third_party/venv/bin/python -m tools.eval.run_all "$@"
