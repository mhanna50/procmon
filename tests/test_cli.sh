#!/bin/sh
set -eu

expect_fail() {
    if "$@" >/dev/null 2>&1; then
        echo "Expected failure but command succeeded: $*"
        exit 1
    fi
}

./procmon --help >/dev/null
expect_fail ./procmon --interval=0
expect_fail ./procmon --sort=bad
expect_fail ./procmon --pid=0
expect_fail ./procmon --name=
expect_fail ./procmon --top=0
expect_fail ./procmon --limit=0

echo "CLI tests passed."
