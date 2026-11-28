/*
 * Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Stand-in for sd_notify(), recorded by harness/fakes.c.
 */
#ifndef DUMMY_NETD_TEST_SD_DAEMON_H
#define DUMMY_NETD_TEST_SD_DAEMON_H

int sd_notify(int unset_environment, const char* state);

#endif
