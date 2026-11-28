#!/bin/sh
# Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
#
# SPDX-License-Identifier: BSD-3-Clause
#
# mutate.sh [workdir]
#
# Breaks one behaviour at a time in a copy of the sources and expects the
# harness to fail. SURVIVED and STALE mutants fail the run.
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/../.." && pwd)
WORK=${1:-$SRC/build/mutate}
mkdir -p "$WORK"
WORK=$(cd "$WORK" && pwd)
GLIB="$(pkg-config --cflags --libs glib-2.0) -lpthread"
COMMON="-g -O1 -fno-omit-frame-pointer -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -DUSE_SYSTEMD=1 -I$HERE/../include -I$HERE -I$HERE/../.. -fsanitize=address,undefined -fno-sanitize-recover=all"
export ASAN_OPTIONS=detect_leaks=1:abort_on_error=1
export UBSAN_OPTIONS=halt_on_error=1
export DEBUGINFOD_URLS=
killed=0
bad=0

# mutant <name> <dns|netd> <perl substitution, applied with -0>
mutant() {
	name=$1; which=$2; expr=$3
	case $which in
	dns) file=dns_proxy.c; define=DNS_PROXY_C ;;
	netd) file=dummy_netd.c; define=DUMMY_NETD_C ;;
	esac
	copy="$WORK/$name-$file"
	perl -0pe "$expr" "$SRC/$file" >"$copy"
	if cmp -s "$SRC/$file" "$copy"; then
		echo "STALE    $name"; bad=1; return
	fi
	# shellcheck disable=SC2086
	if ! gcc $COMMON "-D$define=\"$copy\"" "$HERE/test.c" "$HERE/fakes.c" \
		-o "$WORK/test-$name" $GLIB >"$WORK/$name.build.log" 2>&1; then
		echo "killed   $name (does not build)"; killed=$((killed + 1)); return
	fi
	rm -rf "$WORK/run-$name"; mkdir -p "$WORK/run-$name"
	timeout 120 "$WORK/test-$name" "$WORK/run-$name" >"$WORK/$name.log" 2>&1
	status=$?
	if [ $status -eq 0 ]; then
		echo "SURVIVED $name"; bad=1
		return
	fi
	how=$(grep -m1 -oE 'ERROR: [A-Za-z]+Sanitizer|runtime error|GLib-CRITICAL|^FAIL [a-z_]+' "$WORK/$name.log")
	if [ $status -eq 124 ]; then
		how="timed out${how:+, $how}"
	elif [ $status -gt 128 ]; then
		how="signal $((status - 128))${how:+, $how}"
	fi
	echo "killed   $name (${how:-exit $status})"
	killed=$((killed + 1))
}

# Flag conversion
mutant from-passive dns 's/(if \(bionic_flags & BIONIC_AI_PASSIVE\)\n\s+flags \|= )AI_PASSIVE/${1}0/'
mutant from-v4mapped-cfg dns 's/\|\| \(bionic_flags & BIONIC_AI_V4MAPPED_CFG\)\)/|| 0)/'
mutant from-addrconfig dns 's/(BIONIC_AI_ADDRCONFIG\)\n\s+flags \|= )AI_ADDRCONFIG/${1}0/'
mutant to-canonname dns 's/(if \(flags & AI_CANONNAME\)\n\s+bionic_flags \|= )BIONIC_AI_CANONNAME/${1}0/'
mutant to-numericserv dns 's/(if \(flags & AI_NUMERICSERV\)\n\s+bionic_flags \|= )BIONIC_AI_NUMERICSERV/${1}0/'
mutant to-v4mapped dns 's/(if \(flags & AI_V4MAPPED\)\n\s+bionic_flags \|= )BIONIC_AI_V4MAPPED/${1}0/'
# Field parsing
mutant hint-minus-one dns 's/\(parsed == -1\) \? 0 : \(int\) parsed/(int) parsed/'
mutant hint-trailing dns 's/ \|\| \*end \|\|/ ||/'
mutant hint-empty dns 's/ \|\| end == text//'
mutant hint-range dns 's/parsed < INT_MIN \|\| //'
mutant optional-name dns 's/"\^"\) == 0/"-") == 0/'
mutant argc dns 's/argc < 7/argc < 6/'
# Replies
mutant no-fail-reply dns 's/(if \(rc != 0\) \{\n)\s+send_code\(fd, DNS_PROXY_OPERATION_FAILED\);\n/$1/'
mutant code-separator dns "s/buf\\[3\\] = ' '/buf[3] = '-'/"
mutant no-terminator dns 's/\n\s+send_u32\(fd, 0\);\n/\n/'
mutant field-order dns 's/ai->ai_socktype\) \|\|/ai->ai_protocol) ||/'
mutant canon-nul dns 's/strlen\(ai->ai_canonname\) \+ 1/strlen(ai->ai_canonname)/'
mutant canon-dropped dns 's/if \(ai->ai_canonname\)\n/if (0)\n/'
mutant no-freeaddrinfo dns 's/\n\s+freeaddrinfo\(res\);\n/\n/'
# Commands
mutant command-limit dns 's/used \+ 1 < buflen/used + 2 < buflen/'
mutant command-name dns 's/"getaddrinfo"\) == 0/"getaddrinf") == 0/'
mutant command-prefix dns 's/g_strcmp0\(argv\[0\], "getaddrinfo"\) == 0/g_str_has_prefix(argv[0], "getaddrinfo")/'
# Clients
mutant client-max dns 's/>= DNS_CLIENT_MAX/> DNS_CLIENT_MAX/'
mutant no-rcvtimeo dns 's/setsockopt\(fd, SOL_SOCKET, SO_RCVTIMEO,\n\s+&timeout, sizeof\(timeout\)\) < 0 \|\|\n\s+//'
mutant sigpipe dns 's/MSG_NOSIGNAL/0/'
mutant worker-count dns 's/(close\(fd\);\n)\s+g_atomic_int_add\(&dns_client_count, -1\);\n(\s+return NULL;)/$1$2/'
# The listening socket
mutant socket-mode dns 's/umask\(0117\)/umask(0111)/'
mutant umask-restore dns 's/\n\s+umask\(mask\);\n/\n/'
mutant no-cloexec dns 's/SOCK_STREAM \| SOCK_NONBLOCK \| SOCK_CLOEXEC/SOCK_STREAM | SOCK_NONBLOCK/'
mutant no-unlink-stale dns 's/(sizeof\(addr.sun_path\) - 1\);\n)\s+unlink\(DNS_PROXY_PATH\);\n/$1/'
mutant no-unlink-stop dns 's/(shutdown\(fd, SHUT_RDWR\);\n\s+close\(fd\);\n)\s+unlink\(DNS_PROXY_PATH\);\n/$1/'
mutant stop-keeps-fd dns 's/dns_listen_fd = -1;\n(\s+shutdown)/$1/'
mutant stop-keeps-source dns 's/\n\s+dns_listen_source_id = 0;\n/\n/'
mutant path-length dns 's/>= sizeof\(addr.sun_path\)\)/> sizeof(addr.sun_path))/'
# dummy_netd.c
mutant hidl-iface netd 's/\(svcmgr, NETD_IFACE, netd_handler/(svcmgr, NETD_AIDL_IFACE, netd_handler/'
mutant hidl-slot netd 's/\(svcmgr, obj, NETD_SLOT\)/(svcmgr, obj, NETD_AIDL_SLOT)/'
mutant aidl-stability netd 's/\n\s+gbinder_local_object_set_stability\(obj, GBINDER_STABILITY_VINTF\);\n/\n/'
mutant device-choice netd 's/if \(!g_strcmp0\(dev, HWBINDER_DEVICE\)\)/if (g_strcmp0(dev, HWBINDER_DEVICE))/'
mutant no-proxy netd 's/if \(!dns_proxy_start\(\)\)/if (0)/'
mutant no-ready netd 's/sd_notify\(0, "READY=1"\);//'
mutant no-proxy-stop netd 's/\n\s+dns_proxy_stop\(\);\n/\n/'
mutant name-leak netd 's/\n\s+gbinder_servicename_unref\(name\);\n/\n/'
mutant object-leak netd 's/\n\s+gbinder_local_object_drop\(obj\);\n/\n/'
mutant no-servicemanager netd 's/return RET_ERR;/return RET_OK;/'
mutant empty-device netd 's/\(dev && dev\[0\]\) \? dev/dev ? dev/'
mutant extra-args netd 's/argc > 1/argc > 2/'
mutant verbose-levels netd 's/GLOG_LEVEL_DEBUG : GLOG_LEVEL_VERBOSE/GLOG_LEVEL_VERBOSE : GLOG_LEVEL_DEBUG/'
mutant log-timestamp netd 's/gutil_log_timestamp = FALSE;//'

echo "$killed killed"
exit $bad
