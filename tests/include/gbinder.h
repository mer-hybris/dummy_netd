/*
 * Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Stand-in for the libgbinder API dummy_netd.c uses (see harness/fakes.c).
 */
#ifndef DUMMY_NETD_TEST_GBINDER_H
#define DUMMY_NETD_TEST_GBINDER_H

#include <glib.h>

typedef struct gbinder_servicemanager GBinderServiceManager;
typedef struct gbinder_servicename GBinderServiceName;
typedef struct gbinder_local_object GBinderLocalObject;
typedef struct gbinder_local_reply GBinderLocalReply;
typedef struct gbinder_remote_request GBinderRemoteRequest;

typedef enum gbinder_stability_level {
    GBINDER_STABILITY_UNDECLARED = 0,
    GBINDER_STABILITY_VENDOR = 0x03,
    GBINDER_STABILITY_SYSTEM = 0x0c,
    GBINDER_STABILITY_VINTF = 0x3f
} GBINDER_STABILITY_LEVEL;

typedef
GBinderLocalReply*
(*GBinderLocalTransactFunc)(
    GBinderLocalObject* obj,
    GBinderRemoteRequest* req,
    guint code,
    guint flags,
    int* status,
    void* user_data);

#define GBINDER_TX_FLAG_ONEWAY (0x01)

GBinderServiceManager* gbinder_servicemanager_new(const char* dev);
void gbinder_servicemanager_unref(GBinderServiceManager* sm);
GBinderLocalObject* gbinder_servicemanager_new_local_object(
    GBinderServiceManager* sm, const char* iface,
    GBinderLocalTransactFunc handler, void* user_data);
void gbinder_local_object_set_stability(GBinderLocalObject* self,
    GBINDER_STABILITY_LEVEL stability);
void gbinder_local_object_drop(GBinderLocalObject* obj);
GBinderServiceName* gbinder_servicename_new(GBinderServiceManager* sm,
    GBinderLocalObject* object, const char* name);
void gbinder_servicename_unref(GBinderServiceName* name);
const char* gbinder_remote_request_interface(GBinderRemoteRequest* req);

#endif
