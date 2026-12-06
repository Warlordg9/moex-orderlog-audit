# Сборка и запуск

Команды выполняются из корня репозитория. Исходному проекту нужны CMake 3.20+,
C++20 и Python 3.9+ для интеграционных тестов. Расширение использует тот же
компилятор и стандарт, без дополнительных библиотек. Целевые платформы расширения —
macOS и Linux с поддержкой атомарного no-replace rename. Локальные прогоны выполнены
на macOS arm64.

Подготовка среды при отсутствии инструментов:

```sh
# macOS с Homebrew, при необходимости xcode-select --install
brew install cmake python
# Ubuntu
sudo apt-get install cmake g++ python3
```

Выберите новый временный каталог. Исходное дерево не используется для артефактов сборки.

```sh
run_root=$(mktemp -d)

cmake -S . -B "$run_root/base" -DCMAKE_BUILD_TYPE=Release
cmake --build "$run_root/base" --parallel
PYTHONDONTWRITEBYTECODE=1 ctest --test-dir "$run_root/base" --output-on-failure

"$run_root/base/olv" tests/data/sample_orderlog.csv \
  --instruments tests/data/sample_instruments.csv --source-id demo --out "$run_root/original"
python3 scripts/verify_example.py "$run_root/original"
```

По умолчанию оригинал получает GoogleTest 1.15.2 и Google Benchmark 1.9.1.
Если архивы уже распакованы локально, передайте CMake абсолютные пути
`-DFETCHCONTENT_SOURCE_DIR_GOOGLETEST=/path/to/googletest-1.15.2` и
`-DFETCHCONTENT_SOURCE_DIR_BENCHMARK=/path/to/benchmark-1.9.1`. Для сборки одного
исходного CLI в другом build dir доступны `-DOLV_BUILD_TESTS=OFF -DOLV_BUILD_BENCH=OFF`.
Исходные `events.csv`, `best_quotes.csv` и `quality_report.json` описаны в
[контракте исходного проекта](../../docs/design.md).

```sh
cmake -S extensions -B "$run_root/enhanced" -DCMAKE_BUILD_TYPE=Release
cmake --build "$run_root/enhanced" --parallel
ctest --test-dir "$run_root/enhanced" --output-on-failure

"$run_root/enhanced/olv_research" tests/data/sample_orderlog.csv \
  --instruments tests/data/sample_instruments.csv --source-id demo \
  --depth-every 1 --buckets 5 --bucket-ticks 5 --sweep-qty 20 --out "$run_root/research"
diff -r "$run_root/original" "$run_root/research/audit"
head -n 5 "$run_root/research/features.csv"
cat "$run_root/research/research_report.json"
```

Вместо справочника можно указать `--step 0.01`, вместо файла — `-` для stdin.
`--source-id` сохраняет стабильный идентификатор для сопоставления двух способов ввода.
`--manifest FILE` и `--boundaries FILE` передаются исходным адаптерам. Режим
`--audit-only` пишет только исходные артефакты в `NEW_DIR/audit/`. По умолчанию
пишутся признаки, диагностика и сводка без индекса глубины. `--contiguous-no`
включайте лишь для поставки со сквозной нумерацией. Параметры глубины и sweep
описаны в [NEW_FEATURES.md](NEW_FEATURES.md).

## Оригинальный микробенчмарк и сквозное сравнение

```sh
"$run_root/base/bench/olv_bench" --benchmark_min_time=0.05s --benchmark_repetitions=3 \
  --benchmark_out="$run_root/original-benchmark.json" --benchmark_out_format=json

python3 extensions/tools/compare.py --workdir "$run_root/comparison" \
  --baseline "$run_root/base/olv" --enhanced "$run_root/enhanced/olv_research" \
  --repeat 5 --sizes 25000 250000 --keep-examples
```

Передайте только `--workdir` и параметры прогона, чтобы скрипт сам собрал обе версии
и исполнил оба набора CTest. Для локальных распакованных зависимостей используйте
`--gtest-source` и `--benchmark-source`. Каталог должен быть новым и находиться
за пределами репозитория. Файлы `comparison.json`, `comparison.md` и `integrity.json`
записываются туда. Целиком сохраняются только образцы при `--keep-examples`, а
остальные временные отчёты удаляются после контрольных хешей.

Если доступен канонический полный день SBER, добавьте к сравнению опции:

```text
--input /path/to/SBER-2014-09-01.csv --instruments docs/data/instruments.csv
--manifest docs/data/SBER-2014-09-01.manifest
```

Подготовка архива и проверка свечей описаны в
[исходном руководстве по данным](../../docs/data/README.md).
