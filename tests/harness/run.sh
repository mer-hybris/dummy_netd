#!/bin/sh
# Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
#
# SPDX-License-Identifier: BSD-3-Clause
#
# run.sh [workdir]
#
# Builds the harness and runs it under ASan+UBSan and TSan (gcc and
# clang) and valgrind. Needs only glib. Keep workdir short: it holds the
# sockets.
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
WORK=${1:-$HERE/../../build/tests}
mkdir -p "$WORK"
WORK=$(cd "$WORK" && pwd)
GLIB="$(pkg-config --cflags --libs glib-2.0) -lpthread"
# DNS_PROXY_C / DUMMY_NETD_C let mutate.sh build against altered copies
SRC_DEFINES="${DNS_PROXY_C:+-DDNS_PROXY_C=\"$DNS_PROXY_C\"} ${DUMMY_NETD_C:+-DDUMMY_NETD_C=\"$DUMMY_NETD_C\"}"
# -Wno-missing-field-initializers: clang flags dummy_netd.c's { NULL }
# GOptionEntry terminator, which C zero-fills
COMMON="-g -O1 -fno-omit-frame-pointer -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -Werror -DUSE_SYSTEMD=1 -I$HERE/../include -I$HERE -I$HERE/../.."
# Only these configurations, e.g. CONFIGS="asan-gcc" for a quick run
CONFIGS=${CONFIGS:-asan-gcc asan-clang tsan-gcc tsan-clang memcheck}
fail=0

build() {
	name=$1; cc=$2; shift 2
	# shellcheck disable=SC2086
	$cc $COMMON $SRC_DEFINES "$@" "$HERE/test.c" "$HERE/fakes.c" -o "$WORK/test-$name" $GLIB \
		>"$WORK/build-$name.log" 2>&1 || { echo "FAIL build $name"; cat "$WORK/build-$name.log"; fail=1; return 1; }
}

run() {
	name=$1; shift
	mkdir -p "$WORK/run-$name"
	if "$@" "$WORK/test-$name" "$WORK/run-$name" >"$WORK/$name.log" 2>&1; then
		echo "PASS $name ($(grep -c '^ok ' "$WORK/$name.log") tests)"
	else
		echo "FAIL $name"; grep -v '^ok ' "$WORK/$name.log" | tail -40; fail=1
	fi
}

want() {
	case " $CONFIGS " in *" $1 "*) return 0;; esac
	return 1
}

export ASAN_OPTIONS=detect_leaks=1:abort_on_error=1:strict_string_checks=1:detect_stack_use_after_return=1
export UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1
export TSAN_OPTIONS="halt_on_error=1:second_deadlock_stack=1:suppressions=$HERE/tsan.supp"
export G_SLICE=always-malloc G_DEBUG=gc-friendly
# The symbolizer otherwise reaches for debuginfod
export DEBUGINFOD_URLS=

want asan-gcc && build asan-gcc gcc -fsanitize=address,undefined -fno-sanitize-recover=all && run asan-gcc
want asan-clang && build asan-clang clang -fsanitize=address,undefined,integer,nullability -fno-sanitize-recover=all \
	-fno-sanitize=unsigned-integer-overflow,unsigned-shift-base && run asan-clang
want tsan-gcc && build tsan-gcc gcc -fsanitize=thread && run tsan-gcc
want tsan-clang && build tsan-clang clang -fsanitize=thread && run tsan-clang
if want memcheck; then
	if command -v valgrind >/dev/null 2>&1; then
		build memcheck gcc && run memcheck valgrind --error-exitcode=99 --leak-check=full \
			--show-leak-kinds=definite,indirect --errors-for-leak-kinds=definite,indirect \
			--quiet
	else
		echo "valgrind not installed; skipped"
	fi
fi

exit $fail
