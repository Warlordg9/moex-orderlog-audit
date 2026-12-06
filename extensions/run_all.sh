#!/usr/bin/env bash
set -euo pipefail

run_root=$(mktemp -d)
echo "run_root=$run_root"

echo "== 2. build original =="
cmake -S . -B "$run_root/base" -DCMAKE_BUILD_TYPE=Release
cmake --build "$run_root/base" --parallel
PYTHONDONTWRITEBYTECODE=1 ctest --test-dir "$run_root/base" --output-on-failure

echo "== 3. original CLI + verify =="
"$run_root/base/olv" tests/data/sample_orderlog.csv \
  --instruments tests/data/sample_instruments.csv --source-id demo --out "$run_root/original"
python3 scripts/verify_example.py "$run_root/original"

echo "== 4. build enhanced =="
cmake -S extensions -B "$run_root/enhanced" -DCMAKE_BUILD_TYPE=Release
cmake --build "$run_root/enhanced" --parallel
ctest --test-dir "$run_root/enhanced" --output-on-failure

echo "== 5. enhanced CLI + diff =="
"$run_root/enhanced/olv_research" tests/data/sample_orderlog.csv \
  --instruments tests/data/sample_instruments.csv --source-id demo \
  --depth-every 1 --buckets 5 --bucket-ticks 5 --sweep-qty 20 --out "$run_root/research"
diff -r "$run_root/original" "$run_root/research/audit"
head -n 5 "$run_root/research/features.csv"
cat "$run_root/research/research_report.json"

echo "== 6. bench + compare =="
"$run_root/base/bench/olv_bench" --benchmark_min_time=0.05s --benchmark_repetitions=3 \
  --benchmark_out="$run_root/original-benchmark.json" --benchmark_out_format=json

python3 extensions/tools/compare.py --workdir "$run_root/comparison" \
  --baseline "$run_root/base/olv" --enhanced "$run_root/enhanced/olv_research" \
  --repeat 5 --sizes 25000 250000 --keep-examples
