# dummy_netd tests and hardening

Everything here runs on the build host. No binder device, Android container or
network is needed.

## The harness (`harness/`)

`test.c` includes the real `dns_proxy.c` and `dummy_netd.c`, unchanged, and
runs them against the stand-ins in `fakes.c` and `include/`:

- the DNS proxy is served from a socket in a work directory
  (`-DDNS_PROXY_PATH` points it there);
- `getaddrinfo()` returns lists each test builds, or glibc's real answer for
  numeric addresses;
- libgbinder records what `netd_run()` registers. libglibutil's log and
  `sd_notify()` are stand-ins too.

The tests cover:

- bionic `ai_flags` conversion in both directions, `^` for an absent name, and
  parsing of the hint fields.
- The whole reply on the wire: `222` and the records, `401` on failure, and no
  reply for unknown or empty commands.
- The command limit (`DNS_COMMAND_MAX`) and the client limit
  (`DNS_CLIENT_MAX`), the five-second idle timeout, and a client that goes
  away before its reply.
- The socket's mode and close-on-exec flag, stale-socket replacement,
  restart, and paths that are missing or too long.
- `netd_run()` registering HIDL and AIDL netd with the right interface, slot
  and stability, `READY=1`, `SIGTERM`, and releasing everything.
- The command-line options.

Each test also fails if it leaves a file descriptor open, leaves a resolver
result unfreed, or makes glib log a warning or critical.

    tests/harness/run.sh [workdir]      # default build/tests

`run.sh` builds the harness five times and runs each build:

| build      | compiler | checks |
|------------|----------|--------|
| asan-gcc   | gcc      | ASan + UBSan |
| asan-clang | clang    | ASan + UBSan, plus clang's integer and nullability checks |
| tsan-gcc   | gcc      | TSan |
| tsan-clang | clang    | TSan |
| memcheck   | gcc      | valgrind memcheck |

The worker threads are real, so TSan sees the main loop and the workers race
for real. `CONFIGS="asan-gcc"` runs a subset.

    tests/harness/mutate.sh [workdir]   # default build/mutate

`mutate.sh` is the check on the tests themselves. It breaks one behaviour at a
time in a copy of the sources, builds the harness against that copy, and
expects the harness to fail. Each mutant is one deleted line, one flipped
comparison or one swapped field. A mutant that survives fails the run. So does
one whose pattern no longer matches the source: update the pattern when the
code moves.

## Static analysis (`static-analysis.sh`, `cocci/`)

The script runs these tools over `dns_proxy.c` and `dummy_netd.c`, against the
real libgbinder, libglibutil, glib and libsystemd headers:

- gcc `-fanalyzer` at -O0 and -O2
- clang `--analyze` with the alpha unix/security/core checkers
- clang-tidy
- cppcheck with `--enable=all --check-level=exhaustive --inconclusive`
- flawfinder
- sparse
- Coccinelle, with the rules in `cocci/`

A finding fails the run. `HARNESS=1` checks the harness's own C as well. Point
`DUMMY_NETD_CFLAGS` at a sysroot when the libraries are not installed on the
host; the script's header shows how. A tool that is not installed is reported
as skipped, not as passed.

Any check the script turns off has its reason next to it:

- clang's Annex K advice: glibc has no `*_s` functions.
- clang-tidy's int-to-pointer and multi-level pointer checks:
  `GINT_TO_POINTER()` and `GOptionEntry` are glib's API.

flawfinder's level 1 hits are printed as notes rather than failures. Those
seen in the sources:

| hit | why it is fine |
|-----|----------------|
| `read()` in `read_command()` | bounded by the buffer, one byte at a time |
| `strlen()` on the canonical name | glibc returns it NUL-terminated |
| `strlen()` on `DNS_PROXY_PATH` | a NUL-terminated constant |
| `strncpy()` into `sun_path` | after a memset, length checked first |
| `umask()` around `bind()` | that is the point: the socket is created 0660 |

## Building for the device

The Makefile is unchanged by any of this, and `make` builds what it always
did. `make test` runs `harness/run.sh`.
