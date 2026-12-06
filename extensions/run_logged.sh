#!/usr/bin/env bash
set -euo pipefail

repo_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)"
runs_root="$repo_root/extensions/runs"
cd "$repo_root"
export PYTHONDONTWRITEBYTECODE=1

usage() {
    cat <<'HELP'
Использование:
  bash extensions/run_logged.sh [all]
  bash extensions/run_logged.sh init
  bash extensions/run_logged.sh {build|demo|benchmark} RUN_DIR

init печатает путь нового запуска. all выполняет build, demo и benchmark в одном запуске.
Логи и итоговые отчёты сохраняются под extensions/runs/.
Переменные среды: OLV_JOBS, OLV_GTEST_SOURCE, OLV_BENCHMARK_SOURCE.
HELP
}

new_run() {
    local temp_root work run
    temp_root="$(cd -- "${TMPDIR:-/tmp}" && pwd -P)" || return
    case "$temp_root/" in
        "$repo_root/"*) printf 'TMPDIR должен быть вне репозитория.\n' >&2; return 1 ;;
    esac

    work="$(mktemp -d "$temp_root/olv-work.XXXXXX")" || return
    run="$(mktemp -d "$runs_root/run-$(date +%Y%m%d-%H%M%S)-XXXXXX")" || return
    mkdir "$run/logs" "$run/results" || return
    printf '%s\n' "$work" >"$run/workdir.txt" || return
    printf 'stage=init\nexit_code=0\nstarted_at=%s\nwork_dir=%s\n' \
        "$(date '+%Y-%m-%d %H:%M:%S %z')" "$work" >"$run/logs/init.log" || return
    printf '%s\n' "$run"
}

load_run() {
    run_dir="$(cd -- "$1" && pwd -P)"
    case "$run_dir" in
        "$runs_root"/run-*) ;;
        *) printf 'Укажите RUN_DIR, полученный командой init.\n' >&2; return 1 ;;
    esac
    work_dir="$(cat "$run_dir/workdir.txt")"
    if [[ ! -d "$work_dir" ]]; then
        printf 'Временная папка исчезла. Создайте новый запуск командой init.\n' >&2
        return 1
    fi
    base_dir="$work_dir/base"
    enhanced_dir="$work_dir/enhanced"
}

logged() {
    local log="$stage_dir/logs/$1.log"
    shift
    local status=0
    {
        printf '$'
        printf ' %q' "$@"
        printf '\n'
    } | tee "$log"
    "$@" 2>&1 | tee -a "$log" || status=$?
    printf '\nexit_code=%s\n' "$status" | tee -a "$log"
    return "$status"
}

build_phase() {
    local jobs="${OLV_JOBS:-4}"
    local options=(-S . -B "$base_dir" -DCMAKE_BUILD_TYPE=Release)
    if [[ -n "${OLV_GTEST_SOURCE:-}" ]]; then
        options+=("-DFETCHCONTENT_SOURCE_DIR_GOOGLETEST=$OLV_GTEST_SOURCE")
    fi
    if [[ -n "${OLV_BENCHMARK_SOURCE:-}" ]]; then
        options+=("-DFETCHCONTENT_SOURCE_DIR_BENCHMARK=$OLV_BENCHMARK_SOURCE")
    fi

    logged 01-base-configure cmake "${options[@]}"
    logged 02-base-build cmake --build "$base_dir" --parallel "$jobs"
    logged 03-base-ctest ctest --test-dir "$base_dir" --output-on-failure
    logged 04-enhanced-configure cmake -S extensions -B "$enhanced_dir" -DCMAKE_BUILD_TYPE=Release
    logged 05-enhanced-build cmake --build "$enhanced_dir" --parallel "$jobs"
    logged 06-enhanced-ctest ctest --test-dir "$enhanced_dir" --output-on-failure
}

check_build() {
    local binary
    for binary in "$@"; do
        if [[ ! -x "$binary" ]]; then
            printf 'Бинарник не найден: %s\nСначала выполните build для этого RUN_DIR.\n' \
                "$binary" >&2
            return 1
        fi
    done
}

demo_phase() {
    local original="$stage_dir/results/original"
    local research="$stage_dir/results/research"
    local input=tests/data/sample_orderlog.csv
    local instruments=tests/data/sample_instruments.csv

    logged 00-check-build check_build "$base_dir/olv" "$enhanced_dir/olv_research"
    logged 01-original "$base_dir/olv" "$input" --instruments "$instruments" \
        --source-id demo --out "$original"
    logged 02-verify-original python3 scripts/verify_example.py "$original"
    logged 03-research "$enhanced_dir/olv_research" "$input" --instruments "$instruments" \
        --source-id demo --depth-every 1 --buckets 5 --bucket-ticks 5 --sweep-qty 20 --out "$research"
    logged 04-diff-audit diff -r "$original" "$research/audit"
    logged 05-features head -n 5 "$research/features.csv"
    logged 06-research-report cat "$research/research_report.json"
}

benchmark_phase() {
    logged 00-check-build check_build "$base_dir/olv" "$base_dir/bench/olv_bench" \
        "$enhanced_dir/olv_research"
    logged 01-original-benchmark "$base_dir/bench/olv_bench" \
        --benchmark_min_time=0.05s --benchmark_repetitions=3 \
        --benchmark_out="$stage_dir/results/original-benchmark.json" --benchmark_out_format=json
    logged 02-comparison python3 extensions/tools/compare.py --workdir "$stage_dir/comparison" \
        --baseline "$base_dir/olv" --enhanced "$enhanced_dir/olv_research" \
        --repeat 5 --sizes 25000 250000 --keep-examples
}

archive_stage() {
    local status="$1"
    trap - EXIT
    local name="${stage_dir##*/}"
    local file case_dir stderr_dir
    if [[ "$phase" == benchmark ]]; then
        for file in comparison.md comparison.json integrity.json; do
            if [[ -f "$stage_dir/comparison/$file" ]]; then
                cp "$stage_dir/comparison/$file" "$stage_dir/results/"
            fi
        done
        for case_dir in "$stage_dir/comparison/"*/; do
            [[ -d "$case_dir" ]] || continue
            stderr_dir="$stage_dir/logs/stderr-$(basename -- "$case_dir")"
            for file in "$case_dir"*.stderr; do
                [[ -f "$file" ]] || continue
                mkdir -p "$stderr_dir"
                cp "$file" "$stderr_dir/"
            done
        done
    fi
    printf 'stage=%s\nexit_code=%s\nfinished_at=%s\nwork_dir=%s\n' \
        "$phase" "$status" "$(date '+%Y-%m-%d %H:%M:%S %z')" "$stage_dir" \
        >"$stage_dir/logs/status.txt"
    cp -R "$stage_dir/logs" "$run_dir/logs/$name"
    printf '\nЛоги этапа (%s) %s\n' "$status" "$run_dir/logs/$name"
    if [[ "$phase" != build ]]; then
        cp -R "$stage_dir/results" "$run_dir/results/$name"
        printf 'Отчёты этапа %s\n' "$run_dir/results/$name"
    fi
    exit "$status"
}

run_stage() (
    phase="$1"
    stage_dir="$(mktemp -d "$work_dir/$phase.XXXXXX")"
    mkdir "$stage_dir/logs" "$stage_dir/results"
    trap 'archive_stage "$?"' EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM
    printf '\nЭтап %s · рабочая папка %s\n' "$phase" "$stage_dir"

    case "$phase" in
        build) build_phase ;;
        demo) demo_phase ;;
        benchmark) benchmark_phase ;;
    esac
)

action="${1:-all}"
case "$action" in
    -h|--help) usage ;;
    init)
        [[ "$#" == 1 ]] || { usage >&2; exit 2; }
        new_run
        ;;
    all)
        [[ "$#" -le 1 ]] || { usage >&2; exit 2; }
        run_dir="$(new_run)"
        load_run "$run_dir"
        printf 'Папка запуска %s\n' "$run_dir"
        run_stage build
        run_stage demo
        run_stage benchmark
        printf '\nЗапуск завершён. Логи и отчёты в %s\n' "$run_dir"
        ;;
    build|demo|benchmark)
        [[ "$#" == 2 ]] || { usage >&2; exit 2; }
        load_run "$2"
        run_stage "$action"
        ;;
    *) usage >&2; exit 2 ;;
esac
