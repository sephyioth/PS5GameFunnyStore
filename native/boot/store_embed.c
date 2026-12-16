/*
 * Extract embedded GameFunStore (www + default config) from ELF .rodata.
 * Blob built by pack_embed.py → assets/store_embed.bin → .incbin
 */
#include "store_embed.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Host smoke builds may omit the blob; define empty weak symbols. */
#ifdef HOST_BUILD
static const unsigned char store_embed_bin[4] = {'G', 'F', 'S', '0'};
static const unsigned char store_embed_bin_end[1] = {0};
#else
__asm__(".section .rodata\n"
        ".global store_embed_bin\n"
        ".global store_embed_bin_end\n"
        ".align 16\n"
        "store_embed_bin:\n"
        ".incbin \"assets/store_embed.bin\"\n"
        "store_embed_bin_end:\n"
        ".previous\n");
extern const unsigned char store_embed_bin[];
extern const unsigned char store_embed_bin_end[];
#endif

static size_t embed_size(void) {
  return (size_t)(store_embed_bin_end - store_embed_bin);
}

static uint16_t rd_u16(const unsigned char **p, const unsigned char *end) {
  uint16_t v;
  if (*p + 2 > end) return 0;
  v = (uint16_t)(*p)[0] | ((uint16_t)(*p)[1] << 8);
  *p += 2;
  return v;
}

static uint32_t rd_u32(const unsigned char **p, const unsigned char *end) {
  uint32_t v;
  if (*p + 4 > end) return 0;
  v = (uint32_t)(*p)[0] | ((uint32_t)(*p)[1] << 8) | ((uint32_t)(*p)[2] << 16) |
      ((uint32_t)(*p)[3] << 24);
  *p += 4;
  return v;
}

static int ensure_dir_p(const char *path) {
  char tmp[1024];
  size_t n = strlen(path);
  size_t i;
  if (n >= sizeof(tmp)) return -1;
  memcpy(tmp, path, n + 1);
  for (i = 1; i < n; i++) {
    if (tmp[i] != '/') continue;
    tmp[i] = 0;
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
      tmp[i] = '/';
      return -1;
    }
    tmp[i] = '/';
  }
  if (mkdir(path, 0755) != 0 && errno != EEXIST) return -1;
  return 0;
}

static int write_file_bytes(const char *path, const void *data, size_t len) {
  char parent[1024];
  const char *slash;
  FILE *f;
  size_t n = strlen(path);
  if (n >= sizeof(parent)) return -1;
  memcpy(parent, path, n + 1);
  slash = strrchr(parent, '/');
  if (slash && slash != parent) {
    parent[slash - parent] = 0;
    if (ensure_dir_p(parent) != 0) return -1;
  }
  f = fopen(path, "wb");
  if (!f) return -1;
  if (fwrite(data, 1, len, f) != len) {
    fclose(f);
    return -1;
  }
  fclose(f);
  return 0;
}

static int file_exists(const char *path) {
  struct stat st;
  return stat(path, &st) == 0;
}

static char g_embed_stamp[128];

const char *store_embed_stamp(void) {
  const unsigned char *p;
  const unsigned char *end;
  uint16_t stamp_len;
  size_t total;

  if (g_embed_stamp[0]) return g_embed_stamp;
  total = embed_size();
  if (total < 8) return "";
  p = store_embed_bin;
  end = store_embed_bin + total;
  if (memcmp(p, "GFS1", 4) != 0) return "";
  p += 4;
  stamp_len = rd_u16(&p, end);
  if (!stamp_len || stamp_len >= sizeof(g_embed_stamp) || p + stamp_len > end) return "";
  memcpy(g_embed_stamp, p, stamp_len);
  g_embed_stamp[stamp_len] = 0;
  return g_embed_stamp;
}

/* ---------- 直接在 ELF 内嵌 blob 中查找文件，不写磁盘 ---------- */

int store_embed_find(const char *rel_path, const unsigned char **data, size_t *size) {
  const unsigned char *p;
  const unsigned char *end;
  uint16_t stamp_len, path_len;
  uint32_t nfiles, i, fsize;
  size_t total;

  if (!rel_path || !rel_path[0] || !data || !size) return -1;
  *data = NULL;
  *size = 0;

  total = embed_size();
  if (total < 12) return -1;
  p = store_embed_bin;
  end = store_embed_bin + total;
  if (memcmp(p, "GFS1", 4) != 0) return -1;
  p += 4;

  stamp_len = rd_u16(&p, end);
  if (p + stamp_len > end) return -1;
  p += stamp_len;

  nfiles = rd_u32(&p, end);
  for (i = 0; i < nfiles; i++) {
    const unsigned char *path_start;
    path_len = rd_u16(&p, end);
    if (!path_len || p + path_len + 4 > end) return -1; /* +4 for size u32 */
    path_start = p;
    p += path_len;
    fsize = rd_u32(&p, end);
    if (p + fsize > end) return -1;

    /* 支持 "www/index.html" 或 "/www/index.html" 两种格式 */
    int match = 0;
    size_t rlen = strlen(rel_path);
    if (path_len == rlen && memcmp(path_start, rel_path, path_len) == 0)
      match = 1;
    else if (rel_path[0] == '/' && path_len == rlen - 1 &&
             memcmp(path_start, rel_path + 1, path_len) == 0)
      match = 1;

    if (match) {
      *data = p;
      *size = fsize;
      return 0;
    }
    p += fsize;
  }
  return -1;
}

/* ---------- 仅提取 config.json 到磁盘（保留用户配置） ---------- */

int store_embed_extract(const char *root_dir) {
  const unsigned char *p;
  const unsigned char *end;
  char stamp_path[1024];
  char stamp_cur[128];
  uint16_t stamp_len;
  uint32_t nfiles, i;
  size_t total;

  if (!root_dir || !root_dir[0]) return -1;
  total = embed_size();
  if (total < 8) return -1;
  p = store_embed_bin;
  end = store_embed_bin + total;
  if (memcmp(p, "GFS1", 4) != 0) {
    fprintf(stderr, "[gamefun] embed: no store blob (or HOST empty)\n");
    return -1;
  }
  p += 4;
  stamp_len = rd_u16(&p, end);
  if (!stamp_len || stamp_len >= sizeof(stamp_cur) || p + stamp_len > end) return -1;
  memcpy(stamp_cur, p, stamp_len);
  stamp_cur[stamp_len] = 0;
  p += stamp_len;

  if (ensure_dir_p(root_dir) != 0) return -1;
  {
    char data_dir[1024];
    snprintf(data_dir, sizeof(data_dir), "%s/data", root_dir);
    ensure_dir_p(data_dir);
  }

  nfiles = rd_u32(&p, end);
  snprintf(stamp_path, sizeof(stamp_path), "%s/data/embed_stamp", root_dir);
  {
    int stamp_changed = 1;
    FILE *sf = fopen(stamp_path, "rb");
    if (sf) {
      char prev[128];
      size_t n = fread(prev, 1, sizeof(prev) - 1, sf);
      fclose(sf);
      prev[n] = 0;
      if (n == strlen(stamp_cur) && !memcmp(prev, stamp_cur, n)) stamp_changed = 0;
    }
    fprintf(stderr, "[gamefun] embed extract → %s (files=%u stamp=%s %s)\n", root_dir,
            (unsigned)nfiles, stamp_cur, stamp_changed ? "upgrade" : "unchanged");
    if (!stamp_changed) {
      /* stamp 相同：不覆盖用户已改的 www/config，HTTP 仍可走磁盘或 blob */
      return 0;
    }
  }

  for (i = 0; i < nfiles; i++) {
    uint16_t path_len;
    uint32_t size;
    char rel[512];
    char full[1024];

    path_len = rd_u16(&p, end);
    if (!path_len || path_len >= sizeof(rel) || p + path_len > end) return -1;
    memcpy(rel, p, path_len);
    rel[path_len] = 0;
    p += path_len;
    size = rd_u32(&p, end);
    if (p + size > end) return -1;

    snprintf(full, sizeof(full), "%s/%s", root_dir, rel);
    if (!strcmp(rel, "config.json")) {
      if (!file_exists(full)) {
        if (write_file_bytes(full, p, size) != 0)
          fprintf(stderr, "[gamefun] embed write fail %s\n", full);
        else
          fprintf(stderr, "[gamefun] embed wrote default %s\n", full);
      }
    } else {
      /* stamp 变化：覆盖 www，避免主页还在吃旧文件 */
      if (write_file_bytes(full, p, size) != 0)
        fprintf(stderr, "[gamefun] embed write fail %s\n", full);
    }
    p += size;
  }

  write_file_bytes(stamp_path, stamp_cur, strlen(stamp_cur));
  return 0;
}
