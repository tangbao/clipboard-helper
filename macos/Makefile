.PHONY: build build-release build-universal clean generate-proto test bench-build bench bench-smoke

# Debug build
build:
	swift build

# Run unit tests
test:
	swift test

# Release build (current arch)
build-release:
	swift build -c release

# Universal binary (arm64 + x86_64) for distribution
build-universal:
	swift build -c release --arch arm64
	swift build -c release --arch x86_64
	mkdir -p .build/universal
	lipo -create \
		.build/arm64-apple-macosx/release/ClipboardHelper \
		.build/x86_64-apple-macosx/release/ClipboardHelper \
		-output .build/universal/ClipboardHelper

# Benchmark tools, see "Benchmark" in the root README. A package of their own:
# they never become part of the helper.
bench-build: build-release
	bash Benchmarks/build.sh

# Measure this checkout. BENCH_ARGS="--filter file" etc. are passed on.
bench: bench-build
	.build/bench/HelperBench --helper .build/release/ClipboardHelper $(BENCH_ARGS)

# Run every scenario once and check only the contents
bench-smoke: bench-build
	.build/bench/HelperBench --helper .build/release/ClipboardHelper --smoke $(BENCH_ARGS)

# Generate Swift protobuf sources
generate-proto:
	bash Scripts/generate-proto.sh

# Clean build artifacts
clean:
	swift package clean
	rm -rf .build

# Install the helper binary to /usr/local/bin (for development)
install: build-release
	cp .build/release/ClipboardHelper /usr/local/bin/clipboard-helper

# Run with a test socket
run:
	swift run ClipboardHelper --socket /tmp/clipboard-helper.sock --verbose
