/*
 * Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Runs the real dns_proxy.c and dummy_netd.c against the stand-ins in
 * fakes.c. Usage: dummy_netd-test <workdir> [test-name...]
 */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <netdb.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include "fakes.h"

static const char* test_socket_path;
#define DNS_PROXY_PATH test_socket_path
#define getaddrinfo fake_getaddrinfo
#define freeaddrinfo fake_freeaddrinfo
#ifndef DNS_PROXY_C
#define DNS_PROXY_C "../../dns_proxy.c"
#endif
#include DNS_PROXY_C /* NOLINT(bugprone-suspicious-include) */
#undef getaddrinfo
#undef freeaddrinfo

#define main dummy_netd_main
#ifndef DUMMY_NETD_C
#define DUMMY_NETD_C "../../dummy_netd.c"
#endif
#include DUMMY_NETD_C /* NOLINT(bugprone-suspicious-include) */
#undef main

/*==========================================================================*
 * Checks
 *==========================================================================*/

static const char* current_test;
static int test_failed;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "%s:%d: %s: CHECK(%s) failed\n", __FILE__, \
            __LINE__, current_test, #cond); \
        test_failed = 1; \
    } \
} while (0)

/* For checks the rest of a test cannot go on without */
#define REQUIRE(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "%s:%d: %s: REQUIRE(%s) failed\n", __FILE__, \
            __LINE__, current_test, #cond); \
        test_failed = 1; \
        return; \
    } \
} while (0)

static char* work_dir;
static char* default_socket;

#define SECONDS(n) ((gint64) (n) * G_USEC_PER_SEC)
#define SUN_PATH_SIZE sizeof(((struct sockaddr_un) { 0 }).sun_path)

/*==========================================================================*
 * Clients, each on its own thread; glib stays on the test's thread
 *==========================================================================*/

typedef struct test_client {
    const void* data;
    size_t len;
    gboolean shut_write;    /* shutdown(SHUT_WR) after sending */
    gboolean close_early;   /* close without reading the reply */
    GByteArray* reply;
    gboolean connected;
    gboolean timed_out;
    gint done;
} TestClient;

static
int
client_connect(void)
{
    struct sockaddr_un addr;
    struct timeval timeout = { 10, 0 };
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);

    if (fd < 0)
        return -1;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    g_strlcpy(addr.sun_path, test_socket_path, sizeof(addr.sun_path));
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout,
            sizeof(timeout)) < 0 ||
        connect(fd, (struct sockaddr*) &addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* Reads until the proxy closes; FALSE if it never does */
static
gboolean
client_read_all(
    int fd,
    GByteArray* reply)
{
    guint8 buf[4096];

    for (;;) {
        ssize_t got = recv(fd, buf, sizeof(buf), 0);

        if (got > 0) {
            g_byte_array_append(reply, buf, (guint) got);
        } else if (got == 0 || errno == ECONNRESET) {
            /* A reset is how a close shows when the proxy left part of
             * what was sent unread */
            return TRUE;
        } else if (errno != EINTR) {
            return FALSE;
        }
    }
}

static
void*
client_thread(
    void* arg)
{
    TestClient* c = arg;
    int fd = client_connect();

    if (fd >= 0) {
        const char* p = c->data;
        size_t left = c->len;

        c->connected = TRUE;
        while (left > 0) {
            ssize_t wrote = send(fd, p, left, MSG_NOSIGNAL);

            if (wrote <= 0)
                break;
            p += wrote;
            left -= (size_t) wrote;
        }
        if (c->shut_write)
            shutdown(fd, SHUT_WR);
        if (!c->close_early)
            c->timed_out = !client_read_all(fd, c->reply);
        close(fd);
    }
    g_atomic_int_set(&c->done, 1);
    return NULL;
}

static
void
iterate_until(
    const gint* flag,
    gint64 timeout_us)
{
    gint64 deadline = g_get_monotonic_time() + timeout_us;

    while (!g_atomic_int_get(flag) && g_get_monotonic_time() < deadline) {
        while (g_main_context_iteration(NULL, FALSE));
        g_usleep(500);
    }
}

/* All of dns_proxy.c's workers have finished */
static
gboolean
wait_workers(
    gint64 timeout_us)
{
    gint64 deadline = g_get_monotonic_time() + timeout_us;

    while (g_atomic_int_get(&dns_client_count) > 0) {
        if (g_get_monotonic_time() > deadline)
            return FALSE;
        while (g_main_context_iteration(NULL, FALSE));
        g_usleep(500);
    }
    return TRUE;
}

static
void
client_start(
    TestClient* c,
    pthread_t* thread,
    const void* data,
    size_t len)
{
    c->data = data;
    c->len = len;
    c->reply = g_byte_array_new();
    g_atomic_int_set(&c->done, 0);
    if (pthread_create(thread, NULL, client_thread, c) != 0)
        abort();
}

static
void
client_finish(
    TestClient* c,
    pthread_t thread)
{
    iterate_until(&c->done, SECONDS(20));
    pthread_join(thread, NULL);
}

/*
 * Sends a command with its terminating NUL (len counts it) and returns the
 * whole reply, after the worker that served it has finished.
 */
static
GByteArray*
query_full(
    const void* data,
    size_t len,
    gboolean shut_write)
{
    TestClient c;
    pthread_t thread;

    memset(&c, 0, sizeof(c));
    c.shut_write = shut_write;
    client_start(&c, &thread, data, len);
    client_finish(&c, thread);
    CHECK(c.connected);
    CHECK(!c.timed_out);
    CHECK(wait_workers(SECONDS(10)));
    return c.reply;
}

static
GByteArray*
query(
    const char* command)
{
    return query_full(command, strlen(command) + 1, FALSE);
}

static
gboolean
reply_is(
    const GByteArray* reply,
    const void* data,
    gsize len)
{
    if (reply->len == len && !memcmp(reply->data, data, len))
        return TRUE;
    fprintf(stderr, "%s: reply of %u bytes, expected %u\n", current_test,
        reply->len, (guint) len);
    return FALSE;
}

/*==========================================================================*
 * The expected wire format, written independently of dns_proxy.c
 *==========================================================================*/

static
void
put_u32(
    GByteArray* a,
    guint32 v)
{
    guint32 be = htonl(v);

    g_byte_array_append(a, (const guint8*) &be, sizeof(be));
}

/* The list fakes.c builds in FAKE_RESOLVE_LIST mode */
static
GByteArray*
expected_list(
    guint count,
    const char* canonname)
{
    GByteArray* a = g_byte_array_new();
    guint i;

    g_byte_array_append(a, (const guint8*) "222 ", 4);
    for (i = 0; i < count; i++) {
        put_u32(a, 1);
        put_u32(a, 0x0002 | 0x0800);    /* bionic CANONNAME | V4MAPPED */
        if (i % 2 == 0) {
            struct sockaddr_in sin;

            memset(&sin, 0, sizeof(sin));
            sin.sin_family = AF_INET;
            sin.sin_port = htons(53);
            sin.sin_addr.s_addr = htonl(0xc0000200u + i + 1);
            put_u32(a, AF_INET);
            put_u32(a, SOCK_DGRAM);
            put_u32(a, IPPROTO_UDP);
            put_u32(a, sizeof(sin));
            g_byte_array_append(a, (const guint8*) &sin, sizeof(sin));
        } else {
            struct sockaddr_in6 sin6;
            static const guint8 prefix[4] = { 0x20, 0x01, 0x0d, 0xb8 };

            memset(&sin6, 0, sizeof(sin6));
            sin6.sin6_family = AF_INET6;
            sin6.sin6_port = htons(53);
            /* Flawfinder: ignore - 4 bytes into the 16-byte address */
            memcpy(sin6.sin6_addr.s6_addr, prefix, sizeof(prefix));
            sin6.sin6_addr.s6_addr[15] = (guint8) (i + 1);
            put_u32(a, AF_INET6);
            put_u32(a, SOCK_DGRAM);
            put_u32(a, IPPROTO_UDP);
            put_u32(a, sizeof(sin6));
            g_byte_array_append(a, (const guint8*) &sin6, sizeof(sin6));
        }
        if (i == 0 && canonname) {
            put_u32(a, (guint32) strlen(canonname) + 1);
            g_byte_array_append(a, (const guint8*) canonname,
                (guint) strlen(canonname) + 1);
        } else {
            put_u32(a, 0);
        }
    }
    put_u32(a, 0);
    return a;
}

static
gboolean
reply_matches(
    const GByteArray* reply,
    GByteArray* expected)
{
    gboolean ok = reply_is(reply, expected->data, expected->len);

    g_byte_array_unref(expected);
    return ok;
}

#define FAILED "401 "
#define FAILED_LEN 4

/*==========================================================================*
 * Fixture: a running proxy on default_socket
 *==========================================================================*/

static
gboolean
proxy_up(void)
{
    test_socket_path = default_socket;
    fake_resolver_set(FAKE_RESOLVE_FAIL, 0, NULL);
    return dns_proxy_start();
}

static
void
proxy_down(void)
{
    dns_proxy_stop();
    CHECK(wait_workers(SECONDS(10)));
    CHECK(fake_resolver_live() == 0);
    CHECK(!g_file_test(test_socket_path, G_FILE_TEST_EXISTS));
}

/*==========================================================================*
 * Flag conversion and field parsing
 *==========================================================================*/

static const struct flag_map {
    int bionic;
    int glibc;
} flag_map[] = {
    { 0x0001, AI_PASSIVE },
    { 0x0002, AI_CANONNAME },
    { 0x0004, AI_NUMERICHOST },
    { 0x0008, AI_NUMERICSERV },
    { 0x0100, AI_ALL },
    { 0x0400, AI_ADDRCONFIG },
    { 0x0800, AI_V4MAPPED }
};

static
void
test_flags_from_bionic(void)
{
    int all_bionic = 0;
    int all_glibc = 0;
    guint i;

    for (i = 0; i < G_N_ELEMENTS(flag_map); i++) {
        CHECK(convert_from_bionic_ai_flags(flag_map[i].bionic) ==
            flag_map[i].glibc);
        all_bionic |= flag_map[i].bionic;
        all_glibc |= flag_map[i].glibc;
    }
    CHECK(convert_from_bionic_ai_flags(all_bionic) == all_glibc);
    /* AI_V4MAPPED_CFG has no glibc twin and means AI_V4MAPPED */
    CHECK(convert_from_bionic_ai_flags(0x0200) == AI_V4MAPPED);
    CHECK(convert_from_bionic_ai_flags(0) == 0);
    /* Bits bionic does not define are dropped */
    CHECK(convert_from_bionic_ai_flags(0x0010 | 0x0020 | 0x1000 |
        (int) 0x80000000u) == 0);
}

static
void
test_flags_to_bionic(void)
{
    int all_bionic = 0;
    int all_glibc = 0;
    guint i;

    for (i = 0; i < G_N_ELEMENTS(flag_map); i++) {
        CHECK(convert_to_bionic_ai_flags(flag_map[i].glibc) ==
            flag_map[i].bionic);
        all_bionic |= flag_map[i].bionic;
        all_glibc |= flag_map[i].glibc;
    }
    CHECK(convert_to_bionic_ai_flags(all_glibc) == all_bionic);
    CHECK(convert_to_bionic_ai_flags(0) == 0);
#ifdef AI_IDN
    /* glibc-only flags have no bionic bit */
    CHECK(convert_to_bionic_ai_flags(AI_IDN | AI_CANONIDN) == 0);
#endif
}

static
void
test_optional_name(void)
{
    CHECK(optional_name("^") == NULL);
    CHECK(!g_strcmp0(optional_name("host.example"), "host.example"));
    CHECK(!g_strcmp0(optional_name("^^"), "^^"));
    CHECK(!g_strcmp0(optional_name(""), ""));
}

static
void
test_hint_field(void)
{
    int v = 1234;

    CHECK(hint_field("0", &v) && v == 0);
    CHECK(hint_field("17", &v) && v == 17);
    CHECK(hint_field("1026", &v) && v == 1026);
    /* bionic sends -1 for every field when it has no hints */
    CHECK(hint_field("-1", &v) && v == 0);
    CHECK(hint_field("-2", &v) && v == -2);
    CHECK(hint_field("2147483647", &v) && v == G_MAXINT);

    /* Anything that is not one whole int is refused */
    v = 1234;
    CHECK(!hint_field("", &v));
    CHECK(!hint_field("abc", &v));
    CHECK(!hint_field("12abc", &v));
    CHECK(!hint_field("0x10", &v));
    CHECK(!hint_field("2147483648", &v));
    CHECK(!hint_field("-2147483649", &v));
    CHECK(!hint_field("99999999999999999999", &v));
    CHECK(v == 1234);
}

/*==========================================================================*
 * The protocol
 *==========================================================================*/

static
void
test_query_list(void)
{
    FakeResolveCall call;
    GByteArray* reply;

    REQUIRE(proxy_up());
    fake_resolver_set(FAKE_RESOLVE_LIST, 3, "canon.example");
    /* AI_CANONNAME | AI_ADDRCONFIG, AF_UNSPEC, SOCK_DGRAM, UDP, netid 100 */
    reply = query("getaddrinfo host.example 53 1026 0 2 17 100");
    CHECK(reply_matches(reply, expected_list(3, "canon.example")));
    g_byte_array_unref(reply);

    CHECK(fake_resolver_calls() == 1);
    fake_resolver_last(&call);
    CHECK(call.have_host && !strcmp(call.host, "host.example"));
    CHECK(call.have_serv && !strcmp(call.serv, "53"));
    CHECK(call.hints.ai_flags == (AI_CANONNAME | AI_ADDRCONFIG));
    CHECK(call.hints.ai_family == AF_UNSPEC);
    CHECK(call.hints.ai_socktype == SOCK_DGRAM);
    CHECK(call.hints.ai_protocol == IPPROTO_UDP);
    CHECK(call.hints.ai_addr == NULL && call.hints.ai_canonname == NULL &&
        call.hints.ai_next == NULL && call.hints.ai_addrlen == 0);
    proxy_down();
}

static
void
test_query_no_canonname(void)
{
    GByteArray* reply;

    REQUIRE(proxy_up());
    fake_resolver_set(FAKE_RESOLVE_LIST, 2, NULL);
    reply = query("getaddrinfo host.example 53 0 0 0 0 0");
    CHECK(reply_matches(reply, expected_list(2, NULL)));
    g_byte_array_unref(reply);
    proxy_down();
}

static
void
test_query_many(void)
{
    char* canon = g_strnfill(250, 'c');
    GByteArray* reply;

    REQUIRE(proxy_up());
    fake_resolver_set(FAKE_RESOLVE_LIST, 200, canon);
    reply = query("getaddrinfo host.example ^ -1 -1 -1 -1 0");
    CHECK(reply_matches(reply, expected_list(200, canon)));
    g_byte_array_unref(reply);
    g_free(canon);
    proxy_down();
}

static
void
test_query_no_hints(void)
{
    FakeResolveCall call;
    GByteArray* reply;

    REQUIRE(proxy_up());
    fake_resolver_set(FAKE_RESOLVE_LIST, 1, NULL);
    /* What bionic sends for getaddrinfo(NULL, "http", NULL, ...) */
    reply = query("getaddrinfo ^ http -1 -1 -1 -1 0");
    CHECK(reply_matches(reply, expected_list(1, NULL)));
    g_byte_array_unref(reply);
    fake_resolver_last(&call);
    CHECK(!call.have_host);
    CHECK(call.have_serv && !strcmp(call.serv, "http"));
    CHECK(call.hints.ai_flags == 0 && call.hints.ai_family == 0 &&
        call.hints.ai_socktype == 0 && call.hints.ai_protocol == 0);

    reply = query("getaddrinfo host.example ^ 4 10 1 6 0");
    CHECK(reply_matches(reply, expected_list(1, NULL)));
    g_byte_array_unref(reply);
    fake_resolver_last(&call);
    CHECK(call.have_host && !strcmp(call.host, "host.example"));
    CHECK(!call.have_serv);
    CHECK(call.hints.ai_flags == AI_NUMERICHOST);
    CHECK(call.hints.ai_family == AF_INET6);
    CHECK(call.hints.ai_socktype == SOCK_STREAM);
    CHECK(call.hints.ai_protocol == IPPROTO_TCP);
    CHECK(fake_resolver_calls() == 2);
    proxy_down();
}

static
void
test_query_without_netid(void)
{
    GByteArray* reply;

    REQUIRE(proxy_up());
    fake_resolver_set(FAKE_RESOLVE_LIST, 1, NULL);
    reply = query("getaddrinfo host.example 53 0 0 0 0");
    CHECK(reply_matches(reply, expected_list(1, NULL)));
    g_byte_array_unref(reply);
    proxy_down();
}

static
void
test_query_failed(void)
{
    GByteArray* reply;

    REQUIRE(proxy_up());
    fake_resolver_set(FAKE_RESOLVE_FAIL, 0, NULL);
    reply = query("getaddrinfo nowhere.invalid 53 0 0 0 0 0");
    CHECK(reply_is(reply, FAILED, FAILED_LEN));
    g_byte_array_unref(reply);
    CHECK(fake_resolver_calls() == 1);
    proxy_down();
}

static
void
test_query_malformed(void)
{
    static const char* const bad[] = {
        "getaddrinfo",
        "getaddrinfo host.example",
        "getaddrinfo host.example 53 0 0 0",
        "getaddrinfo host.example 53 x 0 0 0 0",
        "getaddrinfo host.example 53 0 2x 0 0 0",
        "getaddrinfo host.example 53 0 0 9999999999 0 0",
        "getaddrinfo host.example 53 0 0 0 -9999999999 0",
        "getaddrinfo host.example 53  0 0 0 0"
    };
    guint i;

    REQUIRE(proxy_up());
    fake_resolver_set(FAKE_RESOLVE_LIST, 1, NULL);
    for (i = 0; i < G_N_ELEMENTS(bad); i++) {
        GByteArray* reply = query(bad[i]);

        if (!reply_is(reply, FAILED, FAILED_LEN)) {
            fprintf(stderr, "  for \"%s\"\n", bad[i]);
            test_failed = 1;
        }
        g_byte_array_unref(reply);
    }
    CHECK(fake_resolver_calls() == 0);
    proxy_down();
}

static
void
test_unknown_command(void)
{
    static const char* const ignored[] = {
        "gethostbyname host.example 0 2",
        "getaddrinfox host.example 53 0 0 0 0 0",
        "GETADDRINFO host.example 53 0 0 0 0 0",
        " getaddrinfo host.example 53 0 0 0 0 0",
        "resnsend 0 0 AAAA"
    };
    guint i;

    REQUIRE(proxy_up());
    fake_resolver_set(FAKE_RESOLVE_LIST, 1, NULL);
    for (i = 0; i < G_N_ELEMENTS(ignored); i++) {
        GByteArray* reply = query(ignored[i]);

        /* Closed without a reply, which bionic takes as a failure */
        if (reply->len != 0) {
            fprintf(stderr, "%s: %u bytes for \"%s\"\n", current_test,
                reply->len, ignored[i]);
            test_failed = 1;
        }
        g_byte_array_unref(reply);
    }
    CHECK(fake_resolver_calls() == 0);
    proxy_down();
}

static
void
test_empty_command(void)
{
    GByteArray* reply;

    REQUIRE(proxy_up());
    fake_resolver_set(FAKE_RESOLVE_LIST, 1, NULL);
    reply = query("");
    CHECK(reply->len == 0);
    g_byte_array_unref(reply);
    CHECK(fake_resolver_calls() == 0);
    proxy_down();
}

static
void
test_unterminated_command(void)
{
    static const char command[] = "getaddrinfo host.example 53 0 0 0 0 0";
    GByteArray* reply;

    REQUIRE(proxy_up());
    fake_resolver_set(FAKE_RESOLVE_LIST, 1, NULL);
    /* No NUL, then the client stops sending */
    reply = query_full(command, strlen(command), TRUE);
    CHECK(reply->len == 0);
    g_byte_array_unref(reply);
    CHECK(fake_resolver_calls() == 0);
    proxy_down();
}

/* "getaddrinfo <host> 53 0 0 0 0" exactly len bytes long, without the NUL */
static
char*
command_of_length(
    gsize len)
{
    static const char head[] = "getaddrinfo ";
    static const char tail[] = " 53 0 0 0 0";
    gsize host_len = len - strlen(head) - strlen(tail);
    char* host = g_strnfill(host_len, 'h');
    char* command = g_strconcat(head, host, tail, NULL);

    g_free(host);
    g_assert(strlen(command) == len);
    return command;
}

static
void
test_command_limit(void)
{
    /* read_command() keeps the last byte of its buffer unused, so the
     * command and its NUL get DNS_COMMAND_MAX - 1 bytes */
    char* longest = command_of_length(DNS_COMMAND_MAX - 2);
    char* too_long = command_of_length(DNS_COMMAND_MAX - 1);
    char* far_too_long = command_of_length((gsize) 4 * DNS_COMMAND_MAX);
    FakeResolveCall call;
    GByteArray* reply;

    REQUIRE(proxy_up());
    fake_resolver_set(FAKE_RESOLVE_LIST, 1, NULL);

    /* The longest command that fits, with its NUL, is served... */
    reply = query(longest);
    CHECK(reply_matches(reply, expected_list(1, NULL)));
    g_byte_array_unref(reply);
    CHECK(fake_resolver_calls() == 1);
    fake_resolver_last(&call);
    CHECK(strlen(call.host) == DNS_COMMAND_MAX - 2 - strlen("getaddrinfo ") -
        strlen(" 53 0 0 0 0"));

    /* ...one byte more is dropped without a reply */
    reply = query(too_long);
    CHECK(reply->len == 0);
    g_byte_array_unref(reply);
    reply = query(far_too_long);
    CHECK(reply->len == 0);
    g_byte_array_unref(reply);
    CHECK(fake_resolver_calls() == 1);

    g_free(longest);
    g_free(too_long);
    g_free(far_too_long);
    proxy_down();
}

/* The command can arrive in pieces, and nothing after its NUL is read */
static
void
test_command_in_pieces(void)
{
    static const char command[] =
        "getaddrinfo host.example 53 0 0 0 0 0\0garbage after the NUL";
    GByteArray* reply;

    REQUIRE(proxy_up());
    fake_resolver_set(FAKE_RESOLVE_LIST, 1, NULL);
    reply = query_full(command, sizeof(command), TRUE);
    CHECK(reply_matches(reply, expected_list(1, NULL)));
    g_byte_array_unref(reply);
    CHECK(fake_resolver_calls() == 1);
    proxy_down();
}

/* A client gone before its reply must not take the daemon with it */
static
void
test_client_gone(void)
{
    static const char command[] = "getaddrinfo host.example 53 0 0 0 0 0";
    TestClient c;
    pthread_t thread;

    REQUIRE(proxy_up());
    fake_resolver_set(FAKE_RESOLVE_LIST, 20000, "canon.example");
    memset(&c, 0, sizeof(c));
    c.close_early = TRUE;
    client_start(&c, &thread, command, sizeof(command));
    client_finish(&c, thread);
    g_byte_array_unref(c.reply);
    CHECK(wait_workers(SECONDS(10)));
    CHECK(fake_resolver_live() == 0);

    /* Still serving */
    fake_resolver_set(FAKE_RESOLVE_LIST, 1, NULL);
    c.reply = query(command);
    CHECK(reply_matches(c.reply, expected_list(1, NULL)));
    g_byte_array_unref(c.reply);
    proxy_down();
}

static
gboolean
wait_clients(
    int count)
{
    gint64 deadline = g_get_monotonic_time() + SECONDS(10);

    while (g_atomic_int_get(&dns_client_count) != count) {
        if (g_get_monotonic_time() > deadline)
            return FALSE;
        while (g_main_context_iteration(NULL, FALSE));
        g_usleep(500);
    }
    return TRUE;
}

static
void
test_client_limit(void)
{
    static const char command[] = "getaddrinfo host.example 53 0 0 0 0 0";
    int idle[DNS_CLIENT_MAX];
    struct timeval timeout = { 3, 0 };
    GByteArray* reply;
    char byte;
    int extra;
    int i;

    REQUIRE(proxy_up());
    fake_resolver_set(FAKE_RESOLVE_LIST, 1, NULL);
    for (i = 0; i < DNS_CLIENT_MAX; i++) {
        idle[i] = client_connect();
        REQUIRE(idle[i] >= 0);
    }
    REQUIRE(wait_clients(DNS_CLIENT_MAX));

    /* One more is closed straight away */
    extra = client_connect();
    REQUIRE(extra >= 0);
    setsockopt(extra, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    for (i = 0; i < 100; i++) {
        while (g_main_context_iteration(NULL, FALSE));
        g_usleep(1000);
    }
    CHECK(recv(extra, &byte, 1, 0) == 0);
    close(extra);
    CHECK(g_atomic_int_get(&dns_client_count) == DNS_CLIENT_MAX);

    /* The ones waiting are still served */
    CHECK(send(idle[0], command, sizeof(command), MSG_NOSIGNAL) ==
        (ssize_t) sizeof(command));
    reply = g_byte_array_new();
    CHECK(client_read_all(idle[0], reply));
    CHECK(reply_matches(reply, expected_list(1, NULL)));
    g_byte_array_unref(reply);

    for (i = 0; i < DNS_CLIENT_MAX; i++)
        close(idle[i]);
    CHECK(wait_workers(SECONDS(10)));

    /* And there is room again */
    reply = query(command);
    CHECK(reply_matches(reply, expected_list(1, NULL)));
    g_byte_array_unref(reply);
    proxy_down();
}

/* A client that connects and says nothing is dropped after five seconds */
static
void
test_idle_client(void)
{
    gint64 start;
    int fd;

    REQUIRE(proxy_up());
    fd = client_connect();
    REQUIRE(fd >= 0);
    REQUIRE(wait_clients(1));
    start = g_get_monotonic_time();
    CHECK(wait_workers(SECONDS(9)));
    CHECK(g_get_monotonic_time() - start >= SECONDS(4));
    close(fd);
    proxy_down();
}

/* glibc's own resolver, on numeric addresses so no network is needed */
static
void
test_real_resolver(void)
{
    struct sockaddr_in sin;
    struct sockaddr_in6 sin6;
    GByteArray* reply;
    GByteArray* want;

    REQUIRE(proxy_up());
    fake_resolver_set(FAKE_RESOLVE_REAL, 0, NULL);

    /* AI_NUMERICHOST, AF_INET, SOCK_DGRAM, UDP */
    reply = query("getaddrinfo 127.0.0.1 53 4 2 2 17 0");
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(53);
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    want = g_byte_array_new();
    g_byte_array_append(want, (const guint8*) "222 ", 4);
    put_u32(want, 1);
    put_u32(want, 0x0004);
    put_u32(want, AF_INET);
    put_u32(want, SOCK_DGRAM);
    put_u32(want, IPPROTO_UDP);
    put_u32(want, sizeof(sin));
    g_byte_array_append(want, (const guint8*) &sin, sizeof(sin));
    put_u32(want, 0);
    put_u32(want, 0);
    CHECK(reply_matches(reply, want));
    g_byte_array_unref(reply);

    /* AI_NUMERICHOST | AI_NUMERICSERV, AF_INET6, SOCK_STREAM, TCP */
    reply = query("getaddrinfo ::1 853 12 10 1 6 0");
    memset(&sin6, 0, sizeof(sin6));
    sin6.sin6_family = AF_INET6;
    sin6.sin6_port = htons(853);
    sin6.sin6_addr = in6addr_loopback;
    want = g_byte_array_new();
    g_byte_array_append(want, (const guint8*) "222 ", 4);
    put_u32(want, 1);
    put_u32(want, 0x0004 | 0x0008);
    put_u32(want, AF_INET6);
    put_u32(want, SOCK_STREAM);
    put_u32(want, IPPROTO_TCP);
    put_u32(want, sizeof(sin6));
    g_byte_array_append(want, (const guint8*) &sin6, sizeof(sin6));
    put_u32(want, 0);
    put_u32(want, 0);
    CHECK(reply_matches(reply, want));
    g_byte_array_unref(reply);

    /* A name with AI_NUMERICHOST fails without asking any server */
    reply = query("getaddrinfo host.invalid 53 4 0 0 0 0");
    CHECK(reply_is(reply, FAILED, FAILED_LEN));
    g_byte_array_unref(reply);
    proxy_down();
}

/*==========================================================================*
 * The listening socket
 *==========================================================================*/

static
void
test_socket_mode(void)
{
    struct stat st;

    mode_t mask = umask(022);

    /* A leftover from an earlier run is replaced */
    test_socket_path = default_socket;
    REQUIRE(g_file_set_contents(default_socket, "stale", -1, NULL));
    REQUIRE(proxy_up());
    /* The process's mask is as it was */
    CHECK(umask(mask) == 022);
    REQUIRE(stat(default_socket, &st) == 0);
    CHECK(S_ISSOCK(st.st_mode));
    CHECK((st.st_mode & 07777) == 0660);
    REQUIRE(dns_listen_fd >= 0);
    CHECK(fcntl(dns_listen_fd, F_GETFD) & FD_CLOEXEC);
    CHECK(fcntl(dns_listen_fd, F_GETFL) & O_NONBLOCK);
    proxy_down();
    CHECK(dns_listen_fd == -1);
}

static
void
test_restart(void)
{
    GByteArray* reply;

    REQUIRE(proxy_up());
    proxy_down();
    /* Stopping twice is harmless */
    dns_proxy_stop();
    REQUIRE(proxy_up());
    fake_resolver_set(FAKE_RESOLVE_LIST, 1, NULL);
    reply = query("getaddrinfo host.example 53 0 0 0 0 0");
    CHECK(reply_matches(reply, expected_list(1, NULL)));
    g_byte_array_unref(reply);
    proxy_down();
    CHECK(fake_log_errors() == 0);
}

static
void
test_bad_path(void)
{
    char* missing = g_build_filename(work_dir, "no-such-dir", "dnsproxyd",
        NULL);
    /* sun_path is 108 bytes: a path of 108 leaves no room for the NUL */
    char* name = g_strnfill(SUN_PATH_SIZE -
        strlen(work_dir) - 1, 'p');
    char* too_long = g_build_filename(work_dir, name, NULL);
    char* truncated = g_strndup(too_long, strlen(too_long) - 1);

    g_assert(strlen(too_long) == SUN_PATH_SIZE);
    test_socket_path = missing;
    CHECK(!dns_proxy_start());
    CHECK(dns_listen_fd == -1);
    CHECK(fake_log_errors() == 1);

    test_socket_path = too_long;
    CHECK(!dns_proxy_start());
    CHECK(dns_listen_fd == -1);
    CHECK(fake_log_errors() == 2);
    /* Not bound under a shortened name either */
    CHECK(!g_file_test(truncated, G_FILE_TEST_EXISTS));
    CHECK(!g_file_test(too_long, G_FILE_TEST_EXISTS));
    dns_proxy_stop();

    test_socket_path = default_socket;
    g_free(missing);
    g_free(name);
    g_free(too_long);
    g_free(truncated);
}

/*==========================================================================*
 * dummy_netd.c
 *==========================================================================*/

typedef struct netd_probe {
    int step;
    gboolean finished;
    TestClient client;
    pthread_t thread;
    gboolean socket_seen;
    int ready_seen;
} NetdProbe;

static
gboolean
netd_probe_stop(
    NetdProbe* p)
{
    p->finished = TRUE;
    kill(getpid(), SIGTERM);
    return G_SOURCE_REMOVE;
}

/* Runs inside netd_run()'s loop: query the proxy, then stop the daemon */
static
gboolean
netd_probe_tick(
    gpointer data)
{
    static const char command[] = "getaddrinfo host.example 53 0 0 0 0 0";
    NetdProbe* p = data;

    switch (p->step) {
    case 0:
        p->socket_seen = g_file_test(test_socket_path, G_FILE_TEST_EXISTS);
        p->ready_seen = fake_sd_ready();
        if (!p->socket_seen)
            return netd_probe_stop(p);
        fake_resolver_set(FAKE_RESOLVE_LIST, 1, NULL);
        client_start(&p->client, &p->thread, command, sizeof(command));
        p->step++;
        return G_SOURCE_CONTINUE;
    case 1:
        if (!g_atomic_int_get(&p->client.done))
            return G_SOURCE_CONTINUE;
        pthread_join(p->thread, NULL);
        p->step++;
        /* fall through */
    default:
        if (g_atomic_int_get(&dns_client_count) > 0)
            return G_SOURCE_CONTINUE;
        return netd_probe_stop(p);
    }
}

static
int
netd_run_probed(
    const char* dev,
    NetdProbe* p)
{
    guint id;
    int ret;

    memset(p, 0, sizeof(*p));
    id = g_timeout_add(5, netd_probe_tick, p);
    ret = netd_run(dev);
    /* netd_run() can return before its loop ever ran the probe */
    if (!p->finished)
        g_source_remove(id);
    return ret;
}

static
void
netd_reset(void)
{
    fake_gbinder_reset();
    fake_log_reset();
    test_socket_path = default_socket;
}

static
void
test_netd_hidl(void)
{
    NetdProbe p;

    netd_reset();
    CHECK(netd_run_probed(HWBINDER_DEVICE, &p) == RET_OK);
    CHECK(p.socket_seen);
    CHECK(p.ready_seen == 1);
    CHECK(p.client.connected && !p.client.timed_out);
    if (p.client.reply) {
        CHECK(reply_matches(p.client.reply, expected_list(1, NULL)));
        g_byte_array_unref(p.client.reply);
    }
    CHECK(!g_strcmp0(fake_gbinder_device(), "/dev/hwbinder"));
    CHECK(!g_strcmp0(fake_gbinder_iface(),
        "android.system.net.netd@1.1::INetd"));
    CHECK(!g_strcmp0(fake_gbinder_slot(), "default"));
    CHECK(fake_gbinder_stability() == -1);
    CHECK(fake_gbinder_handler() == netd_handler);
    CHECK(fake_gbinder_live() == 0);
    CHECK(fake_log_errors() == 0);
    CHECK(!g_file_test(test_socket_path, G_FILE_TEST_EXISTS));
    CHECK(fake_resolver_live() == 0);
}

static
void
test_netd_aidl(void)
{
    NetdProbe p;

    netd_reset();
    CHECK(netd_run_probed("/dev/binder", &p) == RET_OK);
    CHECK(p.socket_seen);
    CHECK(p.ready_seen == 1);
    if (p.client.reply) {
        CHECK(reply_matches(p.client.reply, expected_list(1, NULL)));
        g_byte_array_unref(p.client.reply);
    }
    CHECK(!g_strcmp0(fake_gbinder_device(), "/dev/binder"));
    CHECK(!g_strcmp0(fake_gbinder_iface(), "android.system.net.netd.INetd"));
    CHECK(!g_strcmp0(fake_gbinder_slot(),
        "android.system.net.netd.INetd/default"));
    CHECK(fake_gbinder_stability() == GBINDER_STABILITY_VINTF);
    CHECK(fake_gbinder_live() == 0);
    CHECK(!g_file_test(test_socket_path, G_FILE_TEST_EXISTS));
}

static
void
test_netd_no_servicemanager(void)
{
    NetdProbe p;

    netd_reset();
    fake_gbinder_fail_servicemanager(TRUE);
    CHECK(netd_run_probed(HWBINDER_DEVICE, &p) == RET_ERR);
    CHECK(fake_sd_ready() == 0);
    CHECK(fake_gbinder_live() == 0);
    CHECK(!g_file_test(test_socket_path, G_FILE_TEST_EXISTS));
}

/* Without the proxy the binder service still comes up */
static
void
test_netd_proxy_fails(void)
{
    char* missing = g_build_filename(work_dir, "no-such-dir", "dnsproxyd",
        NULL);
    NetdProbe p;

    netd_reset();
    test_socket_path = missing;
    CHECK(netd_run_probed(HWBINDER_DEVICE, &p) == RET_OK);
    CHECK(p.finished);
    CHECK(!p.socket_seen);
    CHECK(p.ready_seen == 1);
    CHECK(fake_log_errors() >= 1);
    CHECK(!g_strcmp0(fake_gbinder_slot(), "default"));
    CHECK(fake_gbinder_live() == 0);
    test_socket_path = default_socket;
    g_free(missing);
}

static
void
test_netd_handler(void)
{
    /* Only ever passed on to the stand-in, which does not look inside */
    struct { int unused; } request = { 0 }; /* cppcheck-suppress unusedStructMember */
    int status = -77;

    /* Every transaction is accepted and left unanswered */
    CHECK(netd_handler(NULL, (GBinderRemoteRequest*) &request, 1, 0,
        &status, NULL) == NULL);
    CHECK(netd_handler(NULL, (GBinderRemoteRequest*) &request, 42,
        GBINDER_TX_FLAG_ONEWAY, &status, NULL) == NULL);
    CHECK(status == -77);
}

static
int
run_main(
    const char* const* args)
{
    char** owned = g_strdupv((char**) args);
    guint argc = g_strv_length(owned);
    /* g_option_context_parse() moves the pointers about; keep the strings */
    char** argv = (char**) g_memdup2((gconstpointer) owned,
        sizeof(char*) * (argc + 1));
    int ret;

    netd_reset();
    gutil_log_default.level = GLOG_LEVEL_INFO;
    /* Return from netd_run() at once: no service manager */
    fake_gbinder_fail_servicemanager(TRUE);
    ret = dummy_netd_main((int) argc, argv);
    g_free((gpointer) argv);
    g_strfreev(owned);
    return ret;
}

static
void
test_main_options(void)
{
    static const char* const plain[] = { "dummy_netd", NULL };
    static const char* const aidl[] = { "dummy_netd", "-d", "/dev/binder",
        NULL };
    static const char* const aidl_long[] = { "dummy_netd",
        "--device=/dev/binder", NULL };
    static const char* const empty_dev[] = { "dummy_netd", "-d", "", NULL };
    static const char* const verbose[] = { "dummy_netd", "-v", NULL };
    static const char* const very_verbose[] = { "dummy_netd", "-v", "-v",
        NULL };
    static const char* const extra[] = { "dummy_netd", "extra", NULL };
    static const char* const unknown[] = { "dummy_netd", "--bogus", NULL };

    CHECK(run_main(plain) == RET_ERR);
    CHECK(!g_strcmp0(fake_gbinder_device(), "/dev/hwbinder"));
    CHECK(gutil_log_default.level == GLOG_LEVEL_INFO);
    CHECK(!gutil_log_timestamp);

    CHECK(run_main(aidl) == RET_ERR);
    CHECK(!g_strcmp0(fake_gbinder_device(), "/dev/binder"));
    CHECK(run_main(aidl_long) == RET_ERR);
    CHECK(!g_strcmp0(fake_gbinder_device(), "/dev/binder"));
    CHECK(run_main(empty_dev) == RET_ERR);
    CHECK(!g_strcmp0(fake_gbinder_device(), "/dev/hwbinder"));

    CHECK(run_main(verbose) == RET_ERR);
    CHECK(gutil_log_default.level == GLOG_LEVEL_DEBUG);
    CHECK(run_main(very_verbose) == RET_ERR);
    CHECK(gutil_log_default.level == GLOG_LEVEL_VERBOSE);
    gutil_log_default.level = GLOG_LEVEL_INFO;

    /* Nothing is started on a bad command line */
    CHECK(run_main(extra) == RET_CMDLINE);
    CHECK(fake_gbinder_device() == NULL);
    CHECK(run_main(unknown) == RET_CMDLINE);
    CHECK(fake_gbinder_device() == NULL);
    CHECK(fake_log_errors() == 1);
}

/*==========================================================================*
 * Runner
 *==========================================================================*/

static const struct test_case {
    const char* name;
    void (*fn)(void);
} tests[] = {
    { "flags_from_bionic", test_flags_from_bionic },
    { "flags_to_bionic", test_flags_to_bionic },
    { "optional_name", test_optional_name },
    { "hint_field", test_hint_field },
    { "query_list", test_query_list },
    { "query_no_canonname", test_query_no_canonname },
    { "query_many", test_query_many },
    { "query_no_hints", test_query_no_hints },
    { "query_without_netid", test_query_without_netid },
    { "query_failed", test_query_failed },
    { "query_malformed", test_query_malformed },
    { "unknown_command", test_unknown_command },
    { "empty_command", test_empty_command },
    { "unterminated_command", test_unterminated_command },
    { "command_limit", test_command_limit },
    { "command_in_pieces", test_command_in_pieces },
    { "client_gone", test_client_gone },
    { "client_limit", test_client_limit },
    { "idle_client", test_idle_client },
    { "real_resolver", test_real_resolver },
    { "socket_mode", test_socket_mode },
    { "restart", test_restart },
    { "bad_path", test_bad_path },
    { "netd_hidl", test_netd_hidl },
    { "netd_aidl", test_netd_aidl },
    { "netd_no_servicemanager", test_netd_no_servicemanager },
    { "netd_proxy_fails", test_netd_proxy_fails },
    { "netd_handler", test_netd_handler },
    { "main_options", test_main_options }
};

static
int
open_fds(void)
{
    GDir* dir = g_dir_open("/proc/self/fd", 0, NULL);
    int n = 0;

    if (!dir)
        return -1;
    while (g_dir_read_name(dir))
        n++;
    g_dir_close(dir);
    return n;
}

static
gboolean
selected(
    const char* name,
    int argc,
    char** argv)
{
    int i;

    if (argc < 3)
        return TRUE;
    for (i = 2; i < argc; i++) {
        if (!strcmp(argv[i], name))
            return TRUE;
    }
    return FALSE;
}

int
main(
    int argc,
    char** argv)
{
    int failed = 0;
    int ran = 0;
    guint i;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 2) {
        fprintf(stderr, "usage: %s <workdir> [test...]\n", argv[0]);
        return 2;
    }
    g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL | G_LOG_LEVEL_WARNING);
    /* SIGPIPE stays fatal, as in the daemon: a send() to a client that has
     * gone without MSG_NOSIGNAL kills the test */
    signal(SIGPIPE, SIG_DFL);
    work_dir = g_canonicalize_filename(argv[1], NULL);
    default_socket = g_build_filename(work_dir, "dnsproxyd", NULL);
    test_socket_path = default_socket;
    g_unlink(default_socket);
    /* glib keeps the wakeup descriptors of the main context and of its
     * signal handling for good once made; make them before counting */
    g_source_remove(g_unix_signal_add(SIGUSR1, netd_signal, NULL));
    while (g_main_context_iteration(NULL, FALSE));

    for (i = 0; i < G_N_ELEMENTS(tests); i++) {
        int fds_before;
        int fds_after;

        if (!selected(tests[i].name, argc, argv))
            continue;
        current_test = tests[i].name;
        test_failed = 0;
        fake_log_reset();
        fds_before = open_fds();
        tests[i].fn();
        CHECK(wait_workers(SECONDS(10)));
        fds_after = open_fds();
        if (fds_after != fds_before) {
            fprintf(stderr, "%s: %d file descriptors before, %d after\n",
                current_test, fds_before, fds_after);
            test_failed = 1;
        }
        CHECK(fake_resolver_live() == 0);
        printf("%s %s\n", test_failed ? "FAIL" : "ok  ", current_test);
        failed += test_failed;
        ran++;
    }

    fake_resolver_set(FAKE_RESOLVE_FAIL, 0, NULL);
    fake_gbinder_reset();
    g_free(default_socket);
    g_free(work_dir);
    printf("%d of %d failed\n", failed, ran);
    return (failed || !ran) ? 1 : 0;
}
