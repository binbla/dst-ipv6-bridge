.PHONY: all test perf verify release

all:
	./build.sh

test: all
	python3 tests/integration.py

perf: all
	python3 tests/benchmark.py --json dist/performance.json

verify: test perf

release:
	./build.sh release
