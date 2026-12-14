#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t *rp_buf_t;

#ifdef __cplusplus
extern "C" {
#endif

// Allocates a length-prefixed byte buffer with a 16-byte aligned header and trailing NUL.
static inline rp_buf_t rp_buf_alloc(size_t len) {
  if (len > SIZE_MAX - 17) return NULL;
  uint8_t *raw = (uint8_t *)malloc(16 + len + 1);
  if (!raw) return NULL;
  *(size_t *)raw = len;
  raw[16 + len] = 0;
  return raw + 16;
}

static inline rp_buf_t rp_buf_fill(size_t len, uint8_t fill) {
  rp_buf_t p = rp_buf_alloc(len);
  if (p && len > 0) memset(p, fill, len);
  return p;
}

static inline rp_buf_t rp_buf_from(const void *data, size_t len) {
  rp_buf_t p = rp_buf_alloc(len);
  if (!p) return NULL;
  if (len > 0 && data) memcpy(p, data, len);
  return p;
}

static inline rp_buf_t rp_buf_empty(void) {
  return rp_buf_alloc(0);
}

static inline void rp_buf_set_len(rp_buf_t p, size_t len) {
  if (!p) return;
  *(size_t *)(p - 16) = len;
  p[len] = 0;
}

// Length of a C-string byte slice passed from Pion (stops at first NUL or `len`).
static inline size_t rp_cstr_len(const uint8_t *p, int64_t len) {
  if (!p || len <= 0) return 0;
  size_t n = (size_t)len;
  const uint8_t *z = (const uint8_t *)memchr(p, 0, n);
  return z ? (size_t)(z - p) : n;
}

int64_t rp_buf_len(const uint8_t *p);
void rp_buf_free(uint8_t *p);

#ifdef __cplusplus
}

#include <string>

static inline std::string rp_str(const uint8_t *p, int64_t len) {
  size_t n = rp_cstr_len(p, len);
  return n > 0 ? std::string((const char *)p, n) : std::string();
}

static inline rp_buf_t rp_buf_str(const std::string &s) {
  return rp_buf_from(s.data(), s.size());
}
#endif
