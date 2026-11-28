/*
 * Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */
#ifndef DUMMY_NETD_TEST_FAKES_H
#define DUMMY_NETD_TEST_FAKES_H

#include <glib.h>
#include <netdb.h>
#include <gbinder.h>

/* libgbinder */
void fake_gbinder_reset(void);
void fake_gbinder_fail_servicemanager(gboolean fail);
const char* fake_gbinder_device(void);
const char* fake_gbinder_iface(void);
const char* fake_gbinder_slot(void);
/* The stability last set on a local object, -1 if none was */
int fake_gbinder_stability(void);
GBinderLocalTransactFunc fake_gbinder_handler(void);
/* Service managers, local objects and service names not released */
int fake_gbinder_live(void);

/* gutil_log and sd_notify */
void fake_log_reset(void);
int fake_log_errors(void);
int fake_sd_ready(void);

/* The resolver */
typedef enum fake_resolve_mode {
    FAKE_RESOLVE_FAIL,      /* EAI_NONAME */
    FAKE_RESOLVE_LIST,      /* a list built from the settings below */
    FAKE_RESOLVE_REAL       /* glibc's getaddrinfo() */
} FAKE_RESOLVE_MODE;

typedef struct fake_resolve_call {
    gboolean have_host;
    gboolean have_serv;
    char host[4096];
    char serv[64];
    struct addrinfo hints;
} FakeResolveCall;

/*
 * FAKE_RESOLVE_LIST: count records, alternating 192.0.2.<n+1> and
 * 2001:db8::<n+1>, port 53/UDP; the first carries canonname if set.
 */
void fake_resolver_set(FAKE_RESOLVE_MODE mode, guint count,
    const char* canonname);
int fake_resolver_calls(void);
void fake_resolver_last(FakeResolveCall* call);
/* Results handed out and not freed */
int fake_resolver_live(void);

int fake_getaddrinfo(const char* node, const char* service,
    const struct addrinfo* hints, struct addrinfo** res);
void fake_freeaddrinfo(struct addrinfo* res);

#endif
