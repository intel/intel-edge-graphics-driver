/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#ifndef IEGD_TEST_ERR_H
#define IEGD_TEST_ERR_H

#include <stddef.h>
#include <string.h>

/*
 * Thread-safe errno string helper for non-IGT test apps.
 * Normalizes GNU/POSIX strerror_r variants to a const char * return.
 */
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define IEGD_TEST_TLS _Thread_local
#else
#define IEGD_TEST_TLS __thread
#endif

#if defined(__GLIBC__) && defined(_GNU_SOURCE)
static inline const char *iegd_test_strerror_buf(int errnum, char *buf, size_t n) { return strerror_r(errnum, buf, n); }
#else
static inline const char *iegd_test_strerror_buf(int errnum, char *buf, size_t n)
{
	(void)strerror_r(errnum, buf, n);
	return buf;
}
#endif

static inline const char *iegd_test_strerror(int errnum)
{
	static IEGD_TEST_TLS char buf[64];

	buf[0] = '\0';
	return iegd_test_strerror_buf(errnum, buf, sizeof(buf));
}

static inline int iegd_test_copy_cstr_bounded(char *dst, size_t cap, const char *src)
{
	size_t i = 0;

	if (cap == 0) {
		return -1;
	}
	if (!src) {
		dst[0] = '\0';
		return 0;
	}
	while (i + 1 < cap && src[i] != '\0') {
		dst[i] = src[i];
		i++;
	}
	dst[i] = '\0';
	return src[i] == '\0' ? 0 : -1;
}

static inline int iegd_test_join_path_bounded(char *dst, size_t cap, const char *dir, const char *leaf)
{
	size_t i = 0;
	size_t j = 0;

	if (cap == 0 || !leaf) {
		return -1;
	}
	if (!dir) {
		dir = "";
	}

	while (i + 1 < cap && dir[i] != '\0') {
		dst[i] = dir[i];
		i++;
	}
	if (dir[i] != '\0') {
		dst[cap - 1] = '\0';
		return -1;
	}

	if (i > 0 && dst[i - 1] != '/') {
		if (i + 1 >= cap) {
			dst[cap - 1] = '\0';
			return -1;
		}
		dst[i++] = '/';
	}

	while (i + 1 < cap && leaf[j] != '\0') {
		dst[i++] = leaf[j++];
	}
	dst[i] = '\0';

	return leaf[j] == '\0' ? 0 : -1;
}

#define IEGD_TEST_STRERR(e) iegd_test_strerror((e))

#endif /* IEGD_TEST_ERR_H */