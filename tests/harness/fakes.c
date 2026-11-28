/*
 * Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Stand-ins for libgbinder, gutil_log, sd_notify() and the resolver.
 * The resolver uses a pthread mutex: TSan can't see GMutex's futexes.
 */

#include "fakes.h"

#include <gutil_log.h>
#include <systemd/sd-daemon.h>

#include <arpa/inet.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/*==========================================================================*
 * libgbinder
 *==========================================================================*/

/* Only ever handled through pointers; the member gives them a size */
struct gbinder_servicemanager { int unused; }; /* cppcheck-suppress unusedStructMember */
struct gbinder_servicename { int unused; }; /* cppcheck-suppress unusedStructMember */
struct gbinder_local_object { int unused; }; /* cppcheck-suppress unusedStructMember */

static gboolean sm_fail;
static char* sm_device;
static char* obj_iface;
static char* name_slot;
static int obj_stability = -1;
static GBinderLocalTransactFunc obj_handler;
static int live;

void
fake_gbinder_reset(void)
{
    g_free(sm_device);
    g_free(obj_iface);
    g_free(name_slot);
    sm_device = obj_iface = name_slot = NULL;
    sm_fail = FALSE;
    obj_stability = -1;
    obj_handler = NULL;
}

void fake_gbinder_fail_servicemanager(gboolean fail) { sm_fail = fail; }
const char* fake_gbinder_device(void) { return sm_device; }
const char* fake_gbinder_iface(void) { return obj_iface; }
const char* fake_gbinder_slot(void) { return name_slot; }
int fake_gbinder_stability(void) { return obj_stability; }
GBinderLocalTransactFunc fake_gbinder_handler(void) { return obj_handler; }
int fake_gbinder_live(void) { return live; }

GBinderServiceManager*
gbinder_servicemanager_new(
    const char* dev)
{
    g_free(sm_device);
    sm_device = g_strdup(dev);
    if (sm_fail)
        return NULL;
    live++;
    return g_new0(GBinderServiceManager, 1);
}

void
gbinder_servicemanager_unref(
    GBinderServiceManager* sm)
{
    if (sm) {
        live--;
        g_free(sm);
    }
}

GBinderLocalObject*
gbinder_servicemanager_new_local_object(
    GBinderServiceManager* sm,
    const char* iface,
    GBinderLocalTransactFunc handler,
    void* user_data)
{
    if (!sm)
        return NULL;
    g_free(obj_iface);
    obj_iface = g_strdup(iface);
    obj_handler = handler;
    live++;
    return g_new0(GBinderLocalObject, 1);
}

void
gbinder_local_object_set_stability(
    GBinderLocalObject* self,
    GBINDER_STABILITY_LEVEL stability)
{
    if (self)
        obj_stability = (int) stability;
}

void
gbinder_local_object_drop(
    GBinderLocalObject* obj)
{
    if (obj) {
        live--;
        g_free(obj);
    }
}

GBinderServiceName*
gbinder_servicename_new(
    GBinderServiceManager* sm,
    GBinderLocalObject* object,
    const char* name)
{
    if (!sm || !object || !name)
        return NULL;
    g_free(name_slot);
    name_slot = g_strdup(name);
    live++;
    return g_new0(GBinderServiceName, 1);
}

void
gbinder_servicename_unref(
    GBinderServiceName* name)
{
    if (name) {
        live--;
        g_free(name);
    }
}

const char*
gbinder_remote_request_interface(
    GBinderRemoteRequest* req)
{
    return req ? "android.system.net.netd@1.1::INetd" : NULL;
}

/*==========================================================================*
 * gutil_log and sd_notify
 *==========================================================================*/

GLogModule gutil_log_default = { "dummy_netd-test", GLOG_LEVEL_INFO };
gboolean gutil_log_timestamp = TRUE;

static int log_errors;
static int sd_ready;

void fake_log_reset(void) { log_errors = 0; sd_ready = 0; }
int fake_log_errors(void) { return log_errors; }
int fake_sd_ready(void) { return sd_ready; }

void
gutil_log(
    int level,
    const char* format,
    ...)
{
    va_list va;

    /* Only ever called on the main thread */
    if (level == GLOG_LEVEL_ERR)
        log_errors++;
    if (level > gutil_log_default.level)
        return;
    va_start(va, format);
    fprintf(stderr, "[%d] ", level);
    /* Flawfinder: ignore - G_GNUC_PRINTF checks every caller's format */
    vfprintf(stderr, format, va);
    fputc('\n', stderr);
    va_end(va);
}

int
sd_notify(
    int unset_environment,
    const char* state)
{
    if (g_strcmp0(state, "READY=1") == 0)
        sd_ready++;
    return 0;
}

/*==========================================================================*
 * The resolver
 *==========================================================================*/

static pthread_mutex_t resolver_lock = PTHREAD_MUTEX_INITIALIZER;
static FAKE_RESOLVE_MODE resolver_mode = FAKE_RESOLVE_FAIL;
static guint resolver_count;
static char* resolver_canonname;
static int resolver_calls;
static FakeResolveCall resolver_last;
/* Lists this file built, as opposed to ones glibc did */
static GHashTable* resolver_built;
static int resolver_live;

void
fake_resolver_set(
    FAKE_RESOLVE_MODE mode,
    guint count,
    const char* canonname)
{
    pthread_mutex_lock(&resolver_lock);
    resolver_mode = mode;
    resolver_count = count;
    g_free(resolver_canonname);
    resolver_canonname = g_strdup(canonname);
    resolver_calls = 0;
    memset(&resolver_last, 0, sizeof(resolver_last));
    pthread_mutex_unlock(&resolver_lock);
}

int
fake_resolver_calls(void)
{
    int calls;

    pthread_mutex_lock(&resolver_lock);
    calls = resolver_calls;
    pthread_mutex_unlock(&resolver_lock);
    return calls;
}

void
fake_resolver_last(
    FakeResolveCall* call)
{
    pthread_mutex_lock(&resolver_lock);
    *call = resolver_last;
    pthread_mutex_unlock(&resolver_lock);
}

int
fake_resolver_live(void)
{
    int n;

    pthread_mutex_lock(&resolver_lock);
    n = resolver_live;
    pthread_mutex_unlock(&resolver_lock);
    return n;
}

static
struct addrinfo*
build_record(
    guint i)
{
    struct addrinfo* ai = g_new0(struct addrinfo, 1);

    if (i % 2 == 0) {
        struct sockaddr_in* sin = g_new0(struct sockaddr_in, 1);

        sin->sin_family = AF_INET;
        sin->sin_port = htons(53);
        sin->sin_addr.s_addr = htonl(0xc0000200u + i + 1);  /* 192.0.2.n */
        ai->ai_family = AF_INET;
        ai->ai_addr = (struct sockaddr*) sin;
        ai->ai_addrlen = sizeof(*sin);
    } else {
        struct sockaddr_in6* sin6 = g_new0(struct sockaddr_in6, 1);

        sin6->sin6_family = AF_INET6;
        sin6->sin6_port = htons(53);
        sin6->sin6_addr.s6_addr[0] = 0x20;                   /* 2001:db8:: */
        sin6->sin6_addr.s6_addr[1] = 0x01;
        sin6->sin6_addr.s6_addr[2] = 0x0d;
        sin6->sin6_addr.s6_addr[3] = 0xb8;
        sin6->sin6_addr.s6_addr[15] = (guint8) (i + 1);
        ai->ai_family = AF_INET6;
        ai->ai_addr = (struct sockaddr*) sin6;
        ai->ai_addrlen = sizeof(*sin6);
    }
    ai->ai_flags = AI_CANONNAME | AI_V4MAPPED;
    ai->ai_socktype = SOCK_DGRAM;
    ai->ai_protocol = IPPROTO_UDP;
    return ai;
}

int
fake_getaddrinfo(
    const char* node,
    const char* service,
    const struct addrinfo* hints,
    struct addrinfo** res)
{
    struct addrinfo* head = NULL;
    struct addrinfo** tail = &head;
    int rc = 0;
    guint i;

    pthread_mutex_lock(&resolver_lock);
    resolver_calls++;
    memset(&resolver_last, 0, sizeof(resolver_last));
    resolver_last.have_host = node != NULL;
    resolver_last.have_serv = service != NULL;
    if (node)
        g_strlcpy(resolver_last.host, node, sizeof(resolver_last.host));
    if (service)
        g_strlcpy(resolver_last.serv, service, sizeof(resolver_last.serv));
    if (hints)
        resolver_last.hints = *hints;

    switch (resolver_mode) {
    case FAKE_RESOLVE_FAIL:
        rc = EAI_NONAME;
        break;
    case FAKE_RESOLVE_REAL:
        rc = getaddrinfo(node, service, hints, &head);
        if (rc == 0)
            resolver_live++;
        break;
    case FAKE_RESOLVE_LIST:
        if (!resolver_count) {
            rc = EAI_NONAME;
            break;
        }
        for (i = 0; i < resolver_count; i++) {
            *tail = build_record(i);
            tail = &(*tail)->ai_next;
        }
        if (head)
            head->ai_canonname = g_strdup(resolver_canonname);
        if (!resolver_built)
            resolver_built = g_hash_table_new(g_direct_hash, g_direct_equal);
        g_hash_table_add(resolver_built, head);
        resolver_live++;
        break;
    }
    pthread_mutex_unlock(&resolver_lock);
    *res = head;
    return rc;
}

void
fake_freeaddrinfo(
    struct addrinfo* res)
{
    if (!res)
        return;
    pthread_mutex_lock(&resolver_lock);
    resolver_live--;
    if (resolver_built && g_hash_table_remove(resolver_built, res)) {
        while (res) {
            struct addrinfo* next = res->ai_next;

            g_free(res->ai_canonname);
            g_free(res->ai_addr);
            g_free(res);
            res = next;
        }
    } else {
        freeaddrinfo(res);
    }
    if (resolver_built && !g_hash_table_size(resolver_built)) {
        g_hash_table_destroy(resolver_built);
        resolver_built = NULL;
    }
    pthread_mutex_unlock(&resolver_lock);
}
