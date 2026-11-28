/*
 * Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Stand-in for gutil_log.h; GERR is counted for the tests.
 */
#ifndef DUMMY_NETD_TEST_GUTIL_LOG_H
#define DUMMY_NETD_TEST_GUTIL_LOG_H

#include <glib.h>

#define GLOG_LEVEL_NONE    (0)
#define GLOG_LEVEL_ERR     (1)
#define GLOG_LEVEL_WARN    (2)
#define GLOG_LEVEL_INFO    (3)
#define GLOG_LEVEL_DEBUG   (4)
#define GLOG_LEVEL_VERBOSE (5)

typedef struct glog_module {
    const char* name;
    int level;
} GLogModule;

extern GLogModule gutil_log_default;
extern gboolean gutil_log_timestamp;

void gutil_log(int level, const char* format, ...) G_GNUC_PRINTF(2, 3);

#define GERR(f, args...)   gutil_log(GLOG_LEVEL_ERR, f, ##args)
#define GWARN(f, args...)  gutil_log(GLOG_LEVEL_WARN, f, ##args)
#define GINFO(f, args...)  gutil_log(GLOG_LEVEL_INFO, f, ##args)
#define GDEBUG(f, args...) gutil_log(GLOG_LEVEL_DEBUG, f, ##args)

#endif
