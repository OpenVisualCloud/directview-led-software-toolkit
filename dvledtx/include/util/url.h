/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright 2026 Intel Corporation
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#define URL_RTSP_SCHEME     "rtsp://"
#define URL_RTSP_SCHEME_LEN 7

/* True when url starts with rtsp:// (case-insensitive). */
static inline bool url_is_rtsp(const char* url) {
  return url != NULL && strncasecmp(url, URL_RTSP_SCHEME, URL_RTSP_SCHEME_LEN) == 0;
}

/* Find the "user[:password]@" part of scheme://authority/... .
 * Returns its length including the '@' and sets *start, or returns 0 when the
 * URL carries no credentials. */
static inline size_t url_userinfo(const char* url, const char** start) {
  const char* auth = strstr(url, "://");
  if (auth == NULL) return 0;
  auth += 3;

  size_t auth_len = strcspn(auth, "/?#");
  const char* at = NULL;
  for (size_t i = 0; i < auth_len; i++)
    if (auth[i] == '@') at = auth + i;   /* last '@': passwords may contain one */
  if (at == NULL) return 0;

  *start = auth;
  return (size_t)(at - auth) + 1;
}

/* Copy url into out with any credentials replaced by "***" so it is safe to log. */
static inline void url_redact(const char* url, char* out, size_t out_size) {
  if (out_size == 0) return;
  if (url == NULL) { out[0] = '\0'; return; }

  const char* userinfo = NULL;
  size_t len = url_userinfo(url, &userinfo);
  if (len == 0)
    snprintf(out, out_size, "%s", url);
  else
    snprintf(out, out_size, "%.*s***@%s", (int)(userinfo - url), url, userinfo + len);
}
