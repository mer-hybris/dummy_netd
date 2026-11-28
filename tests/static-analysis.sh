#!/bin/sh
# Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
#
# SPDX-License-Identifier: BSD-3-Clause
#
# static-analysis.sh
#
# Fails on any finding from gcc -fanalyzer (-O0, -O2), clang --analyze,
# clang-tidy, cppcheck, flawfinder, sparse and cocci/. Needs the real
# library headers, e.g. for a Yocto sysroot S:
#   DUMMY_NETD_CFLAGS="--sysroot=$S -I$S/usr/include/glib-2.0 \
#       -I$S/usr/lib/glib-2.0/include -I$S/usr/include/gbinder \
#       -I$S/usr/include/gutil"
# HARNESS=1 checks tests/harness/test.c and fakes.c too, with the stand-in
# headers. A tool that is not installed is reported and skipped, not passed.
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/.." && pwd)
CFLAGS="${DUMMY_NETD_CFLAGS:-$(pkg-config --cflags libgbinder libglibutil glib-2.0 libsystemd 2>/dev/null)} -DUSE_SYSTEMD=1"
SRCS=${DUMMY_NETD_SRCS:-"$TOP/dns_proxy.c $TOP/dummy_netd.c"}
fail=0
skipped=""

run() {
	name=$1; shift
	if ! command -v "$1" >/dev/null 2>&1; then
		skipped="$skipped $name"
		echo "== $name: not installed, skipped"
		return
	fi
	echo "== $name"
	out=$("$@" 2>&1)
	status=$?
	findings=$(printf '%s\n' "$out" | grep -E "${FILTER}" || true)
	# Findings fail; so does an exit status that means "could not analyse"
	if [ -n "$findings" ] || { [ $status -ne 0 ] && [ "${IGNORE_STATUS:-0}" = 0 ]; }; then
		printf '%s\n' "${findings:-$out}"
		fail=1
	else
		echo "clean"
	fi
}

check() {
	src=$1; cflags=$2
	file_re="$(basename "$src" | sed 's/[.]/[.]/g'):[0-9]+:[0-9]+: (warning|error):"
	echo "### $(basename "$src")"

	# Bigger budget so it finishes; keep warnings that point into glib headers
	for opt in -O0 -O2; do
		FILTER='warning:|error:' IGNORE_STATUS=0 \
		run "gcc -fanalyzer $opt" gcc -c -o /dev/null $opt -fanalyzer -Wanalyzer-too-complex \
			--param=analyzer-bb-explosion-factor=200 --param=analyzer-max-enodes-per-program-point=256 \
			-Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers $cflags "$src"
	done

	# Annex K advice off: glibc has no *_s functions
	FILTER="$file_re" IGNORE_STATUS=0 \
	run "clang analyzer" clang --analyze -Xanalyzer -analyzer-output=text \
		-Xanalyzer -analyzer-checker=core,unix,deadcode,security,nullability,optin.portability,optin.core \
		-Xanalyzer -analyzer-checker=alpha.unix,alpha.security,alpha.core \
		-Xanalyzer -analyzer-disable-checker=security.insecureAPI.DeprecatedOrUnsafeBufferHandling \
		-o /dev/null $cflags "$src"

	# Off: callback signatures, GINT_TO_POINTER() and GOptionEntry are glib's
	FILTER="$file_re" IGNORE_STATUS=0 \
	run "clang-tidy" clang-tidy --quiet "$src" \
		--checks='clang-analyzer-*,bugprone-*,cert-*,concurrency-*,misc-*,performance-*,portability-*,readability-misleading-indentation,readability-suspicious-call-argument,readability-non-const-parameter,-bugprone-easily-swappable-parameters,-misc-include-cleaner,-misc-unused-parameters,-performance-no-int-to-ptr,-bugprone-multi-level-implicit-pointer-conversion,-cert-err33-c,-bugprone-assignment-in-if-condition,-clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling,-bugprone-reserved-identifier,-cert-dcl37-c,-cert-dcl51-cpp' \
		-- -Wno-unused-parameter $cflags

	FILTER=': (error|warning|style|performance|portability):' IGNORE_STATUS=1 \
	run cppcheck cppcheck --enable=all --check-level=exhaustive --inconclusive --std=c11 \
		--library=gnu --library=posix --force --inline-suppr --quiet \
		--suppress=missingIncludeSystem --suppress=missingInclude --suppress=unmatchedSuppression \
		--suppress=checkersReport --suppress=unusedFunction --suppress=staticFunction \
		--template='{file}:{line}: {severity}: {message} [{id}]' \
		-D__linux__ -D__GNUC__ -DUSE_SYSTEMD=1 ${CPPCHECK_EXTRA:-} "$src"

	# Level 1 hits are notes, level 2 and up fail
	FILTER='^.*:[0-9]+: +\[[2-5]\]' IGNORE_STATUS=1 \
	run flawfinder flawfinder --minlevel=1 --falsepositive --columns --dataonly --quiet "$src"
	if command -v flawfinder >/dev/null 2>&1; then
		flawfinder --minlevel=1 --falsepositive --columns --dataonly --quiet "$src" 2>/dev/null |
			grep -E '^.*:[0-9]+: +\[1\]' | sed 's/^/   note: /'
	fi

	# sparse has no --sysroot
	sparse_flags=$(printf '%s\n' $cflags | sed -n 's|^--sysroot=\(.*\)|-isystem \1/usr/include|p')
	FILTER="$file_re" IGNORE_STATUS=0 \
	run sparse sparse -Wsparse-all -Wno-declaration-after-statement -Wno-non-pointer-null \
		-Wno-decl -Wno-shadow $sparse_flags $(printf '%s\n' $cflags | grep -v '^--sysroot') "$src"

	for cocci in "$HERE"/cocci/*.cocci; do
		# Matches are printed as a diff; any line it marks is a finding
		FILTER='^[-+*] ' IGNORE_STATUS=0 \
		run "coccinelle $(basename "$cocci" .cocci)" spatch --very-quiet --sp-file "$cocci" "$src"
	done
}

for src in $SRCS; do
	check "$src" "$CFLAGS"
done
if [ "${HARNESS:-0}" = 1 ]; then
	harness_flags="-I$HERE/include -I$HERE/harness $(pkg-config --cflags glib-2.0) -DUSE_SYSTEMD=1"
	# The stand-ins implement libgbinder's signatures, const or not
	CPPCHECK_EXTRA=--suppress=constParameterPointer check "$HERE/harness/fakes.c" "$harness_flags"
	check "$HERE/harness/test.c" "$harness_flags -I$TOP"
fi

[ -n "$skipped" ] && echo "skipped:$skipped"
exit $fail
