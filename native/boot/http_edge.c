/*
 * GameFun localhost edge: static www + /api/client JSON + proxy catalog to Flask.
 * Builds for PS5 (Prospero) and HOST_BUILD (macOS/Linux smoke test).
 */
#define _GNU_SOURCE
#include "http_edge.h"
#include "gamefun_config.h"
#include "store_embed.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#if defined(HOST_BUILD) && !defined(__APPLE__)
#include <sys/statfs.h>
#else
#include <sys/mount.h>
#endif

#ifndef HOST_BUILD
/* Prospero: 本机网卡 MAC，用作主机设备编号 */
typedef struct SceNetEtherAddr {
  uint8_t data[6];
} SceNetEtherAddr;
int sceNetGetMacAddress(SceNetEtherAddr *addr, int flags);
#endif

#define REQ_MAX (64 * 1024)
#define BODY_MAX (256 * 1024)
#define COVER_MAX (2 * 1024 * 1024)
#define PATH_MAX_LEN 1024
#define ORIGIN_MAX 256
/* 与后端 X-GameFun-Content: fast-1m 对齐；堆分配避免 1MiB 栈爆 */
#define DL_RECV_BUF (1024 * 1024)
/* 进度落盘：5MiB 或 2s，减轻边下边写 downloads.json */
#define DL_PROGRESS_EVERY_BYTES (5ULL * 1024ULL * 1024ULL)
#define DL_PROGRESS_EVERY_MS 2000

static char g_root[PATH_MAX_LEN];
static char g_www[PATH_MAX_LEN];
static char g_data[PATH_MAX_LEN];
static char g_cache[PATH_MAX_LEN];
static char g_cache_covers[PATH_MAX_LEN];
static char g_api_origin[ORIGIN_MAX];
static char g_api_host[128];
static int g_api_port = 5001;
/* 可选：游戏本体内容中继（开发机挂载 NAS 时），与目录 API 可分离 */
static char g_content_origin[ORIGIN_MAX];
static char g_content_host[128];
static int g_content_port = 0;
static int g_dl_wake = 0;
static int g_dl_busy = 0;
static char g_dl_active_id[80];
static int g_dl_pause_flag = 0;
static long long g_dl_busy_since_ms = 0;
static int g_srv_fd = -1;

static void handle_client(int fd);

/* 下载中穿插处理新 HTTP，避免进度接口被堵死 */
static void poll_clients_once(void) {
  if (g_srv_fd < 0) return;
  fd_set rfds;
  FD_ZERO(&rfds);
  FD_SET(g_srv_fd, &rfds);
  struct timeval tv;
  tv.tv_sec = 0;
  tv.tv_usec = 0;
  if (select(g_srv_fd + 1, &rfds, NULL, NULL, &tv) <= 0) return;
  if (!FD_ISSET(g_srv_fd, &rfds)) return;
  struct sockaddr_in peer;
  socklen_t plen = sizeof(peer);
  int c = accept(g_srv_fd, (struct sockaddr *)&peer, &plen);
  if (c >= 0) handle_client(c);
}

/* ---------- utils ---------- */

/* 不用 ctype.h：Prospero 下 tolower/isspace 会拉 TLS RuneLocale，链接失败 */
static int gf_tolower(int c) {
  return (c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c;
}
static int gf_isspace(int c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

static void join_path(char *out, size_t n, const char *a, const char *b) {
  snprintf(out, n, "%s/%s", a, b);
}

static int ensure_dir(const char *path) {
  struct stat st;
  if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) return 0;
  return mkdir(path, 0755);
}

static int read_file_max(const char *path, char **out, size_t *out_len, size_t max_len) {
  FILE *fp = fopen(path, "rb");
  if (!fp) return -1;
  if (fseek(fp, 0, SEEK_END) != 0) {
    fclose(fp);
    return -1;
  }
  long sz = ftell(fp);
  if (sz < 0 || (size_t)sz > max_len) {
    fclose(fp);
    return -1;
  }
  rewind(fp);
  char *buf = (char *)malloc((size_t)sz + 1);
  if (!buf) {
    fclose(fp);
    return -1;
  }
  if (fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
    free(buf);
    fclose(fp);
    return -1;
  }
  fclose(fp);
  buf[sz] = 0;
  *out = buf;
  if (out_len) *out_len = (size_t)sz;
  return 0;
}

static int read_file(const char *path, char **out, size_t *out_len) {
  return read_file_max(path, out, out_len, BODY_MAX);
}

static int write_file_atomic(const char *path, const char *data, size_t len) {
  char tmp[PATH_MAX_LEN];
  snprintf(tmp, sizeof(tmp), "%s.tmp", path);
  FILE *fp = fopen(tmp, "wb");
  if (!fp) return -1;
  if (fwrite(data, 1, len, fp) != len) {
    fclose(fp);
    unlink(tmp);
    return -1;
  }
  fclose(fp);
  if (rename(tmp, path) != 0) {
    unlink(tmp);
    return -1;
  }
  return 0;
}

static const char *mime_for(const char *path) {
  const char *dot = strrchr(path, '.');
  if (!dot) return "application/octet-stream";
  if (!strcmp(dot, ".html")) return "text/html; charset=utf-8";
  if (!strcmp(dot, ".js")) return "application/javascript; charset=utf-8";
  if (!strcmp(dot, ".css")) return "text/css; charset=utf-8";
  if (!strcmp(dot, ".json")) return "application/json; charset=utf-8";
  if (!strcmp(dot, ".svg")) return "image/svg+xml";
  if (!strcmp(dot, ".png")) return "image/png";
  if (!strcmp(dot, ".jpg") || !strcmp(dot, ".jpeg")) return "image/jpeg";
  if (!strcmp(dot, ".webp")) return "image/webp";
  if (!strcmp(dot, ".woff2")) return "font/woff2";
  if (!strcmp(dot, ".ico")) return "image/x-icon";
  return "application/octet-stream";
}

static void parse_origin_into(const char *origin, char *out_origin, size_t origin_n, char *out_host,
                              size_t host_n, int *out_port) {
  if (!origin || !origin[0]) return;
  strncpy(out_origin, origin, origin_n - 1);
  out_origin[origin_n - 1] = 0;
  *out_port = 80;
  const char *p = origin;
  if (!strncmp(p, "http://", 7)) {
    p += 7;
    *out_port = 80;
  } else if (!strncmp(p, "https://", 8)) {
    p += 8;
    *out_port = 443;
  }
  size_t i = 0;
  while (*p && *p != ':' && *p != '/' && i + 1 < host_n) out_host[i++] = *p++;
  out_host[i] = 0;
  if (*p == ':') *out_port = atoi(p + 1);
}

static void parse_origin(const char *origin) {
  parse_origin_into(origin, g_api_origin, sizeof(g_api_origin), g_api_host, sizeof(g_api_host),
                    &g_api_port);
}

static void parse_content_origin(const char *origin) {
  g_content_origin[0] = 0;
  g_content_host[0] = 0;
  g_content_port = 0;
  parse_origin_into(origin, g_content_origin, sizeof(g_content_origin), g_content_host,
                    sizeof(g_content_host), &g_content_port);
}

void http_edge_init(const char *root_dir) {
  const char *root = root_dir && root_dir[0] ? root_dir : GAMEFUN_ROOT;
  strncpy(g_root, root, sizeof(g_root) - 1);
  join_path(g_www, sizeof(g_www), g_root, "www");
  join_path(g_data, sizeof(g_data), g_root, "data");
  join_path(g_cache, sizeof(g_cache), g_root, "cache");
  join_path(g_cache_covers, sizeof(g_cache_covers), g_cache, "covers");
  ensure_dir(g_root);
  ensure_dir(g_www);
  ensure_dir(g_data);
  ensure_dir(g_cache);
  ensure_dir(g_cache_covers);

  /* 单 ELF：首次/升级时从内嵌 blob 释放 www（config 仅在不存在时写入） */
  if (store_embed_extract(g_root) != 0) {
    fprintf(stderr, "[gamefun] embed extract skipped (using on-disk store if any)\n");
  }

  char cfg_path[PATH_MAX_LEN];
  join_path(cfg_path, sizeof(cfg_path), g_root, "config.json");
  char *cfg = NULL;
  parse_origin(GAMEFUN_DEFAULT_API_ORIGIN);
  g_content_origin[0] = 0;
  g_content_host[0] = 0;
  g_content_port = 0;
  if (read_file(cfg_path, &cfg, NULL) == 0) {
    const char *key = strstr(cfg, "\"api_origin\"");
    if (key) {
      const char *q1 = strchr(key + 12, '"');
      if (q1) {
        q1++;
        const char *q2 = strchr(q1, '"');
        if (q2 && (size_t)(q2 - q1) < ORIGIN_MAX) {
          char origin[ORIGIN_MAX];
          memcpy(origin, q1, (size_t)(q2 - q1));
          origin[q2 - q1] = 0;
          /* 空字符串表示尚未配置，保留编译期默认，等用户弹框填写 */
          if (origin[0]) parse_origin(origin);
        }
      }
    }
    key = strstr(cfg, "\"content_origin\"");
    if (key) {
      /* "content_origin" 含引号共 17 字节；跳到值的起始引号 */
      const char *colon = strchr(key + 15, ':');
      const char *q1 = colon ? strchr(colon, '"') : NULL;
      if (q1) {
        q1++;
        const char *q2 = strchr(q1, '"');
        if (q2 && (size_t)(q2 - q1) < ORIGIN_MAX) {
          char origin[ORIGIN_MAX];
          memcpy(origin, q1, (size_t)(q2 - q1));
          origin[q2 - q1] = 0;
          if (origin[0]) parse_content_origin(origin);
        }
      }
    }
    free(cfg);
  }
  fprintf(stderr, "[gamefun] root=%s www=%s api=%s:%d content=%s:%d\n", g_root, g_www,
          g_api_host, g_api_port, g_content_host[0] ? g_content_host : "-", g_content_port);
}

/* ---------- HTTP response helpers ---------- */

static void send_raw(int fd, const char *data, size_t len) {
  size_t off = 0;
  while (off < len) {
    ssize_t n = write(fd, data + off, len - off);
    if (n <= 0) break;
    off += (size_t)n;
  }
}

static void send_response_ex(int fd, int code, const char *status, const char *ctype,
                             const char *body, size_t body_len, const char *cache_ctl) {
  char hdr[768];
  if (!cache_ctl || !cache_ctl[0])
    cache_ctl = "no-store, no-cache, must-revalidate, max-age=0";
  const char *pragma = strstr(cache_ctl, "no-store") ? "Pragma: no-cache\r\n" : "";
  int n = snprintf(hdr, sizeof(hdr),
                   "HTTP/1.1 %d %s\r\n"
                   "Content-Type: %s\r\n"
                   "Content-Length: %zu\r\n"
                   "Connection: close\r\n"
                   "Cache-Control: %s\r\n"
                   "%s"
                   "Access-Control-Allow-Origin: *\r\n"
                   "Access-Control-Allow-Headers: Content-Type, Authorization\r\n"
                   "Access-Control-Allow-Methods: GET,POST,PUT,DELETE,OPTIONS\r\n"
                   "\r\n",
                   code, status, ctype, body_len, cache_ctl, pragma);
  if (n > 0) send_raw(fd, hdr, (size_t)n);
  if (body && body_len) send_raw(fd, body, body_len);
}

static void send_response(int fd, int code, const char *status, const char *ctype,
                          const char *body, size_t body_len) {
  send_response_ex(fd, code, status, ctype, body, body_len, NULL);
}

static void send_json(int fd, int code, const char *status, const char *json) {
  send_response(fd, code, status, "application/json; charset=utf-8", json,
                json ? strlen(json) : 0);
}

/* 优先磁盘 www（WFM/extract 刚同步的新包），没有再走 ELF 内嵌 blob */

static int send_file_from_disk(int fd, const char *path);

static int send_www_asset(int fd, const char *url_path) {
  const char *rel = url_path;
  if (rel[0] == '/') rel++;
  if (!rel[0] || !strcmp(rel, "")) rel = "index.html";
  if (strstr(rel, "..")) return 0;

  /* 1) 磁盘：deploy 同步 / stamp 升级解压后立刻生效，不必等旧 ELF 进程退出 */
  {
    char file_path[PATH_MAX_LEN];
    struct stat st;
    snprintf(file_path, sizeof(file_path), "%s/%s", g_www, rel);
    if (stat(file_path, &st) == 0 && S_ISREG(st.st_mode))
      return send_file_from_disk(fd, file_path);
    snprintf(file_path, sizeof(file_path), "%s/index.html", g_www);
    if (stat(file_path, &st) == 0 && S_ISREG(st.st_mode))
      return send_file_from_disk(fd, file_path);
  }

  /* 2) ELF 内存 blob（单文件 ELF、尚未写盘时） */
  char blob_path[512];
  snprintf(blob_path, sizeof(blob_path), "www/%s", rel);
  {
    const unsigned char *data = NULL;
    size_t size = 0;
    if (store_embed_find(blob_path, &data, &size) == 0 && data && size > 0) {
      send_response(fd, 200, "OK", mime_for(rel), (const char *)data, size);
      return 1;
    }
    if (store_embed_find("www/index.html", &data, &size) == 0 && data && size > 0) {
      send_response(fd, 200, "OK", "text/html; charset=utf-8", (const char *)data, size);
      return 1;
    }
  }
  return 0;
}

static int send_file_from_disk(int fd, const char *path) {
  char *buf = NULL;
  size_t len = 0;
  if (read_file(path, &buf, &len) != 0) {
    send_json(fd, 404, "Not Found", "{\"error\":\"not_found\"}");
    return 0;
  }
  send_response(fd, 200, "OK", mime_for(path), buf, len);
  free(buf);
  return 1;
}

/* ---------- proxy to Flask ---------- */

static int proxy_catalog(int client_fd, const char *method, const char *path_qs,
                         const char *body, size_t body_len) {
  char portbuf[16];
  snprintf(portbuf, sizeof(portbuf), "%d", g_api_port);
  struct addrinfo hints, *res = NULL;
  memset(&hints, 0, sizeof(hints));
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_family = AF_UNSPEC;
  if (getaddrinfo(g_api_host, portbuf, &hints, &res) != 0 || !res) {
    send_json(client_fd, 502, "Bad Gateway", "{\"error\":\"api_unavailable\"}");
    return -1;
  }
  int s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (s < 0) {
    freeaddrinfo(res);
    send_json(client_fd, 502, "Bad Gateway", "{\"error\":\"api_unavailable\"}");
    return -1;
  }
  /* 必须设超时：上游 /api/games 卡住时否则单线程边车整站假死，WebView 白屏/报错 */
  {
    struct timeval tv;
    tv.tv_sec = 5;
    tv.tv_usec = 0;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  }
  if (connect(s, res->ai_addr, res->ai_addrlen) != 0) {
    close(s);
    freeaddrinfo(res);
    send_json(client_fd, 502, "Bad Gateway", "{\"error\":\"api_unavailable\"}");
    return -1;
  }
  freeaddrinfo(res);

  char hdr[2048];
  int hn = snprintf(hdr, sizeof(hdr),
                    "%s %s HTTP/1.0\r\n"
                    "Host: %s:%d\r\n"
                    "Connection: close\r\n"
                    "x-gamefun-gateway: %s\r\n"
                    "User-Agent: Mozilla/5.0 (PlayStation; PlayStation 5) AppleWebKit/605.1.15\r\n"
                    "Accept: */*\r\n",
                    method, path_qs, g_api_host, g_api_port, GAMEFUN_GATEWAY_SECRET);
  if (body_len > 0) {
    hn += snprintf(hdr + hn, sizeof(hdr) - (size_t)hn,
                   "Content-Type: application/json\r\nContent-Length: %zu\r\n", body_len);
  }
  hn += snprintf(hdr + hn, sizeof(hdr) - (size_t)hn, "\r\n");
  send_raw(s, hdr, (size_t)hn);
  if (body_len > 0 && body) send_raw(s, body, body_len);

  int wrote = 0;
  char chunk[4096];
  for (;;) {
    ssize_t n = read(s, chunk, sizeof(chunk));
    if (n <= 0) break;
    send_raw(client_fd, chunk, (size_t)n);
    wrote = 1;
  }
  close(s);
  if (!wrote) {
    send_json(client_fd, 502, "Bad Gateway", "{\"error\":\"api_unavailable\"}");
    return -1;
  }
  return 0;
}

static int is_catalog_path(const char *path) {
  if (!strncmp(path, "/images/", 8)) return 1;
  if (!strncmp(path, "/api/", 5) && strncmp(path, "/api/client", 11) != 0) return 1;
  return 0;
}

/* ---------- /api/client (local JSON files) ---------- */

static void data_path(char *out, size_t n, const char *name) {
  join_path(out, n, g_data, name);
}

static char *load_or_default(const char *name, const char *fallback) {
  char path[PATH_MAX_LEN];
  data_path(path, sizeof(path), name);
  char *buf = NULL;
  if (read_file(path, &buf, NULL) == 0) return buf;
  if (!fallback) fallback = "{}";
  buf = strdup(fallback);
  if (buf) write_file_atomic(path, buf, strlen(buf));
  return buf;
}

#ifndef _GNU_SOURCE
static const char *gf_strcasestr(const char *hay, const char *needle) {
  if (!hay || !needle) return NULL;
  size_t nlen = strlen(needle);
  for (; *hay; hay++) {
    size_t i = 0;
    while (i < nlen && hay[i] &&
           gf_tolower((unsigned char)hay[i]) == gf_tolower((unsigned char)needle[i]))
      i++;
    if (i == nlen) return hay;
  }
  return NULL;
}
#define strcasestr gf_strcasestr
#endif

static void save_data(const char *name, const char *json) {
  char path[PATH_MAX_LEN];
  data_path(path, sizeof(path), name);
  write_file_atomic(path, json, strlen(json));
}

/* ---------- storage probe (statfs) ---------- */

static int extract_int_field(const char *json, const char *key, long *out);
static int extract_bool_field(const char *json, const char *key);
static int extract_string_field(const char *json, const char *key, char *out, size_t n);
static int rewrite_root_config(const char *license_token_or_null);

typedef struct {
  int present;
  int selectable;
  unsigned long long total_bytes;
  unsigned long long used_bytes;
  unsigned long long free_bytes;
  double total_gb;
  double used_gb;
  double free_gb;
  double used_ratio;
} storage_probe_t;

typedef struct {
  const char *id;
  const char *kind;
  const char *label;
  const char *hint;
  const char *install_path;
} storage_target_def_t;

static double bytes_to_gb(unsigned long long bytes) {
  return ((double)bytes / (1024.0 * 1024.0 * 1024.0));
}

static void round_gb(double *gb) {
  /* 与 Node toGb 一致：保留两位小数 */
  *gb = ((double)((long long)(*gb * 100.0 + 0.5))) / 100.0;
}

static void probe_storage_path(const char *path, storage_probe_t *out) {
  memset(out, 0, sizeof(*out));
  if (!path || !path[0]) return;

  struct stat st_path;
  if (stat(path, &st_path) != 0) return;

  struct statfs st;
  if (statfs(path, &st) != 0) return;

  unsigned long long bsize = (unsigned long long)st.f_bsize;
  if (bsize == 0) return;
  unsigned long long total = (unsigned long long)st.f_blocks * bsize;
  unsigned long long free_b =
      (st.f_bavail < 0) ? 0ULL : (unsigned long long)st.f_bavail * bsize;
  unsigned long long used = total > free_b ? total - free_b : 0ULL;

  out->present = 1;
  out->selectable = 1;
  out->total_bytes = total;
  out->used_bytes = used;
  out->free_bytes = free_b;
  out->total_gb = bytes_to_gb(total);
  out->used_gb = bytes_to_gb(used);
  out->free_gb = bytes_to_gb(free_b);
  round_gb(&out->total_gb);
  round_gb(&out->used_gb);
  round_gb(&out->free_gb);
  out->used_ratio = total > 0 ? (double)used / (double)total : 0.0;
  /* 四位小数 */
  out->used_ratio = ((double)((long long)(out->used_ratio * 10000.0 + 0.5))) / 10000.0;
}

static const char *read_storage_pref_id(void) {
  static char pref_id[64];
  pref_id[0] = 0;
  char *raw = NULL;
  char path[PATH_MAX_LEN];
  data_path(path, sizeof(path), "storage-pref.json");
  if (read_file(path, &raw, NULL) != 0 || !raw) return NULL;
  /* 必须用 extract_string_field：旧实现 key+10 会误解析成 ":" */
  if (extract_string_field(raw, "target_id", pref_id, sizeof(pref_id)) != 0)
    pref_id[0] = 0;
  free(raw);
  return pref_id[0] ? pref_id : NULL;
}

static int append_storage_target(char *out, size_t n, size_t *off, int *first,
                                 const storage_target_def_t *def,
                                 const storage_probe_t *probe) {
  /* install_path 为编译期常量，无 JSON 特殊字符 */
  int wrote = snprintf(
      out + *off, n > *off ? n - *off : 0,
      "%s{\"id\":\"%s\",\"kind\":\"%s\",\"label\":\"%s\",\"hint\":\"%s\","
      "\"install_path\":\"%s\",\"path\":\"%s\","
      "\"present\":%s,\"selectable\":%s,"
      "\"total_bytes\":%llu,\"used_bytes\":%llu,\"free_bytes\":%llu,"
      "\"total_gb\":%.2f,\"used_gb\":%.2f,\"free_gb\":%.2f,\"used_ratio\":%.4f}",
      *first ? "" : ",", def->id, def->kind, def->label, def->hint,
      def->install_path, def->install_path, probe->present ? "true" : "false",
      probe->selectable ? "true" : "false",
      (unsigned long long)probe->total_bytes, (unsigned long long)probe->used_bytes,
      (unsigned long long)probe->free_bytes, probe->total_gb, probe->used_gb,
      probe->free_gb, probe->used_ratio);
  if (wrote < 0 || (size_t)wrote >= (n > *off ? n - *off : 0)) return -1;
  *off += (size_t)wrote;
  *first = 0;
  return 0;
}

static char *build_storage_json(void) {
  static const storage_target_def_t defs[] = {
      {"internal", "internal", "内置硬盘", "PKG/FPKG 经 Pkgmanager(:8844) 安装到 homebrew",
       "/data/homebrew"},
      {"external", "external", "外置硬盘", "安装到 mnt/ext1/ 根目录", "/mnt/ext1"},
      {"exfat", "exfat", "exFAT（ShadowMount）",
       "把游戏目录放到 /mnt/usb0/exFAT，完成后会尝试重启 ShadowMount",
       "/mnt/usb0/exFAT"},
  };
  storage_probe_t probes[3];
  int selectable_mask[3];
  for (int i = 0; i < 3; i++) {
    probe_storage_path(defs[i].install_path, &probes[i]);
    selectable_mask[i] = probes[i].selectable;
  }

  const char *pref = read_storage_pref_id();
  const char *selected = NULL;
  if (pref) {
    for (int i = 0; i < 3; i++) {
      if (selectable_mask[i] && !strcmp(pref, defs[i].id)) {
        selected = defs[i].id;
        break;
      }
    }
  }
  if (!selected) {
    for (int i = 0; i < 3; i++) {
      if (selectable_mask[i]) {
        selected = defs[i].id;
        break;
      }
    }
  }

  char *out = (char *)malloc(4096);
  if (!out) return NULL;
  size_t off = 0;
  /* selected_id + selected：兼容新旧前端 */
  int n = snprintf(out, 4096,
                   "{\"mode\":\"ps5\",\"mode_label\":\"PS5\","
                   "\"selected_id\":%s%s%s,\"selected\":%s%s%s,\"targets\":[",
                   selected ? "\"" : "null", selected ? selected : "",
                   selected ? "\"" : "", selected ? "\"" : "null",
                   selected ? selected : "", selected ? "\"" : "");
  if (n < 0 || n >= 4096) {
    free(out);
    return NULL;
  }
  off = (size_t)n;
  int first = 1;
  for (int i = 0; i < 3; i++) {
    if (append_storage_target(out, 4096, &off, &first, &defs[i], &probes[i]) != 0) {
      free(out);
      return NULL;
    }
  }
  if (off + 3 >= 4096) {
    free(out);
    return NULL;
  }
  out[off++] = ']';
  out[off++] = '}';
  out[off] = 0;
  return out;
}

static void json_escape_append(char *out, size_t n, size_t *off, const char *s);

/* 拉取目录 API，返回 malloc 的 body（不含 HTTP 头）；失败返回 -1 */
static int catalog_fetch(const char *method, const char *path_qs, const char *req_body,
                         size_t req_len, char **out_body, size_t *out_len) {
  char portbuf[16];
  snprintf(portbuf, sizeof(portbuf), "%d", g_api_port);
  struct addrinfo hints, *res = NULL;
  memset(&hints, 0, sizeof(hints));
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_family = AF_UNSPEC;
  if (getaddrinfo(g_api_host, portbuf, &hints, &res) != 0 || !res) return -1;
  int s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (s < 0 || connect(s, res->ai_addr, res->ai_addrlen) != 0) {
    if (s >= 0) close(s);
    freeaddrinfo(res);
    return -1;
  }
  freeaddrinfo(res);
  {
    struct timeval tv;
    tv.tv_sec = 6;
    tv.tv_usec = 0;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  }

  char hdr[2048];
  int hn = snprintf(hdr, sizeof(hdr),
                    "%s %s HTTP/1.0\r\nHost: %s:%d\r\nConnection: close\r\n"
                    "x-gamefun-gateway: %s\r\n"
                    "User-Agent: Mozilla/5.0 (PlayStation; PlayStation 5) AppleWebKit/605.1.15\r\n"
                    "Accept: application/json\r\n",
                    method, path_qs, g_api_host, g_api_port, GAMEFUN_GATEWAY_SECRET);
  if (req_len > 0) {
    hn += snprintf(hdr + hn, sizeof(hdr) - (size_t)hn,
                   "Content-Type: application/json\r\nContent-Length: %zu\r\n", req_len);
  }
  hn += snprintf(hdr + hn, sizeof(hdr) - (size_t)hn, "\r\n");
  send_raw(s, hdr, (size_t)hn);
  if (req_len > 0 && req_body) send_raw(s, req_body, req_len);

  size_t cap = 8192, len = 0;
  char *buf = (char *)malloc(cap);
  if (!buf) {
    close(s);
    return -1;
  }
  for (;;) {
    if (len + 4096 > cap) {
      cap *= 2;
      char *nbuf = (char *)realloc(buf, cap);
      if (!nbuf) {
        free(buf);
        close(s);
        return -1;
      }
      buf = nbuf;
    }
    ssize_t n = read(s, buf + len, 4095);
    if (n <= 0) break;
    len += (size_t)n;
  }
  close(s);
  buf[len] = 0;
  char *hdr_end = strstr(buf, "\r\n\r\n");
  if (!hdr_end) {
    free(buf);
    return -1;
  }
  char *body = hdr_end + 4;
  size_t blen = len - (size_t)(body - buf);
  char *out = (char *)malloc(blen + 1);
  if (!out) {
    free(buf);
    return -1;
  }
  memcpy(out, body, blen);
  out[blen] = 0;
  free(buf);
  *out_body = out;
  if (out_len) *out_len = blen;
  return 0;
}

static char *downloads_rebuild_deduped(const char *doc); /* game_id 唯一 */

static char *load_downloads_doc(void) {
  char *doc = load_or_default("downloads.json", "{\"items\":[],\"temp_suffix\":\".gamefun\"}");
  if (!doc) return NULL;
  /* 旧 DELETE 可能把数组黏成 }{，读入时自动补逗号 */
  int dirty = 0;
  for (char *p = doc; *p; p++) {
    if (p[0] == '}' && p[1] == '{') {
      size_t rest = strlen(p + 1);
      char *nd = (char *)realloc(doc, strlen(doc) + 2);
      if (!nd) break;
      p = nd + (p - doc);
      doc = nd;
      memmove(p + 2, p + 1, rest + 1);
      p[1] = ',';
      dirty = 1;
    }
  }
  char *deduped = downloads_rebuild_deduped(doc);
  if (deduped) {
    if (strcmp(deduped, doc) != 0) dirty = 1;
    free(doc);
    doc = deduped;
  }
  if (dirty) save_data("downloads.json", doc);
  return doc;
}

static void save_downloads_doc(const char *json) {
  save_data("downloads.json", json);
}

/* 仅「已下载且安装完成」可清除；排队/下载中/失败等一律不可删 */
static int download_item_is_clearable(const char *item_json) {
  char status[32] = "";
  extract_string_field(item_json, "status", status, sizeof(status));
  if (strcmp(status, "done") != 0) return 0;
  if (strstr(item_json, "\"install_ok\"")) return extract_bool_field(item_json, "install_ok");
  char msg[400] = "";
  extract_string_field(item_json, "install_message", msg, sizeof(msg));
  if (strstr(msg, "失败") || strstr(msg, "无法") || strstr(msg, "不存在")) return 0;
  if (strstr(msg, "已安装") || strstr(msg, "已就位") || strstr(msg, "已迁移") ||
      strstr(msg, "下载完成") || !msg[0])
    return 1;
  return 0;
}

static void download_worker_kick(void);
static void download_pump(void);

static void ensure_dir_recursive(const char *path) {
  if (!path || !path[0]) return;
  char tmp[PATH_MAX_LEN];
  size_t n = strlen(path);
  if (n >= sizeof(tmp)) return;
  memcpy(tmp, path, n + 1);
  for (char *p = tmp + 1; *p; p++) {
    if (*p == '/') {
      *p = 0;
      mkdir(tmp, 0755);
      *p = '/';
    }
  }
  mkdir(tmp, 0755);
}

/* 递归删除目录树（重装清旧目录用；失败忽略，由覆盖写兜底） */
static void remove_tree(const char *path) {
  if (!path || !path[0] || !strcmp(path, "/")) return;
  DIR *d = opendir(path);
  if (d) {
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
      if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
      char child[PATH_MAX_LEN];
      if (snprintf(child, sizeof(child), "%s/%s", path, ent->d_name) >= (int)sizeof(child))
        continue;
      /* d_type 不一定可用：用 stat 判断 */
      struct stat st;
      if (stat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
        remove_tree(child);
      } else {
        unlink(child);
      }
    }
    closedir(d);
  }
  rmdir(path);
}

/* 取消下载时禁止误删挂载根 / 盘符根 */
static int download_path_is_protected(const char *path) {
  if (!path || !path[0] || path[0] != '/') return 1;
  if (!strcmp(path, "/") || !strcmp(path, "/mnt") || !strcmp(path, "/mnt/ext1") ||
      !strcmp(path, "/mnt/usb0") || !strcmp(path, "/mnt/usb0/exFAT") || !strcmp(path, "/data") ||
      !strcmp(path, "/home") || !strcmp(path, "/usr") || !strcmp(path, "/var") ||
      !strcmp(path, "/tmp"))
    return 1;
  if (strlen(path) < 10) return 1;
  {
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    if (!base[0] || !strcmp(base, "ext1") || !strcmp(base, "usb0") || !strcmp(base, "exFAT") ||
        !strcmp(base, "mnt") || !strcmp(base, "data") || !strcmp(base, "home") ||
        !strcmp(base, "usr") || !strcmp(base, "var") || !strcmp(base, "tmp"))
      return 1;
  }
  return 0;
}

static void download_rm_path(const char *path) {
  if (download_path_is_protected(path)) return;
  struct stat st;
  if (stat(path, &st) != 0) return;
  if (S_ISDIR(st.st_mode))
    remove_tree(path);
  else
    unlink(path);
}

/* 像 PPSA/CUSA/game- 这类游戏落盘子目录，可整目录清掉 */
static int download_looks_like_game_folder(const char *path) {
  if (download_path_is_protected(path)) return 0;
  const char *base = strrchr(path, '/');
  base = base ? base + 1 : path;
  if (!base[0]) return 0;
  if (!strncmp(base, "PPSA", 4) || !strncmp(base, "CUSA", 4) || !strncmp(base, "PPKG", 4) ||
      !strncmp(base, "game-", 5))
    return 1;
  /* 常见套层目录名：TitleId-后缀 */
  if (strlen(base) >= 6 && (base[0] == 'P' || base[0] == 'C') && strchr(base, '-')) return 1;
  return 0;
}

/* 清理 .gamefun 临时文件；未完成任务额外删除 final_path 半成品目录/文件 */
static void download_cleanup_artifacts(const char *temp_path, const char *final_path,
                                       int remove_final) {
  if (temp_path && temp_path[0]) {
    size_t n = strlen(temp_path);
    if (n > 8 && !strcmp(temp_path + n - 8, ".gamefun")) {
      download_rm_path(temp_path);
      /* temp = final.gamefun 时，顺带清同名半成品目录/文件 */
      if (remove_final) {
        char stem[PATH_MAX_LEN];
        if (n - 8 < sizeof(stem)) {
          memcpy(stem, temp_path, n - 8);
          stem[n - 8] = 0;
          download_rm_path(stem);
        }
      }
    }
  }
  if (final_path && final_path[0] && !download_path_is_protected(final_path)) {
    char buf[PATH_MAX_LEN];
    if (snprintf(buf, sizeof(buf), "%s.gamefun", final_path) < (int)sizeof(buf))
      download_rm_path(buf);
    if (remove_final) {
      download_rm_path(final_path);
      /* 下载中 final_path 常被改成「当前文件」，再尝试清父级游戏目录 */
      char parent[PATH_MAX_LEN];
      snprintf(parent, sizeof(parent), "%s", final_path);
      char *slash = strrchr(parent, '/');
      if (slash && slash != parent) {
        *slash = 0;
        if (download_looks_like_game_folder(parent)) download_rm_path(parent);
      }
    }
  }
}

/* ShadowMount / 外置盘根识别的镜像容器后缀 */
static int name_is_image_container(const char *name) {
  if (!name || !name[0]) return 0;
  size_t n = strlen(name);
  static const char *exts[] = {".exfat", ".ffpkg", ".ffpfs", ".ffpfsc"};
  for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
    size_t el = strlen(exts[i]);
    if (n >= el && strcasecmp(name + n - el, exts[i]) == 0) return 1;
  }
  return 0;
}

/* 清单里是否有「一级路径为镜像容器」的文件（勿只看首项：常有 .txt 排在 .exfat 前） */
static int manifest_has_top_image_container(const char *manifest) {
  if (!manifest) return 0;
  const char *fp = strstr(manifest, "\"files\"");
  const char *fa = fp ? strchr(fp, '[') : NULL;
  if (!fa) return 0;
  const char *pp = fa;
  while ((pp = strstr(pp, "\"path\"")) != NULL) {
    char rel[512] = "";
    extract_string_field(pp, "path", rel, sizeof(rel));
    pp += 6;
    if (!rel[0] || strstr(rel, "..")) continue;
    const char *sp = strchr(rel, '/');
    size_t c0_len = sp ? (size_t)(sp - rel) : strlen(rel);
    if (c0_len == 0 || c0_len >= sizeof(rel)) continue;
    char top[512];
    memcpy(top, rel, c0_len);
    top[c0_len] = 0;
    if (name_is_image_container(top)) return 1;
  }
  return 0;
}

/* 解压后的文件夹游戏：根上有 eboot.bin，且有 sce_sys/（通常含 param.json） */
static int manifest_is_folder_game(const char *manifest) {
  if (!manifest) return 0;
  const char *fp = strstr(manifest, "\"files\"");
  const char *fa = fp ? strchr(fp, '[') : NULL;
  if (!fa) return 0;
  int has_eboot = 0;
  int has_sce = 0;
  const char *pp = fa;
  while ((pp = strstr(pp, "\"path\"")) != NULL) {
    char rel[512] = "";
    extract_string_field(pp, "path", rel, sizeof(rel));
    pp += 6;
    if (!rel[0] || strstr(rel, "..")) continue;
    if (!strcasecmp(rel, "eboot.bin")) has_eboot = 1;
    if (!strncasecmp(rel, "sce_sys/", 8) || !strcasecmp(rel, "sce_sys")) has_sce = 1;
    if (has_eboot && has_sce) return 1;
  }
  return 0;
}

/* 下载完成后：把套层目录里的镜像容器（及同级 .txt 说明）提升到盘根，再删空壳。
 * 返回提升后的首个镜像完整路径到 out_path；无提升则返回 0。 */
static int promote_images_to_disk_root(const char *game_root, const char *dest_root, char *out_path,
                                       size_t out_n) {
  if (out_path && out_n) out_path[0] = 0;
  if (!game_root || !dest_root || !game_root[0] || !dest_root[0]) return 0;
  if (strcmp(game_root, dest_root) == 0) return 0;
  DIR *d = opendir(game_root);
  if (!d) return 0;
  int moved = 0;
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL) {
    if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
    int is_img = name_is_image_container(ent->d_name);
    size_t nlen = strlen(ent->d_name);
    int is_txt = nlen >= 4 && strcasecmp(ent->d_name + nlen - 4, ".txt") == 0;
    if (!is_img && !is_txt) continue;
    char src[PATH_MAX_LEN], dst[PATH_MAX_LEN];
    if (snprintf(src, sizeof(src), "%s/%s", game_root, ent->d_name) >= (int)sizeof(src)) continue;
    if (snprintf(dst, sizeof(dst), "%s/%s", dest_root, ent->d_name) >= (int)sizeof(dst)) continue;
    struct stat st;
    if (stat(src, &st) != 0 || !S_ISREG(st.st_mode)) continue;
    /* 目标已存在且同大小：视为已提升，删源即可 */
    struct stat dst_st;
    if (stat(dst, &dst_st) == 0 && S_ISREG(dst_st.st_mode) && dst_st.st_size == st.st_size) {
      unlink(src);
      if (is_img && out_path && out_n && !out_path[0])
        snprintf(out_path, out_n, "%s", dst);
      moved = 1;
      continue;
    }
    if (rename(src, dst) != 0) {
      /* 跨设备时 rename 失败则跳过（外置盘内同卷应成功） */
      continue;
    }
    if (is_img && out_path && out_n && !out_path[0]) snprintf(out_path, out_n, "%s", dst);
    moved = 1;
  }
  closedir(d);
  if (moved) {
    /* 空壳或只剩无关残留时尽量清掉 NAS 目录名这一层 */
    DIR *left = opendir(game_root);
    int emptyish = 1;
    if (left) {
      while ((ent = readdir(left)) != NULL) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
        emptyish = 0;
        break;
      }
      closedir(left);
    }
    if (emptyish) remove_tree(game_root);
  }
  return moved;
}

static int content_host_port(char *host, size_t host_n, int *port) {
  if (g_content_host[0] && g_content_port > 0) {
    strncpy(host, g_content_host, host_n - 1);
    host[host_n - 1] = 0;
    *port = g_content_port;
    return 0;
  }
  if (g_api_host[0] && g_api_port > 0) {
    strncpy(host, g_api_host, host_n - 1);
    host[host_n - 1] = 0;
    *port = g_api_port;
    return 0;
  }
  return -1;
}

/* 在 items 里按 id 找对象边界；返回 0 并写出 [start,end) */
static int downloads_find_item(const char *doc, const char *id, const char **start,
                               const char **end) {
  if (!doc || !id || !id[0]) return -1;
  char needle[96];
  /* 兼容 "id":"x" 与 "id": "x" */
  snprintf(needle, sizeof(needle), "\"id\":\"%s\"", id);
  const char *hit = strstr(doc, needle);
  if (!hit) {
    snprintf(needle, sizeof(needle), "\"id\": \"%s\"", id);
    hit = strstr(doc, needle);
  }
  if (!hit) return -1;
  const char *s = hit;
  while (s > doc && *s != '{') s--;
  if (*s != '{') return -1;
  int depth = 0;
  const char *p = s;
  for (; *p; p++) {
    if (*p == '{') depth++;
    else if (*p == '}') {
      depth--;
      if (depth == 0) {
        *start = s;
        *end = p + 1;
        return 0;
      }
    }
  }
  return -1;
}

/* 按 game_id 找第一条（队列新→旧）；同一游戏只应有一条 */
static int downloads_find_by_game_id(const char *doc, long game_id, const char **start,
                                    const char **end) {
  if (!doc || game_id <= 0) return -1;
  const char *items = strstr(doc, "\"items\"");
  const char *arr = items ? strchr(items, '[') : NULL;
  if (!arr) return -1;
  const char *cur = arr + 1;
  while (*cur) {
    while (*cur && (gf_isspace((unsigned char)*cur) || *cur == ',')) cur++;
    if (*cur == ']' || !*cur) break;
    if (*cur != '{') break;
    int depth = 0;
    const char *obj = cur;
    for (; *cur; cur++) {
      if (*cur == '{') depth++;
      else if (*cur == '}') {
        depth--;
        if (depth == 0) {
          cur++;
          break;
        }
      }
    }
    long gid = 0;
    extract_int_field(obj, "game_id", &gid);
    if (gid == game_id) {
      *start = obj;
      *end = cur;
      return 0;
    }
  }
  return -1;
}

/* 同一 game_id 只保留最先出现的一条（入队是头部插入，即最新） */
static char *downloads_rebuild_deduped(const char *doc) {
  if (!doc) return NULL;
  const char *items = strstr(doc, "\"items\"");
  const char *arr = items ? strchr(items, '[') : NULL;
  if (!arr) return strdup(doc);
  size_t head_len = (size_t)(arr - doc) + 1;
  size_t cap = strlen(doc) + 8;
  char *out = (char *)malloc(cap);
  if (!out) return NULL;
  memcpy(out, doc, head_len);
  size_t off = head_len;
  int kept = 0;
  long seen[128];
  int seen_n = 0;
  const char *cur = arr + 1;
  while (*cur) {
    while (*cur && (gf_isspace((unsigned char)*cur) || *cur == ',')) cur++;
    if (*cur == ']' || !*cur) break;
    if (*cur != '{') break;
    int depth = 0;
    const char *obj = cur;
    for (; *cur; cur++) {
      if (*cur == '{') depth++;
      else if (*cur == '}') {
        depth--;
        if (depth == 0) {
          cur++;
          break;
        }
      }
    }
    size_t ilen = (size_t)(cur - obj);
    long gid = 0;
    extract_int_field(obj, "game_id", &gid);
    int dup = 0;
    if (gid > 0) {
      for (int i = 0; i < seen_n; i++) {
        if (seen[i] == gid) {
          dup = 1;
          break;
        }
      }
    }
    if (dup) continue;
    if (gid > 0 && seen_n < (int)(sizeof(seen) / sizeof(seen[0]))) seen[seen_n++] = gid;
    if (kept) {
      if (off + 1 >= cap) {
        cap *= 2;
        char *n = (char *)realloc(out, cap);
        if (!n) {
          free(out);
          return NULL;
        }
        out = n;
      }
      out[off++] = ',';
    }
    if (off + ilen + 64 >= cap) {
      cap = off + ilen + 128;
      char *n = (char *)realloc(out, cap);
      if (!n) {
        free(out);
        return NULL;
      }
      out = n;
    }
    memcpy(out + off, obj, ilen);
    off += ilen;
    kept++;
  }
  const char *tail = strchr(arr, ']');
  if (!tail) tail = "],\"temp_suffix\":\".gamefun\"}";
  size_t tlen = strlen(tail);
  if (off + tlen + 1 >= cap) {
    char *n = (char *)realloc(out, off + tlen + 1);
    if (!n) {
      free(out);
      return NULL;
    }
    out = n;
  }
  memcpy(out + off, tail, tlen + 1);
  return out;
}

static int downloads_remove_span(char **doc_io, const char *start, const char *end) {
  if (!doc_io || !*doc_io || !start || !end || end < start) return -1;
  char *doc = *doc_io;
  size_t pre = (size_t)(start - doc);
  while (pre > 0 && (doc[pre - 1] == ' ' || doc[pre - 1] == '\n')) pre--;
  if (*end == ',') {
    end++;
  } else if (pre > 0 && doc[pre - 1] == ',') {
    pre--;
  }
  size_t total = pre + strlen(end) + 1;
  char *nd = (char *)malloc(total);
  if (!nd) return -1;
  memcpy(nd, doc, pre);
  memcpy(nd + pre, end, strlen(end) + 1);
  free(doc);
  *doc_io = nd;
  return 0;
}

/* install_ok_override: -1 按文案自动；0/1 强制。
 * addon_fail_*：NULL 保留旧值；非 NULL（可空串）则覆盖。 */
static int downloads_patch_item_progress_ex(const char *id, const char *status, double progress,
                                           unsigned long long bytes_done,
                                           unsigned long long bytes_total,
                                           unsigned long long speed_bps, const char *error,
                                           const char *install_message,
                                           const char *final_path_override, int install_ok_override,
                                           const char *addon_fail_reason,
                                           const char *addon_fail_paths) {
  char *doc = load_downloads_doc();
  if (!doc) return -1;
  const char *is = NULL, *ie = NULL;
  if (downloads_find_item(doc, id, &is, &ie) != 0) {
    free(doc);
    return -1;
  }
  /* 取出旧字段中我们要保留的 */
  char title[200] = "", cover[500] = "", pkg_fmt[120] = "", target_id[64] = "";
  char target_label[80] = "", install_path[200] = "", source_url[1000] = "";
  char content_base[300] = "", temp_path[400] = "", final_path[400] = "";
  char old_addon_reason[500] = "", old_addon_paths[1600] = "";
  long game_id = 0, size_mb = 0;
  extract_string_field(is, "title", title, sizeof(title));
  extract_string_field(is, "cover_url", cover, sizeof(cover));
  extract_string_field(is, "package_format", pkg_fmt, sizeof(pkg_fmt));
  extract_string_field(is, "target_id", target_id, sizeof(target_id));
  extract_string_field(is, "target_label", target_label, sizeof(target_label));
  extract_string_field(is, "install_path", install_path, sizeof(install_path));
  extract_string_field(is, "source_url", source_url, sizeof(source_url));
  extract_string_field(is, "content_base", content_base, sizeof(content_base));
  extract_string_field(is, "temp_path", temp_path, sizeof(temp_path));
  extract_string_field(is, "final_path", final_path, sizeof(final_path));
  extract_string_field(is, "addon_fail_reason", old_addon_reason, sizeof(old_addon_reason));
  extract_string_field(is, "addon_fail_paths", old_addon_paths, sizeof(old_addon_paths));
  extract_int_field(is, "game_id", &game_id);
  extract_int_field(is, "size_mb", &size_mb);
  int was_installed = extract_bool_field(is, "was_installed");
  int install_ok = 0;
  if (final_path_override && final_path_override[0]) {
    strncpy(final_path, final_path_override, sizeof(final_path) - 1);
    final_path[sizeof(final_path) - 1] = 0;
  }
  /* done：本体成功即算安装完成；「本体已安装」优先于文案里的附加失败字样 */
  if (!strcmp(status, "done")) {
    if (install_ok_override == 0 || install_ok_override == 1) {
      install_ok = install_ok_override;
    } else {
      install_ok = 1;
      if (install_message && strstr(install_message, "本体已安装"))
        install_ok = 1;
      else if (install_message && (strstr(install_message, "失败") || strstr(install_message, "无法") ||
                                   strstr(install_message, "不存在")))
        install_ok = 0;
    }
  }

  const char *addon_reason =
      addon_fail_reason ? addon_fail_reason : old_addon_reason;
  const char *addon_paths = addon_fail_paths ? addon_fail_paths : old_addon_paths;

  char title_esc[400], cover_esc[1000], src_esc[2000], fmt_esc[240], cb_esc[600];
  char tp_esc[800], fp_esc[800], err_esc[400], msg_esc[500], tl_esc[160], ip_esc[400];
  char ar_esc[1000], ap_esc[3200];
  size_t te = 0, ce = 0, se = 0, fe = 0, cbe = 0, tpe = 0, fpe = 0, ee = 0, me = 0, tle = 0,
         ipe = 0, are = 0, ape = 0;
  title_esc[0] = cover_esc[0] = src_esc[0] = fmt_esc[0] = cb_esc[0] = 0;
  tp_esc[0] = fp_esc[0] = err_esc[0] = msg_esc[0] = tl_esc[0] = ip_esc[0] = 0;
  ar_esc[0] = ap_esc[0] = 0;
  json_escape_append(title_esc, sizeof(title_esc), &te, title[0] ? title : "游戏");
  json_escape_append(cover_esc, sizeof(cover_esc), &ce, cover);
  json_escape_append(src_esc, sizeof(src_esc), &se, source_url);
  json_escape_append(fmt_esc, sizeof(fmt_esc), &fe, pkg_fmt);
  json_escape_append(cb_esc, sizeof(cb_esc), &cbe, content_base);
  json_escape_append(tp_esc, sizeof(tp_esc), &tpe, temp_path);
  json_escape_append(fp_esc, sizeof(fp_esc), &fpe, final_path);
  json_escape_append(err_esc, sizeof(err_esc), &ee, error ? error : "");
  json_escape_append(msg_esc, sizeof(msg_esc), &me, install_message ? install_message : "");
  json_escape_append(tl_esc, sizeof(tl_esc), &tle, target_label);
  json_escape_append(ip_esc, sizeof(ip_esc), &ipe, install_path);
  json_escape_append(ar_esc, sizeof(ar_esc), &are, addon_reason ? addon_reason : "");
  json_escape_append(ap_esc, sizeof(ap_esc), &ape, addon_paths ? addon_paths : "");

  char item[7200];
  snprintf(item, sizeof(item),
           "{\"id\":\"%s\",\"game_id\":%ld,\"title\":\"%s\",\"cover_url\":\"%s\","
           "\"size_mb\":%ld,\"package_format\":\"%s\",\"target_id\":\"%s\","
           "\"target_label\":\"%s\",\"install_path\":\"%s\",\"source_url\":\"%s\","
           "\"content_base\":\"%s\",\"temp_path\":\"%s\",\"final_path\":\"%s\","
           "\"temp_suffix\":\".gamefun\",\"resume_supported\":true,"
           "\"was_installed\":%s,\"install_ok\":%s,"
           "\"bytes_done\":%llu,\"bytes_total\":%llu,\"speed_bps\":%llu,"
           "\"eta_seconds\":null,\"status\":\"%s\",\"progress\":%.2f,"
           "\"error\":\"%s\",\"install_message\":\"%s\","
           "\"addon_fail_reason\":\"%s\",\"addon_fail_paths\":\"%s\"}",
           id, game_id, title_esc, cover_esc, size_mb, fmt_esc, target_id, tl_esc, ip_esc,
           src_esc, cb_esc, tp_esc, fp_esc, was_installed ? "true" : "false",
           install_ok ? "true" : "false", bytes_done, bytes_total, speed_bps, status, progress,
           err_esc, msg_esc, ar_esc, ap_esc);

  size_t pre = (size_t)(is - doc);
  size_t post_len = strlen(ie);
  size_t item_len = strlen(item);
  char *nd = (char *)malloc(pre + item_len + post_len + 1);
  if (!nd) {
    free(doc);
    return -1;
  }
  memcpy(nd, doc, pre);
  memcpy(nd + pre, item, item_len);
  memcpy(nd + pre + item_len, ie, post_len + 1);
  free(doc);
  save_downloads_doc(nd);
  free(nd);
  return 0;
}

static int downloads_patch_item_progress(const char *id, const char *status, double progress,
                                        unsigned long long bytes_done, unsigned long long bytes_total,
                                        unsigned long long speed_bps, const char *error,
                                        const char *install_message, const char *final_path_override) {
  return downloads_patch_item_progress_ex(id, status, progress, bytes_done, bytes_total, speed_bps,
                                          error, install_message, final_path_override, -1, NULL,
                                          NULL);
}

/* 从队列挑一个可拉的任务 id；调用方 free(*out_id) */
static int downloads_pick_job(char **out_id, long *out_game_id, char *install_path, size_t ip_n,
                              char *content_base, size_t cb_n, char *folder_hint, size_t fh_n) {
  *out_id = NULL;
  char *doc = load_downloads_doc();
  if (!doc) return -1;
  const char *p = strstr(doc, "\"items\"");
  const char *arr = p ? strchr(p, '[') : NULL;
  if (!arr) {
    free(doc);
    return -1;
  }
  const char *cur = arr;
  while ((cur = strstr(cur, "\"id\"")) != NULL) {
    cur += 4;
    while (*cur && gf_isspace((unsigned char)*cur)) cur++;
    if (*cur != ':') continue;
    cur++;
    while (*cur && gf_isspace((unsigned char)*cur)) cur++;
    if (*cur != '"') continue;
    cur++;
    const char *q = strchr(cur, '"');
    if (!q) break;
    char id[80];
    size_t il = (size_t)(q - cur);
    if (il >= sizeof(id)) il = sizeof(id) - 1;
    memcpy(id, cur, il);
    id[il] = 0;
    const char *is = NULL, *ie = NULL;
    if (downloads_find_item(doc, id, &is, &ie) != 0) {
      cur = q;
      continue;
    }
    char status[32] = "";
    extract_string_field(is, "status", status, sizeof(status));
    /* paused 等用户点继续；downloading 可在边车重启后续传 */
    if (strcmp(status, "queued") != 0 && strcmp(status, "waiting_channel") != 0 &&
        strcmp(status, "downloading") != 0) {
      cur = q;
      continue;
    }
    long gid = 0;
    extract_int_field(is, "game_id", &gid);
    extract_string_field(is, "install_path", install_path, ip_n);
    extract_string_field(is, "content_base", content_base, cb_n);
    if (!content_base[0] && gid > 0) {
      snprintf(content_base, cb_n, "/api/games/%ld/content", gid);
    }
    /* 无 content 通道且无 content_origin：跳过（保持 waiting_channel） */
    if ((!g_content_host[0] && !g_api_host[0]) || !content_base[0]) {
      cur = q;
      continue;
    }
    /* waiting_channel 且无 content/api 通道：无法从 NAS 路径拉，跳过 */
    if (!strcmp(status, "waiting_channel") && !g_content_host[0] && !g_api_host[0]) {
      cur = q;
      continue;
    }
    folder_hint[0] = 0;
    extract_string_field(is, "title", folder_hint, fh_n);
    *out_id = strdup(id);
    *out_game_id = gid;
    free(doc);
    return 0;
  }
  free(doc);
  return 1;
}

/* connect 带超时，避免排队任务卡死在不可达主机上 */
static int socket_connect_timeout(int s, const struct sockaddr *addr, socklen_t alen, int timeout_sec) {
  int flags = fcntl(s, F_GETFL, 0);
  if (flags < 0) return connect(s, addr, alen);
  if (fcntl(s, F_SETFL, flags | O_NONBLOCK) != 0) return connect(s, addr, alen);
  int rc = connect(s, addr, alen);
  if (rc == 0) {
    fcntl(s, F_SETFL, flags);
    return 0;
  }
  if (errno != EINPROGRESS) {
    fcntl(s, F_SETFL, flags);
    return -1;
  }
  fd_set wfds;
  FD_ZERO(&wfds);
  FD_SET(s, &wfds);
  struct timeval tv;
  tv.tv_sec = timeout_sec > 0 ? timeout_sec : 15;
  tv.tv_usec = 0;
  rc = select(s + 1, NULL, &wfds, NULL, &tv);
  fcntl(s, F_SETFL, flags);
  if (rc <= 0) return -1;
  int err = 0;
  socklen_t elen = sizeof(err);
  if (getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &elen) != 0 || err != 0) return -1;
  return 0;
}

/* out_code：可选，写出 HTTP 状态码（连接失败为 0） */
static int session_token(char *out, size_t n);

typedef struct {
  char device_id[80];
  char device_token[128];
  char device_label[128];
} edge_device_t;
static void ensure_device(edge_device_t *dev);

/* License 已绑定时服务端强制校验 device_token；内容清单/文件下载必须带上。 */
static void build_license_device_hdrs(char *out, size_t n) {
  if (!out || n == 0) return;
  out[0] = 0;
  char tok[64] = "";
  edge_device_t dev;
  ensure_device(&dev);
  if (session_token(tok, sizeof(tok))) {
    snprintf(out, n, "x-gamefun-license: %s\r\n", tok);
  }
  if (dev.device_token[0]) {
    size_t used = strlen(out);
    if (used + 40 < n) {
      snprintf(out + used, n - used, "X-GameFun-Device-Token: %s\r\n", dev.device_token);
    }
  }
}

static int http_fetch_to_mem_ex(const char *host, int port, const char *path_qs, char **out,
                                size_t *out_len, int *out_code) {
  if (out_code) *out_code = 0;
  char portbuf[16];
  snprintf(portbuf, sizeof(portbuf), "%d", port);
  struct addrinfo hints, *res = NULL;
  memset(&hints, 0, sizeof(hints));
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_family = AF_UNSPEC;
  if (getaddrinfo(host, portbuf, &hints, &res) != 0 || !res) return -1;
  int s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (s < 0 || socket_connect_timeout(s, res->ai_addr, res->ai_addrlen, 15) != 0) {
    if (s >= 0) close(s);
    freeaddrinfo(res);
    return -1;
  }
  freeaddrinfo(res);
  {
    struct timeval tv;
    tv.tv_sec = 30;
    tv.tv_usec = 0;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  }
  char auth_hdr[320] = "";
  build_license_device_hdrs(auth_hdr, sizeof(auth_hdr));
  char hdr[1400];
  int hn = snprintf(hdr, sizeof(hdr),
                    "GET %s HTTP/1.0\r\nHost: %s:%d\r\nConnection: close\r\n"
                    "x-gamefun-gateway: %s\r\n%s"
                    "User-Agent: Mozilla/5.0 (PlayStation; PlayStation 5) AppleWebKit/605.1.15\r\n"
                    "Accept: */*\r\n\r\n",
                    path_qs, host, port, GAMEFUN_GATEWAY_SECRET, auth_hdr);
  send_raw(s, hdr, (size_t)hn);
  size_t cap = 8192, len = 0;
  char *buf = (char *)malloc(cap);
  if (!buf) {
    close(s);
    return -1;
  }
  for (;;) {
    if (len + 4096 > cap) {
      cap *= 2;
      char *nbuf = (char *)realloc(buf, cap);
      if (!nbuf) {
        free(buf);
        close(s);
        return -1;
      }
      buf = nbuf;
    }
    ssize_t n = read(s, buf + len, 4095);
    if (n <= 0) break;
    len += (size_t)n;
  }
  close(s);
  buf[len] = 0;
  char *hdr_end = strstr(buf, "\r\n\r\n");
  if (!hdr_end) {
    free(buf);
    return -1;
  }
  int code = 0;
  if (!strncmp(buf, "HTTP/", 5)) {
    const char *sp = strchr(buf, ' ');
    if (sp) code = atoi(sp + 1);
  }
  if (out_code) *out_code = code;
  if (code < 200 || code >= 300) {
    free(buf);
    return -1;
  }
  char *body = hdr_end + 4;
  size_t blen = len - (size_t)(body - buf);
  char *outb = (char *)malloc(blen + 1);
  if (!outb) {
    free(buf);
    return -1;
  }
  memcpy(outb, body, blen);
  outb[blen] = 0;
  free(buf);
  *out = outb;
  if (out_len) *out_len = blen;
  return 0;
}

static int http_fetch_to_mem(const char *host, int port, const char *path_qs, char **out,
                             size_t *out_len) {
  return http_fetch_to_mem_ex(host, port, path_qs, out, out_len, NULL);
}

static int http_fetch_bytes_capped(const char *host, int port, const char *path_qs, char **out,
                                   size_t *out_len, size_t max_len) {
  int code = 0;
  char *buf = NULL;
  size_t len = 0;
  if (http_fetch_to_mem_ex(host, port, path_qs, &buf, &len, &code) != 0) return -1;
  if (len > max_len) {
    free(buf);
    return -1;
  }
  *out = buf;
  if (out_len) *out_len = len;
  return 0;
}

static int url_encode_rel(const char *rel, char *out, size_t n) {
  static const char *hex = "0123456789ABCDEF";
  size_t o = 0;
  for (; *rel && o + 4 < n; rel++) {
    unsigned char c = (unsigned char)*rel;
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
        c == '_' || c == '.' || c == '/' || c == '~') {
      out[o++] = (char)c;
    } else {
      out[o++] = '%';
      out[o++] = hex[c >> 4];
      out[o++] = hex[c & 15];
    }
  }
  out[o] = 0;
  return *rel ? -1 : 0;
}

typedef struct {
  const char *job_id;
  unsigned long long base_done;
  unsigned long long total;
  unsigned long long last_report;
  unsigned long long last_speed;
  long long last_report_ms;
} dl_prog_t;

static long long steady_ms(void) {
  struct timeval tv;
  gettimeofday(&tv, NULL);
  return (long long)tv.tv_sec * 1000LL + (long long)tv.tv_usec / 1000LL;
}

static void dl_report(dl_prog_t *st, unsigned long long file_done) {
  /* 先穿插处理 HTTP，才能收到 pause；已暂停则不再盖回 downloading */
  poll_clients_once();
  if (g_dl_pause_flag) return;

  unsigned long long done = st->base_done + file_done;
  long long now_ms = steady_ms();
  unsigned long long since_bytes =
      done > st->last_report ? done - st->last_report : 0ULL;
  long long since_ms = now_ms - st->last_report_ms;
  /* 5MB 或 2s 再落盘，UI 仍靠 1s 轮询；速度用更大窗口更稳 */
  if (done < st->total && since_bytes < DL_PROGRESS_EVERY_BYTES && since_ms < DL_PROGRESS_EVERY_MS)
    return;
  double pct = st->total > 0 ? (100.0 * (double)done / (double)st->total) : 0.0;
  if (pct > 99.9 && done < st->total) pct = 99.9;
  unsigned long long speed = st->last_speed;
  if (since_ms > 0 && since_bytes > 0) {
    speed = (since_bytes * 1000ULL) / (unsigned long long)since_ms;
  }
  downloads_patch_item_progress(st->job_id, "downloading", pct, done, st->total, speed, "",
                                "下载中", NULL);
  st->last_report = done;
  st->last_report_ms = now_ms;
  st->last_speed = speed;
}

static int http_download_file(const char *host, int port, const char *path_qs, const char *out_path,
                              unsigned long long resume_from, dl_prog_t *prog) {
  char portbuf[16];
  snprintf(portbuf, sizeof(portbuf), "%d", port);
  struct addrinfo hints, *res = NULL;
  memset(&hints, 0, sizeof(hints));
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_family = AF_UNSPEC;
  if (getaddrinfo(host, portbuf, &hints, &res) != 0 || !res) return -1;
  int s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (s < 0 || socket_connect_timeout(s, res->ai_addr, res->ai_addrlen, 20) != 0) {
    if (s >= 0) close(s);
    freeaddrinfo(res);
    return -1;
  }
  freeaddrinfo(res);
  {
    struct timeval tv;
    tv.tv_sec = 120;
    tv.tv_usec = 0;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    /* 放大内核接收缓冲，配合 1MiB 用户态读 */
    int rcv = 2 * 1024 * 1024;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));
  }
  /* 下载流量归属 + 已绑定设备校验：License 与 Device-Token 必须一起带 */
  char auth_hdr[320] = "";
  build_license_device_hdrs(auth_hdr, sizeof(auth_hdr));
  char hdr[1800];
  int hn;
  if (resume_from > 0) {
    hn = snprintf(hdr, sizeof(hdr),
                  "GET %s HTTP/1.0\r\nHost: %s:%d\r\nConnection: close\r\n"
                  "x-gamefun-gateway: %s\r\n%s"
                  "User-Agent: Mozilla/5.0 (PlayStation; PlayStation 5) AppleWebKit/605.1.15\r\n"
                  "Accept: */*\r\nRange: bytes=%llu-\r\n\r\n",
                  path_qs, host, port, GAMEFUN_GATEWAY_SECRET, auth_hdr, resume_from);
  } else {
    hn = snprintf(hdr, sizeof(hdr),
                  "GET %s HTTP/1.0\r\nHost: %s:%d\r\nConnection: close\r\n"
                  "x-gamefun-gateway: %s\r\n%s"
                  "User-Agent: Mozilla/5.0 (PlayStation; PlayStation 5) AppleWebKit/605.1.15\r\n"
                  "Accept: */*\r\n\r\n",
                  path_qs, host, port, GAMEFUN_GATEWAY_SECRET, auth_hdr);
  }
  send_raw(s, hdr, (size_t)hn);

  /* 读响应头 */
  char hbuf[4096];
  size_t hlen = 0;
  while (hlen + 1 < sizeof(hbuf)) {
    ssize_t n = read(s, hbuf + hlen, 1);
    if (n <= 0) {
      close(s);
      return -1;
    }
    hlen += (size_t)n;
    hbuf[hlen] = 0;
    if (hlen >= 4 && strstr(hbuf, "\r\n\r\n")) break;
  }
  int code = 0;
  if (!strncmp(hbuf, "HTTP/", 5)) {
    const char *sp = strchr(hbuf, ' ');
    if (sp) code = atoi(sp + 1);
  }
  if (code == 403) {
    close(s);
    return -3; /* 服务端限流拒绝（License 被限制下载） */
  }
  if (!(code == 200 || code == 206)) {
    close(s);
    return -1;
  }
  char *hdr_end = strstr(hbuf, "\r\n\r\n");
  size_t pre_body = hdr_end ? (size_t)(hdr_end + 4 - hbuf) : hlen;
  size_t already = hlen - pre_body;

  int flags = O_WRONLY | O_CREAT | ((code == 206 || resume_from > 0) ? O_APPEND : O_TRUNC);
  int fd = open(out_path, flags, 0644);
  if (fd < 0) {
    close(s);
    return -1;
  }
  unsigned long long written = resume_from;
  if (already > 0) {
    if (write(fd, hbuf + pre_body, already) != (ssize_t)already) {
      close(fd);
      close(s);
      return -1;
    }
    written += already;
    if (prog) dl_report(prog, written - prog->base_done);
  }
  char *buf = (char *)malloc(DL_RECV_BUF);
  if (!buf) {
    close(fd);
    close(s);
    return -1;
  }
  for (;;) {
    /* 每 1MiB 读穿插一次 HTTP；块变大后暂停/取消延迟仍约一块以内 */
    poll_clients_once();
    if (g_dl_pause_flag) {
      free(buf);
      close(fd);
      close(s);
      return -2; /* paused / cancelled */
    }
    ssize_t n = read(s, buf, DL_RECV_BUF);
    if (n < 0) {
      free(buf);
      close(fd);
      close(s);
      return -1;
    }
    if (n == 0) break;
    if (write(fd, buf, (size_t)n) != n) {
      free(buf);
      close(fd);
      close(s);
      return -1;
    }
    written += (unsigned long long)n;
    if (prog) dl_report(prog, written - prog->base_done);
  }
  free(buf);
  close(fd);
  close(s);
  return 0;
}

/* ---------- 下载完成后的本机安装动作（多 .pkg → Pkgmanager:8844 / ShadowMount+；否则 ShadowMount 扫描） ---------- */

/* 定义在后文；安装阶段优先用 HTTP 通知 ShadowMountPlus 扫描 */
static char *shadowmount_json_post(const char *api_path, const char *req_body, int *out_status);

#define GF_MAX_PKGS 64

typedef struct {
  char path[PATH_MAX_LEN];
  unsigned long long size;
} gf_pkg_entry_t;

/* 递归收集目录下全部 .pkg（上限 GF_MAX_PKGS） */
static void collect_pkgs_under(const char *dir, gf_pkg_entry_t *out, int *n) {
  if (!dir || !dir[0] || !out || !n || *n >= GF_MAX_PKGS) return;
  DIR *d = opendir(dir);
  if (!d) return;
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL && *n < GF_MAX_PKGS) {
    if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
    char child[PATH_MAX_LEN];
    if (snprintf(child, sizeof(child), "%s/%s", dir, ent->d_name) >= (int)sizeof(child)) continue;
    struct stat st;
    if (stat(child, &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) {
      collect_pkgs_under(child, out, n);
      continue;
    }
    if (!S_ISREG(st.st_mode)) continue;
    size_t len = strlen(ent->d_name);
    if (len < 4) continue;
    const char *ext = ent->d_name + len - 4;
    if (ext[0] != '.' ||
        (ext[1] != 'p' && ext[1] != 'P') ||
        (ext[2] != 'k' && ext[2] != 'K') ||
        (ext[3] != 'g' && ext[3] != 'G'))
      continue;
    snprintf(out[*n].path, sizeof(out[*n].path), "%s", child);
    out[*n].size = (unsigned long long)st.st_size;
    (*n)++;
  }
  closedir(d);
}

/* 按体积降序：主包通常最大，先装主包再装补丁/DLC */
static void sort_pkgs_by_size_desc(gf_pkg_entry_t *pkgs, int n) {
  for (int i = 0; i < n; i++) {
    for (int j = i + 1; j < n; j++) {
      if (pkgs[j].size > pkgs[i].size) {
        gf_pkg_entry_t tmp = pkgs[i];
        pkgs[i] = pkgs[j];
        pkgs[j] = tmp;
      }
    }
  }
}

/* 从 JSON 文本粗取布尔："key":true / false（找不到返回 -1） */
static int json_bool_field(const char *json, const char *key) {
  char needle[96];
  const char *p;
  if (!json || !key || !key[0]) return -1;
  if (snprintf(needle, sizeof(needle), "\"%s\"", key) >= (int)sizeof(needle)) return -1;
  p = strstr(json, needle);
  if (!p) return -1;
  p = strchr(p + strlen(needle), ':');
  if (!p) return -1;
  p++;
  while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
  if (!strncmp(p, "true", 4)) return 1;
  if (!strncmp(p, "false", 5)) return 0;
  return -1;
}

static void wfm_delete_paths(const char *path);

/* 删除已安装成功的 PKG 源（ShadowMount /sources/delete，失败再 unlink / WFM） */
static void delete_pkg_source_after_install(const char *pkg_path) {
  char req[PATH_MAX_LEN + 64];
  int http_status = 0;
  char *body;
  if (!pkg_path || !pkg_path[0]) return;
  if (snprintf(req, sizeof(req), "{\"path\":\"%s\",\"confirm\":true}", pkg_path) >= (int)sizeof(req))
    return;
  body = shadowmount_json_post("/api/v1/sources/delete", req, &http_status);
  if (body) {
    /* 若是异步删除，短等一阵，期间继续处理 HTTP */
    time_t deadline = time(NULL) + 90;
    while (time(NULL) < deadline) {
      int active = json_bool_field(body, "active");
      if (active != 1) break;
      free(body);
      body = shadowmount_json_post("/api/v1/games/storage/status", "{}", &http_status);
      if (!body) break;
      poll_clients_once();
      {
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 400000;
        select(0, NULL, NULL, NULL, &tv);
      }
    }
    free(body);
  }
  /* 兜底本机删除：.pkg 与可能空的父套层目录（如 /mnt/ext1/PPSA01474-f） */
  unlink(pkg_path);
  /* /mnt/ext1 上 ShadowMount sources/delete 常被拒；unlink 失败时走 WFM :8888 */
  if (access(pkg_path, F_OK) == 0) wfm_delete_paths(pkg_path);
  {
    char parent[PATH_MAX_LEN];
    const char *slash = strrchr(pkg_path, '/');
    size_t plen;
    if (!slash || slash == pkg_path) return;
    plen = (size_t)(slash - pkg_path);
    if (plen >= sizeof(parent)) return;
    memcpy(parent, pkg_path, plen);
    parent[plen] = 0;
    /* 仅清理 TitleID-x 形态的套层，避免误删 /mnt/ext1 */
    {
      const char *base = strrchr(parent, '/');
      const char *leaf = base ? base + 1 : parent;
      size_t ln = strlen(leaf);
      if (ln >= 10 && !strncmp(leaf, "PPSA", 4) && leaf[ln - 2] == '-' &&
          ((leaf[ln - 1] >= 'a' && leaf[ln - 1] <= 'z') ||
           (leaf[ln - 1] >= 'A' && leaf[ln - 1] <= 'Z'))) {
        DIR *d = opendir(parent);
        int empty = 1;
        if (d) {
          struct dirent *ent;
          while ((ent = readdir(d)) != NULL) {
            if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..") ||
                !strcmp(ent->d_name, "@eaDir"))
              continue;
            empty = 0;
            break;
          }
          closedir(d);
        }
        if (empty) rmdir(parent);
        else if (access(parent, F_OK) == 0) wfm_delete_paths(parent);
      }
    }
  }
}

/* WFM Web File Manager：POST /api/delete paths=...（本机 127.0.0.1:8888） */
static void wfm_delete_paths(const char *path) {
  char form[PATH_MAX_LEN + 32];
  struct addrinfo hints, *res = NULL;
  int s = -1;
  if (!path || !path[0]) return;
  if (snprintf(form, sizeof(form), "paths=%s", path) >= (int)sizeof(form)) return;
  memset(&hints, 0, sizeof(hints));
  hints.ai_socktype = SOCK_STREAM;
  if (getaddrinfo("127.0.0.1", "8888", &hints, &res) != 0 || !res) return;
  s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (s >= 0 && connect(s, res->ai_addr, res->ai_addrlen) == 0) {
    char hdr[256];
    int hn = snprintf(hdr, sizeof(hdr),
                      "POST /api/delete HTTP/1.0\r\nHost: 127.0.0.1:8888\r\n"
                      "Content-Type: application/x-www-form-urlencoded\r\n"
                      "Content-Length: %zu\r\nConnection: close\r\n\r\n",
                      strlen(form));
    if (hn > 0 && (size_t)hn < sizeof(hdr)) {
      char sink[512];
      send_raw(s, hdr, (size_t)hn);
      send_raw(s, form, strlen(form));
      while (read(s, sink, sizeof(sink)) > 0) {
      }
    }
  }
  if (s >= 0) close(s);
  freeaddrinfo(res);
  {
    time_t until = time(NULL) + 8;
    while (time(NULL) < until && access(path, F_OK) == 0) {
      poll_clients_once();
      struct timeval tv;
      tv.tv_sec = 0;
      tv.tv_usec = 400000;
      select(0, NULL, NULL, NULL, &tv);
    }
  }
}

/* ShadowMountPlus /api/v1/packages/install：优先路径（与插件安装队列同源）。
 * 返回 1 成功，0 失败/不可达。成功时会尽量删除源 PKG。 */
static int run_shadowmount_pkg_install(const char *pkg_path, char *msg, size_t msg_n) {
  char req[PATH_MAX_LEN + 32];
  int http_status = 0;
  char *body;
  time_t deadline;
  char state[64] = "";
  int active = 1;
  if (!pkg_path || !pkg_path[0]) {
    snprintf(msg, msg_n, "下载完成；PKG 路径为空");
    return 0;
  }
  if (snprintf(req, sizeof(req), "{\"path\":\"%s\"}", pkg_path) >= (int)sizeof(req)) {
    snprintf(msg, msg_n, "下载完成；PKG 路径过长");
    return 0;
  }
  body = shadowmount_json_post("/api/v1/packages/install", req, &http_status);
  if (!body || http_status <= 0 || http_status >= 400) {
    free(body);
    snprintf(msg, msg_n, "ShadowMount+ packages/install 不可用（HTTP %d）", http_status);
    return 0;
  }
  /* 已接单：轮询 storage/status，最长约 2 小时，期间继续服务 HTTP */
  free(body);
  deadline = time(NULL) + 7200;
  while (time(NULL) < deadline) {
    poll_clients_once();
    {
      struct timeval tv;
      tv.tv_sec = 0;
      tv.tv_usec = 500000;
      select(0, NULL, NULL, NULL, &tv);
    }
    body = shadowmount_json_post("/api/v1/games/storage/status", "{}", &http_status);
    if (!body) continue;
    active = json_bool_field(body, "active");
    state[0] = 0;
    extract_string_field(body, "state", state, sizeof(state));
    if (active == 0) {
      int failed = (!strcmp(state, "failed") || !strcmp(state, "cancelled") ||
                    !strcmp(state, "canceled"));
      char err[160] = "";
      extract_string_field(body, "result_error", err, sizeof(err));
      free(body);
      if (failed) {
        snprintf(msg, msg_n, "ShadowMount+ 安装失败：%s", err[0] ? err : state);
        return 0;
      }
      delete_pkg_source_after_install(pkg_path);
      snprintf(msg, msg_n, "PKG 已通过 ShadowMount+ 安装并清理源文件：%s", pkg_path);
      return 1;
    }
    free(body);
  }
  snprintf(msg, msg_n, "ShadowMount+ 安装超时：%s", pkg_path);
  return 0;
}

#ifndef PKGMANAGER_API_HOST
#define PKGMANAGER_API_HOST "127.0.0.1"
#endif
#ifndef PKGMANAGER_API_PORT
#define PKGMANAGER_API_PORT 8844
#endif

/* Pkgmanager 插件 HTTP（默认 127.0.0.1:8844）；method 为 GET/POST */
static char *pkgmanager_http(const char *method, const char *api_path, const char *req_body,
                             int *out_status) {
  if (out_status) *out_status = 0;
  char portbuf[16];
  snprintf(portbuf, sizeof(portbuf), "%d", PKGMANAGER_API_PORT);
  struct addrinfo hints, *res = NULL;
  memset(&hints, 0, sizeof(hints));
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_family = AF_UNSPEC;
  if (getaddrinfo(PKGMANAGER_API_HOST, portbuf, &hints, &res) != 0 || !res) return NULL;
  int s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (s < 0) {
    freeaddrinfo(res);
    return NULL;
  }
  {
    struct timeval tv;
    tv.tv_sec = 8;
    tv.tv_usec = 0;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  }
  if (connect(s, res->ai_addr, res->ai_addrlen) != 0) {
    close(s);
    freeaddrinfo(res);
    return NULL;
  }
  freeaddrinfo(res);

  size_t body_len = req_body ? strlen(req_body) : 0;
  char hdr[512];
  int hn;
  if (body_len) {
    hn = snprintf(hdr, sizeof(hdr),
                  "%s %s HTTP/1.0\r\nHost: %s:%d\r\nConnection: close\r\n"
                  "Accept: application/json\r\nContent-Type: application/json\r\n"
                  "Content-Length: %zu\r\n\r\n",
                  method && method[0] ? method : "POST", api_path, PKGMANAGER_API_HOST,
                  PKGMANAGER_API_PORT, body_len);
  } else {
    hn = snprintf(hdr, sizeof(hdr),
                  "%s %s HTTP/1.0\r\nHost: %s:%d\r\nConnection: close\r\n"
                  "Accept: application/json\r\n\r\n",
                  method && method[0] ? method : "GET", api_path, PKGMANAGER_API_HOST,
                  PKGMANAGER_API_PORT);
  }
  if (hn <= 0 || (size_t)hn >= sizeof(hdr)) {
    close(s);
    return NULL;
  }
  send_raw(s, hdr, (size_t)hn);
  if (body_len) send_raw(s, req_body, body_len);

  size_t cap = 256 * 1024, len = 0;
  char *buf = (char *)malloc(cap);
  if (!buf) {
    close(s);
    return NULL;
  }
  for (;;) {
    if (len + 8192 > cap) {
      size_t ncap = cap * 2;
      if (ncap > 8 * 1024 * 1024) break;
      char *nbuf = (char *)realloc(buf, ncap);
      if (!nbuf) break;
      buf = nbuf;
      cap = ncap;
    }
    ssize_t n = read(s, buf + len, cap - len - 1);
    if (n <= 0) break;
    len += (size_t)n;
  }
  close(s);
  buf[len] = 0;
  if (out_status) {
    if (!strncmp(buf, "HTTP/", 5)) {
      const char *sp = strchr(buf, ' ');
      if (sp) *out_status = atoi(sp + 1);
    }
  }
  char *body = strstr(buf, "\r\n\r\n");
  if (body) {
    body += 4;
    size_t blen = strlen(body);
    char *out = (char *)malloc(blen + 1);
    if (out) {
      memcpy(out, body, blen + 1);
      free(buf);
      return out;
    }
  }
  free(buf);
  return NULL;
}

/* 从队列 JSON 里找指定 id 的 "state":"..." */
static int pkgmanager_job_state(const char *json, int job_id, char *state, size_t state_n, char *err,
                                size_t err_n) {
  char id_needle[48];
  const char *p;
  if (state && state_n) state[0] = 0;
  if (err && err_n) err[0] = 0;
  if (!json || job_id <= 0) return 0;
  snprintf(id_needle, sizeof(id_needle), "\"id\":%d", job_id);
  p = strstr(json, id_needle);
  if (!p) {
    snprintf(id_needle, sizeof(id_needle), "\"id\": %d", job_id);
    p = strstr(json, id_needle);
  }
  if (!p) return 0;
  if (state && state_n) extract_string_field(p, "state", state, state_n);
  if (err && err_n) extract_string_field(p, "error", err, err_n);
  return 1;
}

/* Pkgmanager 插件 :8844 — POST /api/queue 后轮询 GET /api/queue */
static int run_pkgmanager_plugin_install(const char *pkg_path, char *msg, size_t msg_n) {
  char req[PATH_MAX_LEN + 192];
  char title_id[16] = "";
  int http_status = 0;
  char *body;
  time_t deadline;
  int job_id = 0;
  const char *base;
  if (!pkg_path || !pkg_path[0]) {
    snprintf(msg, msg_n, "下载完成；PKG 路径为空");
    return 0;
  }
  /* 探测插件是否在线 */
  body = pkgmanager_http("GET", "/api/version", NULL, &http_status);
  if (!body || http_status <= 0 || http_status >= 400) {
    free(body);
    snprintf(msg, msg_n, "Pkgmanager 插件不可用（:8844 HTTP %d）", http_status);
    return 0;
  }
  free(body);

  base = strrchr(pkg_path, '/');
  base = base ? base + 1 : pkg_path;
  if (!strncmp(base, "PPSA", 4) || !strncmp(base, "ppsa", 4)) {
    size_t i = 0;
    while (i < sizeof(title_id) - 1 && base[i] && base[i] != '-' && base[i] != '.') {
      char c = base[i];
      if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
      title_id[i++] = c;
    }
    title_id[i] = 0;
  }

  if (snprintf(req, sizeof(req),
               "{\"jobs\":[{\"path\":\"%s\",\"title_id\":\"%s\",\"title_name\":\"\","
               "\"content_id\":\"\",\"kind\":\"base\",\"version\":\"\",\"total_bytes\":0}]}",
               pkg_path, title_id) >= (int)sizeof(req)) {
    snprintf(msg, msg_n, "下载完成；PKG 路径过长");
    return 0;
  }
  body = pkgmanager_http("POST", "/api/queue", req, &http_status);
  if (!body || http_status <= 0 || http_status >= 400) {
    free(body);
    snprintf(msg, msg_n, "Pkgmanager /api/queue 不可用（HTTP %d）", http_status);
    return 0;
  }
  if (strstr(body, "\"success\":false")) {
    char err[160] = "";
    extract_string_field(body, "error", err, sizeof(err));
    free(body);
    snprintf(msg, msg_n, "Pkgmanager 入队失败：%s", err[0] ? err : "unknown");
    return 0;
  }
  {
    const char *ids = strstr(body, "\"ids\"");
    const char *br = ids ? strchr(ids, '[') : NULL;
    if (br) job_id = atoi(br + 1);
  }
  free(body);
  if (job_id <= 0) {
    snprintf(msg, msg_n, "Pkgmanager 入队未返回 job id");
    return 0;
  }

  deadline = time(NULL) + 7200;
  while (time(NULL) < deadline) {
    char state[64] = "";
    char err[160] = "";
    poll_clients_once();
    {
      struct timeval tv;
      tv.tv_sec = 0;
      tv.tv_usec = 500000;
      select(0, NULL, NULL, NULL, &tv);
    }
    body = pkgmanager_http("GET", "/api/queue", NULL, &http_status);
    if (!body) continue;
    if (!pkgmanager_job_state(body, job_id, state, sizeof(state), err, sizeof(err))) {
      free(body);
      continue;
    }
    free(body);
    if (!strcmp(state, "completed") || !strcmp(state, "submitted")) {
      delete_pkg_source_after_install(pkg_path);
      snprintf(msg, msg_n, "PKG 已通过 Pkgmanager(:8844) 安装并清理源文件：%s", pkg_path);
      return 1;
    }
    if (!strcmp(state, "failed") || !strcmp(state, "blocked") || !strcmp(state, "canceled") ||
        !strcmp(state, "cancelled") || !strcmp(state, "aborted")) {
      snprintf(msg, msg_n, "Pkgmanager 安装失败：%s", err[0] ? err : state);
      return 0;
    }
  }
  snprintf(msg, msg_n, "Pkgmanager 安装超时：%s", pkg_path);
  return 0;
}

/* PKG 安装：优先 Pkgmanager 插件 :8844，其次 ShadowMount+ packages/install。
 * 返回 1 表示已成功，0 表示失败/未找到（msg 会给出原因）。 */
static int run_pkgmanager_install(const char *pkg_path, char *msg, size_t msg_n) {
  char plugin_msg[320] = "";
  char sm_msg[320] = "";

  if (run_pkgmanager_plugin_install(pkg_path, plugin_msg, sizeof(plugin_msg))) {
    snprintf(msg, msg_n, "%s", plugin_msg);
    return 1;
  }
  /* 插件已接单但失败（非「不可用」）→ 不再盲装 */
  if (plugin_msg[0] && !strstr(plugin_msg, "不可用") && !strstr(plugin_msg, "入队未返回")) {
    snprintf(msg, msg_n, "%s", plugin_msg);
    return 0;
  }

  if (run_shadowmount_pkg_install(pkg_path, sm_msg, sizeof(sm_msg))) {
    snprintf(msg, msg_n, "%s", sm_msg);
    return 1;
  }
  if (sm_msg[0] && !strstr(sm_msg, "不可用")) {
    snprintf(msg, msg_n, "%s", sm_msg);
    return 0;
  }

  snprintf(msg, msg_n, "下载完成；%s；%s：%s",
           plugin_msg[0] ? plugin_msg : "Pkgmanager(:8844) 不可用",
           sm_msg[0] ? sm_msg : "ShadowMount+ 不可用", pkg_path);
  return 0;
}

/* ShadowMount / ShadowMountPlus：优先 HTTP 扫描，再回退二进制重启 */
static int restart_shadowmount(char *msg, size_t msg_n) {
  /* 1) ShadowMountPlus 本机 API（用户已装插件时通常只走这条） */
  {
    int http_status = 0;
    char *body = shadowmount_json_post("/api/v1/scan", "{\"force\":true}", &http_status);
    if (body && http_status > 0 && http_status < 400) {
      int queued = strstr(body, "\"scan_queued\":true") != NULL ||
                   strstr(body, "\"queued\":true") != NULL ||
                   strstr(body, "\"status\":0") != NULL;
      free(body);
      if (queued || http_status == 200) {
        snprintf(msg, msg_n,
                 "exFAT 目录已就位；已通知 ShadowMountPlus 重新扫描（:10101），稍后可在插件中打开游戏");
        return 1;
      }
    } else {
      free(body);
    }
  }

  /* 2) 旧版 ShadowMount / Plus 脚本或二进制 */
  static const char *candidates[] = {
      "/data/homebrew/ShadowMountPlus/restart.sh",
      "/data/homebrew/ShadowMount/restart.sh",
      "/user/data/homebrew/ShadowMountPlus/restart.sh",
      "/user/data/homebrew/ShadowMount/restart.sh",
      "/data/homebrew/ShadowMountPlus/ShadowMountPlus",
      "/data/homebrew/ShadowMount/ShadowMount",
      "/user/data/homebrew/ShadowMountPlus/ShadowMountPlus",
      "/user/data/homebrew/ShadowMount/ShadowMount",
  };
  const char *target = NULL;
  int is_script = 0;
  for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
    struct stat st;
    if (stat(candidates[i], &st) == 0 && S_ISREG(st.st_mode)) {
      target = candidates[i];
      is_script = strstr(candidates[i], ".sh") != NULL;
      break;
    }
  }
  if (!target) {
    /* API 与二进制都找不到：游戏文件仍已落盘，勿误导成安装失败 */
    snprintf(msg, msg_n,
             "exFAT 目录已就位；ShadowMountPlus 未响应扫描接口。请在插件里点刷新/扫描，或手动打开游戏");
    return 0;
  }
  /* Prospero 无 execl，统一用 execv */
  pid_t pid = fork();
  if (pid == 0) {
    char log_path[PATH_MAX_LEN];
    join_path(log_path, sizeof(log_path), g_data, "shadowmount.log");
    int fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) {
      dup2(fd, 1);
      dup2(fd, 2);
      close(fd);
    }
    if (is_script) {
      char *argv[] = {(char *)"sh", (char *)target, NULL};
      execv("/bin/sh", argv);
      /* 无 /bin/sh 时直接 exec 脚本本身（需可执行） */
      char *argv2[] = {(char *)target, NULL};
      execv(target, argv2);
    } else {
      char *argv[] = {(char *)target, NULL};
      execv(target, argv);
    }
    _exit(127);
  }
  if (pid < 0) {
    snprintf(msg, msg_n, "exFAT 目录已就位；ShadowMount 进程拉起失败，请在插件中手动扫描");
    return 0;
  }
  int status = 0;
  time_t deadline = time(NULL) + 30;
  for (;;) {
    pid_t r = waitpid(pid, &status, WNOHANG);
    if (r == pid) break;
    if (r < 0) break;
    if (time(NULL) >= deadline) {
      kill(pid, SIGKILL);
      waitpid(pid, &status, 0);
      break;
    }
    poll_clients_once();
    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 100000;
    select(0, NULL, NULL, NULL, &tv);
  }
  snprintf(msg, msg_n, "exFAT 目录已就位，已尝试重启 ShadowMount（%s）", target);
  return 1;
}

static int run_one_content_download(const char *job_id, long game_id, const char *install_path,
                                    const char *content_base) {
  char host[128];
  int port = 0;
  if (content_host_port(host, sizeof(host), &port) != 0) {
    downloads_patch_item_progress(job_id, "failed", 0, 0, 0, 0, "no_content_channel",
                                  "未配置内容通道（api_origin / content_origin）", NULL);
    return -1;
  }

  char manifest_path[400];
  snprintf(manifest_path, sizeof(manifest_path), "%s/manifest", content_base);
  char *manifest = NULL;
  int http_code = 0;
  if (http_fetch_to_mem_ex(host, port, manifest_path, &manifest, NULL, &http_code) != 0 ||
      !manifest) {
    /* content_origin（常直连 Flask:31019）失败时，回退到 api_origin（proxy:31021） */
    int same_api = g_api_host[0] && !strcmp(host, g_api_host) && port == g_api_port;
    if (!same_api && g_api_host[0] && g_api_port > 0) {
      http_code = 0;
      if (http_fetch_to_mem_ex(g_api_host, g_api_port, manifest_path, &manifest, NULL, &http_code) ==
              0 &&
          manifest) {
        /* 回退成功：后续 file 下载也改走 api */
        strncpy(host, g_api_host, sizeof(host) - 1);
        host[sizeof(host) - 1] = 0;
        port = g_api_port;
      }
    }
  }
  if (!manifest) {
    char err_msg[160];
    if (http_code == 404) {
      snprintf(err_msg, sizeof(err_msg), "内容清单不存在（NAS 上找不到该游戏文件）");
    } else if (http_code == 403) {
      snprintf(err_msg, sizeof(err_msg),
               "无法获取内容清单(HTTP 403：设备未授权，请重新登录绑定本机)");
    } else if (http_code == 502 || http_code == 503) {
      snprintf(err_msg, sizeof(err_msg), "内容服务不可用(%d)，请检查 NAS 后端 Flask 是否在运行",
               http_code);
    } else if (http_code > 0) {
      snprintf(err_msg, sizeof(err_msg), "无法获取内容清单(HTTP %d)", http_code);
    } else {
      snprintf(err_msg, sizeof(err_msg), "无法获取内容清单（连接失败：%s:%d）", host, port);
    }
    downloads_patch_item_progress(job_id, "failed", 0, 0, 0, 0, "manifest_fetch_failed", err_msg,
                                  NULL);
    return -1;
  }

  unsigned long long total = 0;
  {
    const char *tb = strstr(manifest, "\"total_bytes\"");
    if (tb) {
      tb = strchr(tb, ':');
      if (tb) total = strtoull(tb + 1, NULL, 10);
    }
  }
  /* 落盘盘符：exFAT/文件夹游戏优先 ShadowMount 根；PKG/FPKG 写到用户所选盘。
     content_layout（后端）：
       image  → .exfat/.ffpkg 平铺到盘根
       folder → eboot+sce_sys 整目录落到盘根/<folder>/
       pkg    → 套层下载后 PKGMANAGER */
  char pkg_format[32] = "";
  {
    const char *pf = strstr(manifest, "\"package_format\"");
    if (pf) extract_string_field(pf, "package_format", pkg_format, sizeof(pkg_format));
  }
  char content_layout[24] = "";
  {
    const char *cl = strstr(manifest, "\"content_layout\"");
    if (cl) extract_string_field(cl, "content_layout", content_layout, sizeof(content_layout));
  }
  int root_is_dir = extract_bool_field(manifest, "root_is_dir");
  int is_folder_game = 0;
  int is_image_game = 0;
  int is_pkg_game = 0;
  {
    char lowered[24];
    size_t li = 0;
    for (const char *p = content_layout; *p && li + 1 < sizeof(lowered); p++) {
      lowered[li++] = (*p >= 'A' && *p <= 'Z') ? (char)(*p + 32) : *p;
    }
    lowered[li] = 0;
    if (!strcmp(lowered, "folder"))
      is_folder_game = 1;
    else if (!strcmp(lowered, "image"))
      is_image_game = 1;
    else if (!strcmp(lowered, "pkg"))
      is_pkg_game = 1;
  }
  /* 旧后端无 content_layout 时回退探测 */
  if (!content_layout[0]) {
    if (manifest_has_top_image_container(manifest))
      is_image_game = 1;
    else if (manifest_is_folder_game(manifest))
      is_folder_game = 1;
  }
  int prefer_exfat_disk = 0;
  {
    char lowered[32];
    size_t li = 0;
    for (const char *p = pkg_format; *p && li + 1 < sizeof(lowered); p++) {
      lowered[li++] = (*p >= 'A' && *p <= 'Z') ? (char)(*p + 32) : *p;
    }
    lowered[li] = 0;
    if (is_folder_game || is_image_game || strstr(lowered, "exfat")) {
      prefer_exfat_disk = 1;
    } else if (is_pkg_game || strstr(lowered, "pkg")) {
      prefer_exfat_disk = 0;
    } else {
      prefer_exfat_disk = root_is_dir ? 1 : 0;
    }
  }

  char folder[200] = "";
  {
    const char *fo = strstr(manifest, "\"folder\"");
    if (fo) extract_string_field(fo, "folder", folder, sizeof(folder));
  }
  if (!folder[0] || !strcmp(folder, "/") || strstr(folder, "..")) {
    snprintf(folder, sizeof(folder), "game-%ld", game_id);
  }

  char dest_root[PATH_MAX_LEN];
  snprintf(dest_root, sizeof(dest_root), "%s", install_path && install_path[0] ? install_path : "/mnt/ext1");
  if (prefer_exfat_disk) {
    const char *exfat_root = "/mnt/usb0/exFAT";
    struct stat exst;
    if (stat(exfat_root, &exst) == 0 && S_ISDIR(exst.st_mode)) {
      snprintf(dest_root, sizeof(dest_root), "%s", exfat_root);
    } else {
      downloads_patch_item_progress(job_id, "downloading", 0.01, 0, total, 0, "",
                                    "exFAT 未挂载，目录将落到所选盘（ShadowMount 可能无法识别）",
                                    dest_root);
    }
  }

  /* game_root = 落盘基准目录。
     image：files[].path 直接相对 dest_root 平铺（ext1/PPSA.exfat）
     folder：整目录落到 dest_root/<folder>/（ext1/PPSA24152-e/eboot.bin）
     pkg：套层 dest_root/<folder>/ */
  char game_root[PATH_MAX_LEN];
  int flat_layout = 0; /* 1 = files[].path 直接相对 dest_root 平铺 */
  if (is_folder_game) {
    flat_layout = 0;
  } else if (is_image_game ||
             ((prefer_exfat_disk || root_is_dir) && manifest_has_top_image_container(manifest))) {
    flat_layout = 1;
  }
  if (flat_layout) {
    snprintf(game_root, sizeof(game_root), "%s", dest_root);
  } else {
    snprintf(game_root, sizeof(game_root), "%s/%s", dest_root, folder);
  }
  if (strcmp(game_root, dest_root) == 0 && !flat_layout) {
    free(manifest);
    downloads_patch_item_progress(job_id, "failed", 0, 0, 0, 0, "bad_dest", "目标目录无效", NULL);
    return -1;
  }

  /* 重装清理：目录游戏清各文件的单文件平铺残留；套层布局清整个旧目录 */
  {
    char *doc = load_downloads_doc();
    if (doc) {
      const char *is = NULL, *ie = NULL;
      if (downloads_find_item(doc, job_id, &is, &ie) == 0 && extract_bool_field(is, "was_installed")) {
        if (flat_layout) {
          /* 先按清单删平铺文件/子目录，再兜底删 NAS 目录名那一层（清旧版本残留） */
          const char *fp2 = strstr(manifest, "\"files\"");
          const char *fa2 = fp2 ? strchr(fp2, '[') : NULL;
          const char *pp = fa2;
          while (pp && (pp = strstr(pp, "\"path\"")) != NULL) {
            char rel2[512] = "";
            extract_string_field(pp, "path", rel2, sizeof(rel2));
            pp += 6;
            if (!rel2[0] || strstr(rel2, "..")) continue;
            char old[PATH_MAX_LEN];
            if (snprintf(old, sizeof(old), "%s/%s", dest_root, rel2) < (int)sizeof(old)) {
              struct stat ost;
              if (stat(old, &ost) == 0) {
                if (S_ISDIR(ost.st_mode)) remove_tree(old);
                else unlink(old);
              }
            }
          }
          char old_root[PATH_MAX_LEN];
          if (snprintf(old_root, sizeof(old_root), "%s/%s", dest_root, folder) < (int)sizeof(old_root))
            remove_tree(old_root);
        } else {
          remove_tree(game_root);
        }
      }
      free(doc);
    }
  }
  ensure_dir_recursive(flat_layout ? dest_root : game_root);

  downloads_patch_item_progress(job_id, "downloading", 0.01, 0, total, 0, "", "开始下载",
                                flat_layout ? dest_root : game_root);

  /* 粗解析 files 数组：每个 {"path":"...","size":N} — 清单里有多少就下多少 */
  const char *files = strstr(manifest, "\"files\"");
  const char *farr = files ? strchr(files, '[') : NULL;
  if (!farr) {
    free(manifest);
    downloads_patch_item_progress(job_id, "failed", 0, 0, 0, 0, "manifest_empty", "内容清单为空",
                                  NULL);
    return -1;
  }
  unsigned long long done = 0;
  const char *fp = farr;
  int file_count = 0;
  while ((fp = strstr(fp, "\"path\"")) != NULL) {
    /* 文件间隙也能响应暂停 */
    poll_clients_once();
    if (g_dl_pause_flag) {
      free(manifest);
      downloads_patch_item_progress(job_id, "paused",
                                    total > 0 ? (100.0 * (double)done / (double)total) : 0, done,
                                    total, 0, "", "已暂停", NULL);
      return 1;
    }
    char rel[512] = "";
    long fsize = 0;
    extract_string_field(fp, "path", rel, sizeof(rel));
    extract_int_field(fp, "size", &fsize);
    fp += 6;
    if (!rel[0] || strstr(rel, "..")) continue;
    file_count++;

    char enc[1024];
    if (url_encode_rel(rel, enc, sizeof(enc)) != 0) continue;
    char qs[1400];
    snprintf(qs, sizeof(qs), "%s/file?rel=%s", content_base, enc);

    /* 平铺布局：文件相对 dest_root；套层布局：保留 NAS 相对层级 game_root/rel */
    char out_path[PATH_MAX_LEN];
    const char *base_dir = flat_layout ? dest_root : game_root;
    if (snprintf(out_path, sizeof(out_path), "%s/%s", base_dir, rel) >= (int)sizeof(out_path))
      continue;
    {
      char dir_part[PATH_MAX_LEN];
      snprintf(dir_part, sizeof(dir_part), "%s", out_path);
      char *slash = strrchr(dir_part, '/');
      if (slash) {
        *slash = 0;
        ensure_dir_recursive(dir_part);
      }
    }
    if (out_path[0] != '/') continue;

    unsigned long long resume = 0;
    struct stat st;
    if (stat(out_path, &st) == 0 && (unsigned long long)st.st_size > 0) {
      if (fsize > 0 && (unsigned long long)st.st_size >= (unsigned long long)fsize) {
        done += (unsigned long long)fsize;
        continue;
      }
      resume = (unsigned long long)st.st_size;
    }

    dl_prog_t prog;
    prog.job_id = job_id;
    prog.base_done = done;
    prog.total = total > 0 ? total : (unsigned long long)(fsize > 0 ? fsize : 0);
    prog.last_report = done + resume;
    prog.last_speed = 0;
    prog.last_report_ms = steady_ms();

    downloads_patch_item_progress(job_id, "downloading",
                                  total > 0 ? (100.0 * (double)done / (double)total) : 0.01, done,
                                  total, 0, "", "下载中", out_path);

    {
      int dr = http_download_file(host, port, qs, out_path, resume, &prog);
      if (dr == -2) {
        unsigned long long now_done = done;
        if (stat(out_path, &st) == 0) now_done += (unsigned long long)st.st_size - resume;
        free(manifest);
        downloads_patch_item_progress(job_id, "paused",
                                      total > 0 ? (100.0 * (double)now_done / (double)total) : 0,
                                      now_done, total, 0, "", "已暂停", out_path);
        return 1; /* paused */
      }
      if (dr == -3) {
        free(manifest);
        downloads_patch_item_progress(job_id, "failed", 0, 0, 0, 0, "download_restricted",
                                      "账号下载受限（限速策略或流量超额），请联系管理员", out_path);
        return -1;
      }
      if (dr != 0) {
        free(manifest);
        downloads_patch_item_progress(job_id, "failed",
                                      total > 0 ? (100.0 * (double)done / (double)total) : 0, done,
                                      total, 0, "file_fetch_failed", "文件下载失败", out_path);
        return -1;
      }
    }
    if (stat(out_path, &st) == 0)
      done += (unsigned long long)st.st_size - resume;
    else if (fsize > 0)
      done += (unsigned long long)fsize;
  }
  if (file_count == 0) {
    free(manifest);
    downloads_patch_item_progress(job_id, "failed", 0, 0, 0, 0, "manifest_empty", "内容清单为空",
                                  NULL);
    return -1;
  }

  /* ---- 全部下完 → 迁移（exFAT 镜像移到盘根）/ 安装（PKG → ShadowMount+/PKGMANAGER） ---- */
  {
    char install_msg[512] = "";
    char promoted_img[PATH_MAX_LEN] = "";
    char effective_root[PATH_MAX_LEN];
    snprintf(effective_root, sizeof(effective_root), "%s", flat_layout ? dest_root : game_root);

    /* 套层下载时的兜底迁移：仅镜像容器提到盘根；文件夹游戏（eboot+sce_sys）必须留在子目录 */
    if (!flat_layout && !is_folder_game && (prefer_exfat_disk || root_is_dir || is_image_game)) {
      if (promote_images_to_disk_root(game_root, dest_root, promoted_img, sizeof(promoted_img))) {
        snprintf(effective_root, sizeof(effective_root), "%s", dest_root);
        flat_layout = 1;
      }
    }

    gf_pkg_entry_t pkgs[GF_MAX_PKGS];
    int pkg_n = 0;
    /* 平铺/已提升到盘根：按清单收 .pkg，避免扫整盘误装别家；套层仍整目录扫 */
    if (flat_layout || strcmp(effective_root, dest_root) == 0) {
      const char *fp2 = strstr(manifest, "\"files\"");
      const char *fa2 = fp2 ? strchr(fp2, '[') : NULL;
      const char *pp = fa2;
      while (pp && pkg_n < GF_MAX_PKGS && (pp = strstr(pp, "\"path\"")) != NULL) {
        char rel2[512] = "";
        extract_string_field(pp, "path", rel2, sizeof(rel2));
        pp += 6;
        if (!rel2[0] || strstr(rel2, "..")) continue;
        size_t rlen = strlen(rel2);
        if (rlen < 4) continue;
        if (strcasecmp(rel2 + rlen - 4, ".pkg") != 0) continue;
        char ppath[PATH_MAX_LEN];
        /* 提升后文件在盘根：用 basename；否则仍按 rel */
        const char *base = strrchr(rel2, '/');
        const char *leaf = base ? base + 1 : rel2;
        if (snprintf(ppath, sizeof(ppath), "%s/%s", dest_root, leaf) >= (int)sizeof(ppath)) continue;
        struct stat pst;
        if (stat(ppath, &pst) != 0 || !S_ISREG(pst.st_mode)) {
          /* 回退：未提升时可能仍在套层路径 */
          if (snprintf(ppath, sizeof(ppath), "%s/%s", game_root, rel2) >= (int)sizeof(ppath))
            continue;
          if (stat(ppath, &pst) != 0 || !S_ISREG(pst.st_mode)) continue;
        }
        snprintf(pkgs[pkg_n].path, sizeof(pkgs[pkg_n].path), "%s", ppath);
        pkgs[pkg_n].size = (unsigned long long)pst.st_size;
        pkg_n++;
      }
    } else {
      collect_pkgs_under(game_root, pkgs, &pkg_n);
    }
    char addon_fail_reason[500] = "";
    char addon_fail_paths[1600] = "";
    int install_ok_force = -1;
    if (pkg_n > 0) {
      sort_pkgs_by_size_desc(pkgs, pkg_n);
      /* 体积最大的视为本体；其余为补丁/DLC/插件 */
      int main_ok = 0;
      int addon_fail_n = 0;
      char main_detail[256] = "";
      char addon_reason_buf[500] = "";
      for (int i = 0; i < pkg_n; i++) {
        char one[256] = "";
        const char *leaf = strrchr(pkgs[i].path, '/');
        leaf = leaf ? leaf + 1 : pkgs[i].path;
        downloads_patch_item_progress(
            job_id, "downloading", 100.0, done, total > 0 ? total : done, 0, "",
            i == 0 ? "正在安装本体 PKG" : "正在安装附加 PKG（DLC/插件）", pkgs[i].path);
        int ok = run_pkgmanager_install(pkgs[i].path, one, sizeof(one));
        if (i == 0) {
          main_ok = ok;
          snprintf(main_detail, sizeof(main_detail), "%s", one[0] ? one : leaf);
        } else if (!ok) {
          addon_fail_n++;
          if (addon_fail_paths[0]) {
            size_t used = strlen(addon_fail_paths);
            if (used + 1 + strlen(pkgs[i].path) < sizeof(addon_fail_paths)) {
              addon_fail_paths[used] = '|';
              snprintf(addon_fail_paths + used + 1, sizeof(addon_fail_paths) - used - 1, "%s",
                       pkgs[i].path);
            }
          } else {
            snprintf(addon_fail_paths, sizeof(addon_fail_paths), "%s", pkgs[i].path);
          }
          {
            char piece[220] = "";
            snprintf(piece, sizeof(piece), "%s：%s", leaf, one[0] ? one : "安装失败");
            if (!addon_reason_buf[0]) {
              snprintf(addon_reason_buf, sizeof(addon_reason_buf), "%s", piece);
            } else {
              size_t used = strlen(addon_reason_buf);
              if (used + 2 + strlen(piece) < sizeof(addon_reason_buf)) {
                snprintf(addon_reason_buf + used, sizeof(addon_reason_buf) - used, "；%s", piece);
              }
            }
          }
        }
      }
      snprintf(addon_fail_reason, sizeof(addon_fail_reason), "%s", addon_reason_buf);
      if (main_ok) {
        install_ok_force = 1;
        if (addon_fail_n > 0) {
          snprintf(install_msg, sizeof(install_msg),
                   "本体已安装成功；DLC/插件有 %d 个未装上", addon_fail_n);
        } else if (pkg_n == 1) {
          snprintf(install_msg, sizeof(install_msg), "本体已安装成功：%s", effective_root);
        } else {
          snprintf(install_msg, sizeof(install_msg), "本体与全部附加内容已安装（%d 个 PKG）：%s",
                   pkg_n, effective_root);
        }
      } else {
        install_ok_force = 0;
        snprintf(install_msg, sizeof(install_msg), "本体 PKG 安装失败：%s",
                 main_detail[0] ? main_detail : effective_root);
      }
    } else {
      /* 无 .pkg：镜像平铺 / 文件夹游戏整目录，重启 ShadowMount */
      char shadow_msg[400] = "";
      restart_shadowmount(shadow_msg, sizeof(shadow_msg));
      if (promoted_img[0]) {
        snprintf(install_msg, sizeof(install_msg), "exFAT 镜像已迁移到盘根：%s；%s", promoted_img,
                 shadow_msg);
      } else if (is_folder_game) {
        snprintf(install_msg, sizeof(install_msg), "文件夹游戏已就位：%s；%s", effective_root,
                 shadow_msg);
      } else {
        snprintf(install_msg, sizeof(install_msg), "%s", shadow_msg);
      }
    }
    {
      /* final_path：优先已提升的镜像；平铺取清单里第一个容器/文件；否则目录 */
      char done_path[PATH_MAX_LEN];
      if (promoted_img[0]) {
        snprintf(done_path, sizeof(done_path), "%s", promoted_img);
      } else {
        const char *fp2 = strstr(manifest, "\"files\"");
        const char *fa2 = fp2 ? strchr(fp2, '[') : NULL;
        const char *pp = fa2;
        char rel_img[512] = "";
        char rel0[512] = "";
        while (pp && (pp = strstr(pp, "\"path\"")) != NULL) {
          char rel[512] = "";
          extract_string_field(pp, "path", rel, sizeof(rel));
          pp += 6;
          if (!rel[0]) continue;
          if (!rel0[0]) snprintf(rel0, sizeof(rel0), "%s", rel);
          const char *base = strrchr(rel, '/');
          const char *leaf = base ? base + 1 : rel;
          if (!rel_img[0] && name_is_image_container(leaf)) {
            snprintf(rel_img, sizeof(rel_img), "%s", leaf);
            break;
          }
        }
        if (flat_layout && rel_img[0]) {
          snprintf(done_path, sizeof(done_path), "%s/%s", dest_root, rel_img);
        } else if (flat_layout && rel0[0]) {
          snprintf(done_path, sizeof(done_path), "%s/%s", dest_root, rel0);
        } else {
          snprintf(done_path, sizeof(done_path), "%s", effective_root);
        }
      }
      downloads_patch_item_progress_ex(
          job_id, "done", 100.0, done, total > 0 ? total : done, 0, "",
          install_msg[0] ? install_msg : "下载完成", done_path, install_ok_force,
          addon_fail_reason, addon_fail_paths);
    }
    free(manifest);
    return 0;
  }
}

/* 无 pthread：在 accept 空闲 / 队列查询时泵一次完整任务（大文件会占住边车，但可回写进度） */
static void download_pump(void) {
  if (g_dl_busy) return;
  if (!g_dl_wake && !g_content_host[0] && !g_api_host[0]) return;
  g_dl_wake = 0;
  char *id = NULL;
  long gid = 0;
  char install_path[200] = "";
  char content_base[300] = "";
  char folder_hint[200] = "";
  int pick = downloads_pick_job(&id, &gid, install_path, sizeof(install_path), content_base,
                               sizeof(content_base), folder_hint, sizeof(folder_hint));
  if (pick != 0 || !id) return;
  g_dl_busy = 1;
  g_dl_busy_since_ms = steady_ms();
  g_dl_pause_flag = 0;
  snprintf(g_dl_active_id, sizeof(g_dl_active_id), "%s", id);
  fprintf(stderr, "[gamefun] download start id=%s game=%ld base=%s → %s\n", id, gid, content_base,
          install_path);
  /* 一开泵就标成 downloading，避免 connect 卡住时 UI 一直「排队中」 */
  downloads_patch_item_progress(id, "downloading", 0.01, 0, 0, 0, "", "准备下载", NULL);
  run_one_content_download(id, gid, install_path[0] ? install_path : "/mnt/ext1", content_base);
  g_dl_active_id[0] = 0;
  g_dl_pause_flag = 0;
  free(id);
  g_dl_busy = 0;
  g_dl_busy_since_ms = 0;
  g_dl_wake = 1; /* 继续泵下一条排队 */
}

static void download_worker_kick(void) { g_dl_wake = 1; }

/* 仅手动 kick：清掉卡住的 busy（正常入队只用 kick，避免打断正在下的任务） */
static void download_worker_force_kick(void) {
  g_dl_busy = 0;
  g_dl_busy_since_ms = 0;
  g_dl_pause_flag = 0;
  g_dl_active_id[0] = 0;
  g_dl_wake = 1;
}

/* 把新队列项插到 items 数组头部；返回新文档（malloc） */
static char *downloads_prepend_item(const char *item_json) {
  char *doc = load_downloads_doc();
  if (!doc) return NULL;
  const char *items = strstr(doc, "\"items\"");
  if (!items) {
    free(doc);
    return NULL;
  }
  const char *arr = strchr(items, '[');
  if (!arr) {
    free(doc);
    return NULL;
  }
  arr++;
  size_t head_len = (size_t)(arr - doc);
  size_t item_len = strlen(item_json);
  size_t tail_len = strlen(arr);
  int need_comma = 0;
  const char *p = arr;
  while (*p && gf_isspace((unsigned char)*p)) p++;
  if (*p && *p != ']') need_comma = 1;
  size_t total = head_len + item_len + (need_comma ? 1 : 0) + tail_len + 1;
  char *out = (char *)malloc(total);
  if (!out) {
    free(doc);
    return NULL;
  }
  memcpy(out, doc, head_len);
  memcpy(out + head_len, item_json, item_len);
  size_t off = head_len + item_len;
  if (need_comma) out[off++] = ',';
  memcpy(out + off, arr, tail_len + 1);
  free(doc);
  return out;
}

/* 下载前空间校验 + 写入队列；返回堆上 JSON，调用方 free */
static char *build_download_response(const char *body, int *http_code, const char **http_status) {
  static const storage_target_def_t defs[] = {
      {"internal", "internal", "内置硬盘", "PKG/FPKG 经 Pkgmanager(:8844) 安装到 homebrew",
       "/data/homebrew"},
      {"external", "external", "外置硬盘", "安装到 mnt/ext1/ 根目录", "/mnt/ext1"},
      {"exfat", "exfat", "exFAT（ShadowMount）",
       "把游戏目录放到 /mnt/usb0/exFAT，完成后会尝试重启 ShadowMount",
       "/mnt/usb0/exFAT"},
  };
  char target_id[64];
  long size_mb = 0;
  long game_id = 0;
  target_id[0] = 0;
  if (body && body[0]) {
    extract_string_field(body, "target_id", target_id, sizeof(target_id));
    extract_int_field(body, "size_mb", &size_mb);
    extract_int_field(body, "game_id", &game_id);
  }

  storage_probe_t probes[3];
  for (int i = 0; i < 3; i++) probe_storage_path(defs[i].install_path, &probes[i]);

  int idx = -1;
  if (target_id[0]) {
    for (int i = 0; i < 3; i++) {
      if (!strcmp(defs[i].id, target_id)) {
        idx = i;
        break;
      }
    }
  }
  if (idx < 0) {
    const char *pref = read_storage_pref_id();
    if (pref) {
      for (int i = 0; i < 3; i++) {
        if (probes[i].selectable && !strcmp(defs[i].id, pref)) {
          idx = i;
          break;
        }
      }
    }
  }
  if (idx < 0) {
    for (int i = 0; i < 3; i++) {
      if (probes[i].selectable) {
        idx = i;
        break;
      }
    }
  }

  char *storage = build_storage_json();
  if (!storage) {
    *http_code = 500;
    *http_status = "Error";
    return strdup("{\"error\":\"storage_probe_failed\"}");
  }

  if (idx < 0 || !probes[idx].selectable) {
    size_t need = strlen(storage) + 128;
    char *out = (char *)malloc(need);
    if (!out) {
      free(storage);
      *http_code = 500;
      *http_status = "Error";
      return strdup("{\"error\":\"oom\"}");
    }
    snprintf(out, need, "{\"error\":\"target_unavailable\",\"storage\":%s}", storage);
    free(storage);
    *http_code = 400;
    *http_status = "Bad Request";
    return out;
  }

  /* 记住选择 */
  {
    char pref[96];
    snprintf(pref, sizeof(pref), "{\"target_id\":\"%s\"}", defs[idx].id);
    save_data("storage-pref.json", pref);
  }

  unsigned long long need_bytes =
      size_mb > 0 ? (unsigned long long)size_mb * 1024ULL * 1024ULL : 0ULL;
  int enough = need_bytes == 0 || probes[idx].free_bytes >= need_bytes;

  /* 成功/失败响应：字段对齐 Node local-storage.js，供前端 toast / 拦截 */
  size_t need = strlen(storage) + 512;
  char *out = (char *)malloc(need);
  if (!out) {
    free(storage);
    *http_code = 500;
    *http_status = "Error";
    return strdup("{\"error\":\"oom\"}");
  }

  if (!enough) {
    snprintf(out, need,
             "{\"error\":\"not_enough_space\",\"message\":\"空间不足，请先释放空间后再安装\","
             "\"enough_space\":false,\"need_mb\":%ld,\"started\":false,"
             "\"mode\":\"ps5\",\"mode_label\":\"PS5\","
             "\"target\":{\"id\":\"%s\",\"kind\":\"%s\",\"label\":\"%s\","
             "\"install_path\":\"%s\",\"present\":true,\"total_gb\":%.2f,"
             "\"used_gb\":%.2f,\"free_gb\":%.2f,\"used_ratio\":%.4f},"
             "\"storage\":%s}",
             size_mb, defs[idx].id, defs[idx].kind, defs[idx].label,
             defs[idx].install_path, probes[idx].total_gb, probes[idx].used_gb,
             probes[idx].free_gb, probes[idx].used_ratio, storage);
    free(storage);
    *http_code = 409;
    *http_status = "Conflict";
    return out;
  }

  /* 向 Flask 要 source；写入本机 downloads.json 队列 */
  char title[200] = "";
  char cover[500] = "";
  char pkg_fmt[120] = "";
  if (body && body[0]) {
    extract_string_field(body, "title", title, sizeof(title));
    extract_string_field(body, "cover_url", cover, sizeof(cover));
    extract_string_field(body, "package_format", pkg_fmt, sizeof(pkg_fmt));
  }

  char source_url[1000] = "";
  char content_base[300] = "";
  char content_origin_resp[ORIGIN_MAX] = "";
  char cloud_fmt[120] = "";
  long cloud_size = 0;
  int waiting = 1;
  {
    char api_path[128];
    char req[512];
    snprintf(api_path, sizeof(api_path), "/api/games/%ld/download", game_id);
    snprintf(req, sizeof(req),
             "{\"target_id\":\"%s\",\"install_path\":\"%s\",\"kind\":\"%s\"}",
             defs[idx].id, defs[idx].install_path, defs[idx].kind);
    char *cloud = NULL;
    if (catalog_fetch("POST", api_path, req, strlen(req), &cloud, NULL) == 0 && cloud) {
      extract_string_field(cloud, "source_url", source_url, sizeof(source_url));
      extract_string_field(cloud, "package_format", cloud_fmt, sizeof(cloud_fmt));
      extract_string_field(cloud, "content_base", content_base, sizeof(content_base));
      extract_string_field(cloud, "content_origin", content_origin_resp,
                           sizeof(content_origin_resp));
      extract_int_field(cloud, "size_mb", &cloud_size);
      free(cloud);
    }
  }
  if (cloud_size > 0 && size_mb <= 0) size_mb = cloud_size;
  if (!pkg_fmt[0] && cloud_fmt[0]) {
    strncpy(pkg_fmt, cloud_fmt, sizeof(pkg_fmt) - 1);
  }
  /* Flask 下发的 content_origin 可覆盖本机 config（一次性） */
  if (content_origin_resp[0] && !g_content_host[0]) {
    parse_content_origin(content_origin_resp);
  }
  if (!content_base[0] && game_id > 0 && source_url[0] &&
      strncmp(source_url, "http://", 7) && strncmp(source_url, "https://", 8)) {
    snprintf(content_base, sizeof(content_base), "/api/games/%ld/content", game_id);
  }

  int is_http = !strncmp(source_url, "http://", 7) || !strncmp(source_url, "https://", 8);
  int can_content = content_base[0] && (g_content_host[0] || g_api_host[0]);
  /* NAS 路径：content_origin 或 api_origin（proxy）任一可用即可开拉 */
  const char *status = "waiting_channel";
  if (!source_url[0]) {
    waiting = 1;
    status = "waiting_channel";
  } else if (is_http) {
    waiting = 0;
    status = "queued";
  } else if (can_content) {
    waiting = 0;
    status = "queued";
  } else {
    waiting = 1;
    status = "waiting_channel";
  }

  /* 同一 game_id 只允许一条任务：进行中则复用；已结束则替换 */
  if (game_id > 0) {
    char *qdoc = load_downloads_doc();
    const char *exist_s = NULL, *exist_e = NULL;
    if (qdoc && downloads_find_by_game_id(qdoc, game_id, &exist_s, &exist_e) == 0) {
      char exist_status[32] = "";
      extract_string_field(exist_s, "status", exist_status, sizeof(exist_status));
      int active = !strcmp(exist_status, "queued") || !strcmp(exist_status, "downloading") ||
                   !strcmp(exist_status, "paused") || !strcmp(exist_status, "waiting_channel");
      if (active) {
        size_t ilen = (size_t)(exist_e - exist_s);
        char *exist_item = (char *)malloc(ilen + 1);
        if (exist_item) {
          memcpy(exist_item, exist_s, ilen);
          exist_item[ilen] = 0;
        }
        free(qdoc);
        if (!strcmp(exist_status, "queued") || !strcmp(exist_status, "waiting_channel")) {
          download_worker_kick();
        }
        free(out);
        need = strlen(storage) + (exist_item ? strlen(exist_item) : 2) + 640;
        out = (char *)malloc(need);
        if (!out) {
          free(exist_item);
          free(storage);
          *http_code = 500;
          *http_status = "Error";
          return strdup("{\"error\":\"oom\"}");
        }
        snprintf(out, need,
                 "{\"started\":true,\"waiting_channel\":%s,\"enough_space\":true,"
                 "\"need_mb\":%ld,\"game_id\":%ld,\"resume\":true,\"deduped\":true,"
                 "\"mode\":\"ps5\",\"mode_label\":\"PS5\","
                 "\"target\":{\"id\":\"%s\",\"kind\":\"%s\",\"label\":\"%s\","
                 "\"install_path\":\"%s\",\"present\":true,\"total_gb\":%.2f,"
                 "\"used_gb\":%.2f,\"free_gb\":%.2f,\"used_ratio\":%.4f},"
                 "\"storage\":%s,\"queue_item\":%s}",
                 (!strcmp(exist_status, "waiting_channel")) ? "true" : "false", size_mb, game_id,
                 defs[idx].id, defs[idx].kind, defs[idx].label, defs[idx].install_path,
                 probes[idx].total_gb, probes[idx].used_gb, probes[idx].free_gb,
                 probes[idx].used_ratio, storage, exist_item ? exist_item : "{}");
        free(exist_item);
        free(storage);
        *http_code = 200;
        *http_status = "OK";
        return out;
      }
      /* done/failed：删掉旧记录再入新队 */
      if (downloads_remove_span(&qdoc, exist_s, exist_e) == 0) {
        save_downloads_doc(qdoc);
      }
    }
    free(qdoc);
  }

  char id[64];
  snprintf(id, sizeof(id), "dl-%ld-%ld", (long)time(NULL), game_id);

  char title_esc[400], cover_esc[1000], src_esc[2000], fmt_esc[240], cb_esc[600];
  size_t te = 0, ce = 0, se = 0, fe = 0, cbe = 0;
  title_esc[0] = cover_esc[0] = src_esc[0] = fmt_esc[0] = cb_esc[0] = 0;
  json_escape_append(title_esc, sizeof(title_esc), &te, title[0] ? title : "游戏");
  json_escape_append(cover_esc, sizeof(cover_esc), &ce, cover);
  json_escape_append(src_esc, sizeof(src_esc), &se, source_url);
  json_escape_append(fmt_esc, sizeof(fmt_esc), &fe, pkg_fmt);
  json_escape_append(cb_esc, sizeof(cb_esc), &cbe, content_base);

  const char *err =
      (!source_url[0])
          ? "download_not_configured"
          : ((!is_http && !can_content) ? "nas_path_needs_channel" : "");
  const char *msg =
      (!source_url[0])
          ? "尚未配置可下载资源"
          : ((!is_http && !can_content)
                 ? "已入队：等待内容通道（content_origin / api_origin）"
                 : "已入队，等待下载");

  /* 入队即写出完整落库路径（目录 + 文件名），避免队列页只显示文件夹 */
  char file_name[200] = "";
  {
    const char *src = source_url[0] ? source_url : "";
    const char *slash = strrchr(src, '/');
    const char *base = slash ? slash + 1 : src;
    size_t bi = 0;
    for (; base[bi] && base[bi] != '?' && base[bi] != '#' && bi + 1 < sizeof(file_name); bi++) {
      file_name[bi] = base[bi];
    }
    file_name[bi] = 0;
    if (!file_name[0] || !strcmp(file_name, "/")) {
      const char *t = title[0] ? title : "game";
      size_t j = 0;
      for (size_t i = 0; t[i] && j + 5 < sizeof(file_name); i++) {
        char c = t[i];
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' ||
            c == '>' || c == '|')
          c = '_';
        file_name[j++] = c;
      }
      file_name[j] = 0;
      if (j + 5 < sizeof(file_name)) memcpy(file_name + j, ".bin", 5);
    }
    /* NAS 目录源：basename 即目录名（如 PPSA13197-e），仅作入队占位显示；
       实际落盘扫清单全部文件找 .exfat/.ffpkg 容器平铺进盘根；下完还会再 promote 一次，
       下载开始后 final_path 会被真实文件路径覆盖 */
  }
  char final_path[PATH_MAX_LEN];
  char temp_path[PATH_MAX_LEN];
  snprintf(final_path, sizeof(final_path), "%s/%s", defs[idx].install_path, file_name);
  snprintf(temp_path, sizeof(temp_path), "%s.gamefun", final_path);
  /* 重装标记（详情页「重新安装」）：exFAT 重装时清除旧目录 */
  int was_installed = body && body[0] ? extract_bool_field(body, "was_installed") : 0;
  char fp_esc[800], tp_esc[800];
  size_t fpe = 0, tpe = 0;
  fp_esc[0] = tp_esc[0] = 0;
  json_escape_append(fp_esc, sizeof(fp_esc), &fpe, final_path);
  json_escape_append(tp_esc, sizeof(tp_esc), &tpe, temp_path);

  char item[4500];
  snprintf(item, sizeof(item),
           "{\"id\":\"%s\",\"game_id\":%ld,\"title\":\"%s\",\"cover_url\":\"%s\","
           "\"size_mb\":%ld,\"package_format\":\"%s\",\"target_id\":\"%s\","
           "\"target_label\":\"%s\",\"install_path\":\"%s\",\"source_url\":\"%s\","
           "\"content_base\":\"%s\",\"temp_path\":\"%s\",\"final_path\":\"%s\","
           "\"temp_suffix\":\".gamefun\",\"resume_supported\":true,"
           "\"was_installed\":%s,"
           "\"bytes_done\":0,\"bytes_total\":%llu,\"speed_bps\":0,"
           "\"eta_seconds\":null,\"status\":\"%s\",\"progress\":0,"
           "\"error\":\"%s\",\"install_message\":\"%s\"}",
           id, game_id, title_esc, cover_esc, size_mb, fmt_esc, defs[idx].id,
           defs[idx].label, defs[idx].install_path, src_esc, cb_esc, tp_esc, fp_esc,
           was_installed ? "true" : "false",
           (unsigned long long)(size_mb > 0 ? (unsigned long long)size_mb * 1024ULL * 1024ULL
                                            : 0ULL),
           status, err, msg);

  char *new_doc = downloads_prepend_item(item);
  if (new_doc) {
    save_downloads_doc(new_doc);
    free(new_doc);
  }
  if (!strcmp(status, "queued") || (g_content_host[0] && content_base[0])) {
    download_worker_kick();
  }

  free(out);
  need = strlen(storage) + strlen(item) + 640;
  out = (char *)malloc(need);
  if (!out) {
    free(storage);
    *http_code = 500;
    *http_status = "Error";
    return strdup("{\"error\":\"oom\"}");
  }
  snprintf(out, need,
           "{\"started\":true,\"waiting_channel\":%s,\"enough_space\":true,"
           "\"need_mb\":%ld,\"game_id\":%ld,\"resume\":true,"
           "\"mode\":\"ps5\",\"mode_label\":\"PS5\","
           "\"target\":{\"id\":\"%s\",\"kind\":\"%s\",\"label\":\"%s\","
           "\"install_path\":\"%s\",\"present\":true,\"total_gb\":%.2f,"
           "\"used_gb\":%.2f,\"free_gb\":%.2f,\"used_ratio\":%.4f},"
           "\"storage\":%s,\"queue_item\":%s}",
           waiting ? "true" : "false", size_mb, game_id, defs[idx].id,
           defs[idx].kind, defs[idx].label, defs[idx].install_path,
           probes[idx].total_gb, probes[idx].used_gb, probes[idx].free_gb,
           probes[idx].used_ratio, storage, item);
  free(storage);
  *http_code = 200;
  *http_status = "OK";
  return out;
}

static void json_escape_append(char *out, size_t n, size_t *off, const char *s) {
  if (!s) s = "";
  for (; *s && *off + 2 < n; s++) {
    if (*s == '"' || *s == '\\') {
      out[(*off)++] = '\\';
      out[(*off)++] = *s;
    } else if ((unsigned char)*s < 0x20) {
      continue;
    } else {
      out[(*off)++] = *s;
    }
  }
  out[*off] = 0;
}

static int extract_int_field(const char *json, const char *key, long *out) {
  char pat[64];
  snprintf(pat, sizeof(pat), "\"%s\"", key);
  const char *p = strstr(json, pat);
  if (!p) return -1;
  p = strchr(p + strlen(pat), ':');
  if (!p) return -1;
  p++;
  while (*p && gf_isspace((unsigned char)*p)) p++;
  *out = strtol(p, NULL, 10);
  return 0;
}

static int extract_string_field(const char *json, const char *key, char *out, size_t n) {
  char pat[64];
  snprintf(pat, sizeof(pat), "\"%s\"", key);
  const char *p = strstr(json, pat);
  if (!p) return -1;
  p = strchr(p + strlen(pat), ':');
  if (!p) return -1;
  p++;
  while (*p && gf_isspace((unsigned char)*p)) p++;
  if (*p != '"') return -1;
  p++;
  size_t i = 0;
  while (*p && *p != '"' && i + 1 < n) {
    if (*p == '\\' && p[1]) p++;
    out[i++] = *p++;
  }
  out[i] = 0;
  return 0;
}

static int extract_bool_field(const char *json, const char *key) {
  char pat[64];
  snprintf(pat, sizeof(pat), "\"%s\"", key);
  const char *p = strstr(json, pat);
  if (!p) return 0;
  p = strchr(p + strlen(pat), ':');
  if (!p) return 0;
  p++;
  while (*p && gf_isspace((unsigned char)*p)) p++;
  return !strncmp(p, "true", 4);
}

static void random_hex(char *out, size_t nbytes) {
  static const char *hex = "0123456789abcdef";
  unsigned char buf[64];
  size_t n = nbytes > sizeof(buf) ? sizeof(buf) : nbytes;
  FILE *fp = fopen("/dev/urandom", "rb");
  if (fp) {
    size_t got = fread(buf, 1, n, fp);
    fclose(fp);
    if (got < n) memset(buf + got, 0x5a, n - got);
  } else {
    for (size_t i = 0; i < n; i++) buf[i] = (unsigned char)(rand() ^ (i * 17));
  }
  for (size_t i = 0; i < n; i++) {
    out[i * 2] = hex[buf[i] >> 4];
    out[i * 2 + 1] = hex[buf[i] & 0xf];
  }
  out[n * 2] = 0;
}

/* edge_device_t / ensure_device：定义见上方前置声明与下方 ensure_device 实现 */

/* 读本机网卡 MAC → 12 位十六进制（设备编号）；失败返回 -1 */
static int read_primary_mac_hex(char *out, size_t n) {
  unsigned char mac[6];
  int got = 0;
  memset(mac, 0, sizeof(mac));

#ifndef HOST_BUILD
  {
    SceNetEtherAddr addr;
    memset(&addr, 0, sizeof(addr));
    if (sceNetGetMacAddress(&addr, 0) == 0) {
      memcpy(mac, addr.data, 6);
      got = 1;
    }
  }
#endif

  if (!got) {
    struct ifaddrs *ifa = NULL, *p;
    if (getifaddrs(&ifa) == 0) {
      for (p = ifa; p; p = p->ifa_next) {
        if (!p->ifa_addr || p->ifa_addr->sa_family != AF_LINK) continue;
        if (!p->ifa_name || (p->ifa_flags & IFF_LOOPBACK)) continue;
        struct sockaddr_dl *sdl = (struct sockaddr_dl *)(void *)p->ifa_addr;
        if (sdl->sdl_alen != 6) continue;
        unsigned char *a = (unsigned char *)LLADDR(sdl);
        int nonzero = 0;
        for (int i = 0; i < 6; i++) {
          if (a[i]) nonzero = 1;
        }
        if (!nonzero) continue;
        memcpy(mac, a, 6);
        got = 1;
        /* 优先有线口名称 */
        if (strstr(p->ifa_name, "eth") || strstr(p->ifa_name, "re") ||
            strstr(p->ifa_name, "em") || strstr(p->ifa_name, "igb")) {
          break;
        }
      }
      freeifaddrs(ifa);
    }
  }

  if (!got || n < 13) return -1;
  static const char *hex = "0123456789ABCDEF";
  for (int i = 0; i < 6; i++) {
    out[i * 2] = hex[mac[i] >> 4];
    out[i * 2 + 1] = hex[mac[i] & 0xf];
  }
  out[12] = 0;
  return 0;
}

/* 主机展示名：PS5-<MAC>；拿不到 MAC 时用 hostname / 随机后缀 */
static void fill_device_identity(char *id_out, size_t id_n, char *label_out, size_t label_n) {
  char mac[16];
  if (read_primary_mac_hex(mac, sizeof(mac)) == 0) {
    snprintf(id_out, id_n, "%s", mac);
    snprintf(label_out, label_n, "PS5-%s", mac);
    return;
  }
  char host[64] = {0};
  if (gethostname(host, sizeof(host) - 1) == 0 && host[0] && strcmp(host, "localhost")) {
    snprintf(id_out, id_n, "host-%s", host);
    snprintf(label_out, label_n, "PS5-%s", host);
    return;
  }
  random_hex(id_out, 16);
  snprintf(label_out, label_n, "PS5-%s", id_out);
}

static int label_is_placeholder(const char *label) {
  if (!label || !label[0]) return 1;
  if (!strcmp(label, "PS5-GameFun")) return 1;
  if (!strcmp(label, "GameFun-Host")) return 1;
  return 0;
}

static void persist_device(const edge_device_t *dev) {
  char json[512];
  snprintf(json, sizeof(json),
           "{\"device_id\":\"%s\",\"device_token\":\"%s\",\"device_label\":\"%s\"}",
           dev->device_id, dev->device_token, dev->device_label);
  save_data("device.json", json);
}

static void ensure_device(edge_device_t *dev) {
  char *raw = NULL;
  char path[PATH_MAX_LEN];
  data_path(path, sizeof(path), "device.json");
  memset(dev, 0, sizeof(*dev));
  if (read_file(path, &raw, NULL) == 0 && raw) {
    extract_string_field(raw, "device_id", dev->device_id, sizeof(dev->device_id));
    extract_string_field(raw, "device_token", dev->device_token, sizeof(dev->device_token));
    extract_string_field(raw, "device_label", dev->device_label, sizeof(dev->device_label));
    free(raw);
  }
  if (dev->device_id[0] && dev->device_token[0]) {
    /* 已有绑定指纹时不改 device_id，只把占位 label 换成真实设备编号 */
    if (label_is_placeholder(dev->device_label)) {
      char id_tmp[80], label[128];
      fill_device_identity(id_tmp, sizeof(id_tmp), label, sizeof(label));
      strncpy(dev->device_label, label, sizeof(dev->device_label) - 1);
      persist_device(dev);
    }
    return;
  }
  fill_device_identity(dev->device_id, sizeof(dev->device_id), dev->device_label,
                      sizeof(dev->device_label));
  random_hex(dev->device_token, 32);
  persist_device(dev);
}

static int set_api_origin_from_raw(const char *raw) {
  char origin[ORIGIN_MAX];
  if (!raw || !raw[0]) return -1;
  if (!strncmp(raw, "http://", 7) || !strncmp(raw, "https://", 8)) {
    strncpy(origin, raw, sizeof(origin) - 1);
    origin[sizeof(origin) - 1] = 0;
  } else {
    snprintf(origin, sizeof(origin), "http://%s", raw);
  }
  /* strip path */
  char *slash = strchr(origin + (strncmp(origin, "https://", 8) == 0 ? 8 : 7), '/');
  if (slash) *slash = 0;
  if (strlen(origin) < 10) return -1;
  parse_origin(origin);
  return rewrite_root_config(NULL);
}

/* 重写 config.json：保留 content_origin / license_token，避免只写 api_origin 时把其它字段冲掉 */
static int rewrite_root_config(const char *license_token_or_null) {
  char cfg_path[PATH_MAX_LEN];
  char content[ORIGIN_MAX] = "";
  char token[64] = "";
  join_path(cfg_path, sizeof(cfg_path), g_root, "config.json");
  char *old = NULL;
  if (read_file(cfg_path, &old, NULL) == 0 && old) {
    extract_string_field(old, "content_origin", content, sizeof(content));
    extract_string_field(old, "license_token", token, sizeof(token));
    free(old);
  }
  if (license_token_or_null) {
    strncpy(token, license_token_or_null, sizeof(token) - 1);
    token[sizeof(token) - 1] = 0;
  }
  char cfg[ORIGIN_MAX * 2 + 128];
  if (content[0] && token[0]) {
    snprintf(cfg, sizeof(cfg),
             "{\"api_origin\":\"%s\",\"content_origin\":\"%s\",\"license_token\":\"%s\"}\n",
             g_api_origin, content, token);
  } else if (content[0]) {
    snprintf(cfg, sizeof(cfg), "{\"api_origin\":\"%s\",\"content_origin\":\"%s\"}\n", g_api_origin,
             content);
  } else if (token[0]) {
    snprintf(cfg, sizeof(cfg), "{\"api_origin\":\"%s\",\"license_token\":\"%s\"}\n", g_api_origin,
             token);
  } else {
    snprintf(cfg, sizeof(cfg), "{\"api_origin\":\"%s\"}\n", g_api_origin);
  }
  return write_file_atomic(cfg_path, cfg, strlen(cfg));
}

/* 浅层扫描存档 Title 目录名（只 readdir，不打开/挂载存档文件，避免崩进程） */
#define SAVE_TITLE_MAX 200
typedef struct {
  char title_id[32];
} save_title_t;

static int title_id_ok(const char *name) {
  size_t n;
  if (!name || !(n = strlen(name)) || n < 8 || n > 20) return 0;
  if (!strncmp(name, "CUSA", 4) || !strncmp(name, "cusa", 4) || !strncmp(name, "PPSA", 4) ||
      !strncmp(name, "ppsa", 4) || !strncmp(name, "NPWR", 4) || !strncmp(name, "npwr", 4)) {
    for (size_t i = 4; i < n; i++) {
      char c = name[i];
      if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))) return 0;
    }
    return 1;
  }
  return 0;
}

static void title_id_upper(char *dst, size_t dst_n, const char *src) {
  size_t i = 0;
  if (!dst || dst_n == 0) return;
  for (; src && src[i] && i + 1 < dst_n; i++) {
    char c = src[i];
    dst[i] = (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
  }
  dst[i] = 0;
}

static int save_title_add(save_title_t *out, int *count, int max, const char *name) {
  char id[32];
  int i;
  if (!title_id_ok(name) || !out || !count || *count >= max) return 0;
  title_id_upper(id, sizeof(id), name);
  for (i = 0; i < *count; i++) {
    if (!strcmp(out[i].title_id, id)) return 0;
  }
  strncpy(out[*count].title_id, id, sizeof(out[*count].title_id) - 1);
  out[*count].title_id[sizeof(out[*count].title_id) - 1] = 0;
  (*count)++;
  return 1;
}

/* 只列出 dir 下一层目录/文件名里的 Title ID，绝不往存档内容里钻 */
static void scan_title_names(const char *dir, save_title_t *out, int *count, int max) {
  DIR *d;
  struct dirent *ent;
  if (!dir || !dir[0]) return;
  d = opendir(dir);
  if (!d) return;
  while ((ent = readdir(d)) != NULL && *count < max) {
    if (!ent->d_name[0] || ent->d_name[0] == '.') continue;
    save_title_add(out, count, max, ent->d_name);
  }
  closedir(d);
}

static int scan_save_titles(save_title_t *out, int max) {
  int count = 0;
  DIR *home;
  struct dirent *ent;
  char path[PATH_MAX_LEN];

  /* PS5 系统存档：/user/home/<uid>/savedata_prospero/<TITLE> 、savedata/<TITLE> */
  home = opendir("/user/home");
  if (home) {
    while ((ent = readdir(home)) != NULL && count < max) {
      if (!ent->d_name[0] || ent->d_name[0] == '.') continue;
      snprintf(path, sizeof(path), "/user/home/%s/savedata_prospero", ent->d_name);
      scan_title_names(path, out, &count, max);
      snprintf(path, sizeof(path), "/user/home/%s/savedata", ent->d_name);
      scan_title_names(path, out, &count, max);
    }
    closedir(home);
  }

  /* Garlic / USB 备份：只扫顶层名字，不递归解压 */
  scan_title_names("/data/garlic/backups", out, &count, max);
  scan_title_names("/mnt/usb0/garlic-backups", out, &count, max);
  scan_title_names("/mnt/usb0/PS5/SAVEDATA", out, &count, max);

  /* 开发：边车 data/mock-saves */
  snprintf(path, sizeof(path), "%s/mock-saves", g_data);
  scan_title_names(path, out, &count, max);
  return count;
}

/* 构造 PUT /api/play-activity 体；无 Title 时不带 titles，避免空数组清空后台记录 */
static char *build_play_activity_put(int share_on, int do_scan) {
  save_title_t hits[SAVE_TITLE_MAX];
  int n = 0;
  size_t cap, len;
  char *buf;
  int i;

  if (do_scan) n = scan_save_titles(hits, SAVE_TITLE_MAX);

  if (n <= 0) {
    buf = (char *)malloc(64);
    if (!buf) return NULL;
    snprintf(buf, 64, "{\"share\":%s}", share_on ? "true" : "false");
    return buf;
  }

  cap = (size_t)n * 48 + 64;
  buf = (char *)malloc(cap);
  if (!buf) return NULL;
  len = (size_t)snprintf(buf, cap, "{\"share\":%s,\"titles\":[", share_on ? "true" : "false");
  for (i = 0; i < n; i++) {
    int w = snprintf(buf + len, cap - len, "%s{\"title_id\":\"%s\"}", i ? "," : "",
                     hits[i].title_id);
    if (w < 0 || (size_t)w >= cap - len) break;
    len += (size_t)w;
  }
  if (len + 3 < cap) {
    buf[len++] = ']';
    buf[len++] = '}';
    buf[len] = 0;
  }
  return buf;
}

static char *build_local_titles_json(const save_title_t *hits, int n) {
  size_t cap = (size_t)(n > 0 ? n : 1) * 48 + 4;
  char *buf = (char *)malloc(cap);
  size_t len = 0;
  int i;
  if (!buf) return strdup("[]");
  buf[len++] = '[';
  buf[len] = 0;
  for (i = 0; i < n; i++) {
    int w = snprintf(buf + len, cap - len, "%s{\"title_id\":\"%s\"}", i ? "," : "",
                     hits[i].title_id);
    if (w < 0 || (size_t)w >= cap - len) break;
    len += (size_t)w;
  }
  if (len + 2 < cap) {
    buf[len++] = ']';
    buf[len] = 0;
  }
  return buf;
}

/* ShadowMountPlus 本机 API（默认 127.0.0.1:10101） */
#ifndef SHADOWMOUNT_API_HOST
#define SHADOWMOUNT_API_HOST "127.0.0.1"
#endif
#ifndef SHADOWMOUNT_API_PORT
#define SHADOWMOUNT_API_PORT 10101
#endif
#define SM_TITLE_MAX 400

/* POST JSON to localhost ShadowMountPlus; returns malloc'd body */
static char *shadowmount_json_post(const char *api_path, const char *req_body, int *out_status) {
  if (out_status) *out_status = 0;
  char portbuf[16];
  snprintf(portbuf, sizeof(portbuf), "%d", SHADOWMOUNT_API_PORT);
  struct addrinfo hints, *res = NULL;
  memset(&hints, 0, sizeof(hints));
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_family = AF_UNSPEC;
  if (getaddrinfo(SHADOWMOUNT_API_HOST, portbuf, &hints, &res) != 0 || !res) return NULL;
  int s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (s < 0) {
    freeaddrinfo(res);
    return NULL;
  }
  {
    struct timeval tv;
    tv.tv_sec = 8;
    tv.tv_usec = 0;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  }
  if (connect(s, res->ai_addr, res->ai_addrlen) != 0) {
    close(s);
    freeaddrinfo(res);
    return NULL;
  }
  freeaddrinfo(res);

  size_t body_len = req_body ? strlen(req_body) : 0;
  char hdr[512];
  int hn = snprintf(hdr, sizeof(hdr),
                    "POST %s HTTP/1.0\r\n"
                    "Host: %s:%d\r\n"
                    "Connection: close\r\n"
                    "Accept: application/json\r\n"
                    "Content-Type: application/json\r\n"
                    "Content-Length: %zu\r\n"
                    "\r\n",
                    api_path, SHADOWMOUNT_API_HOST, SHADOWMOUNT_API_PORT, body_len);
  if (hn <= 0 || (size_t)hn >= sizeof(hdr)) {
    close(s);
    return NULL;
  }
  send_raw(s, hdr, (size_t)hn);
  if (body_len) send_raw(s, req_body, body_len);

  size_t cap = 256 * 1024, len = 0;
  char *buf = (char *)malloc(cap);
  if (!buf) {
    close(s);
    return NULL;
  }
  for (;;) {
    if (len + 8192 > cap) {
      size_t ncap = cap * 2;
      if (ncap > 8 * 1024 * 1024) break;
      char *nbuf = (char *)realloc(buf, ncap);
      if (!nbuf) break;
      buf = nbuf;
      cap = ncap;
    }
    ssize_t n = read(s, buf + len, cap - len - 1);
    if (n <= 0) break;
    len += (size_t)n;
  }
  close(s);
  buf[len] = 0;

  if (out_status) {
    if (!strncmp(buf, "HTTP/", 5)) {
      const char *sp = strchr(buf, ' ');
      if (sp) *out_status = atoi(sp + 1);
    }
  }
  char *body = strstr(buf, "\r\n\r\n");
  if (body) {
    body += 4;
    size_t blen = strlen(body);
    char *out = (char *)malloc(blen + 1);
    if (out) {
      memcpy(out, body, blen + 1);
      free(buf);
      return out;
    }
  }
  free(buf);
  return NULL;
}

/* 从 JSON 文本提取全部 "title_id":"PPSA…" */
static int parse_title_ids_json(const char *json, char (*ids)[16], int max) {
  int count = 0;
  const char *p = json;
  if (!json || !ids || max <= 0) return 0;
  while (count < max && (p = strstr(p, "\"title_id\"")) != NULL) {
    const char *colon = strchr(p + 10, ':');
    const char *q1;
    const char *q2;
    char raw[32];
    char id[16];
    size_t n;
    int i, dup;
    p += 10;
    if (!colon) continue;
    q1 = strchr(colon, '"');
    if (!q1) continue;
    q1++;
    q2 = strchr(q1, '"');
    if (!q2 || q2 <= q1) continue;
    n = (size_t)(q2 - q1);
    if (n >= sizeof(raw)) n = sizeof(raw) - 1;
    memcpy(raw, q1, n);
    raw[n] = 0;
    /* 去掉尾部 -e/-E 版本后缀 */
    {
      size_t rn = strlen(raw);
      if (rn > 2 && raw[rn - 2] == '-' &&
          ((raw[rn - 1] >= 'a' && raw[rn - 1] <= 'z') ||
           (raw[rn - 1] >= 'A' && raw[rn - 1] <= 'Z'))) {
        raw[rn - 2] = 0;
      }
    }
    title_id_upper(id, sizeof(id), raw);
    if (!title_id_ok(id)) {
      p = q2;
      continue;
    }
    dup = 0;
    for (i = 0; i < count; i++) {
      if (!strcmp(ids[i], id)) {
        dup = 1;
        break;
      }
    }
    if (!dup) {
      strncpy(ids[count], id, sizeof(ids[count]) - 1);
      ids[count][sizeof(ids[count]) - 1] = 0;
      count++;
    }
    p = q2;
  }
  return count;
}

/* 优先 ShadowMountPlus /api/v1/games；失败再扫 exFAT 目录名 */
static int collect_installed_title_ids(char (*ids)[16], int max, const char **via_out) {
  int status = 0;
  char *body = shadowmount_json_post("/api/v1/games", "{\"include_size\":false}", &status);
  if (body && status > 0 && status < 400) {
    int n = parse_title_ids_json(body, ids, max);
    free(body);
    if (via_out) *via_out = "shadowmount";
    return n;
  }
  free(body);

  /* 回退：浅扫 exFAT */
  {
    save_title_t hits[SAVE_TITLE_MAX];
    int n = 0;
    int i;
    scan_title_names("/mnt/usb0/exFAT", hits, &n, SAVE_TITLE_MAX);
    if (n > max) n = max;
    for (i = 0; i < n; i++) {
      strncpy(ids[i], hits[i].title_id, 15);
      ids[i][15] = 0;
    }
    if (via_out) *via_out = n > 0 ? "exfat_scan" : "none";
    return n;
  }
}

static char *build_installed_list_json(void) {
  char ids[SM_TITLE_MAX][16];
  const char *via = "none";
  int n = collect_installed_title_ids(ids, SM_TITLE_MAX, &via);
  size_t cap = (size_t)(n > 0 ? n : 1) * 24 + 128;
  char *buf = (char *)malloc(cap);
  size_t len = 0;
  int i;
  if (!buf) return strdup("{\"title_ids\":[],\"via\":\"oom\"}");
  len = (size_t)snprintf(buf, cap, "{\"via\":\"%s\",\"count\":%d,\"title_ids\":[", via, n);
  for (i = 0; i < n; i++) {
    int w = snprintf(buf + len, cap - len, "%s\"%s\"", i ? "," : "", ids[i]);
    if (w < 0 || (size_t)w >= cap - len) break;
    len += (size_t)w;
  }
  if (len + 3 < cap) {
    buf[len++] = ']';
    buf[len++] = '}';
    buf[len] = 0;
  }
  return buf;
}

/* POST {product_codes:{gameId:code}} → {installed:{gameId:bool}, title_ids:[…]} */
static char *build_installed_check_json(const char *body) {
  char ids[SM_TITLE_MAX][16];
  const char *via = "none";
  int n = collect_installed_title_ids(ids, SM_TITLE_MAX, &via);
  char out_codes[2048];
  size_t olen = 0;
  const char *pc;
  const char *brace;
  int i;

  out_codes[0] = 0;
  pc = body ? strstr(body, "\"product_codes\"") : NULL;
  brace = pc ? strchr(pc, '{') : NULL;
  if (brace) {
    const char *p = brace + 1;
    int depth = 1;
    while (*p && depth > 0 && olen + 8 < sizeof(out_codes)) {
      if (*p == '{') depth++;
      else if (*p == '}') {
        depth--;
        if (depth == 0) break;
      } else if (*p == '"' && depth == 1) {
        /* "gameId": "PPSA…/…" */
        const char *k1 = p + 1;
        const char *k2 = strchr(k1, '"');
        const char *colon;
        const char *v1;
        const char *v2;
        char gid[64];
        char code[256];
        size_t kn, vn;
        int hit = 0;
        if (!k2) break;
        colon = strchr(k2 + 1, ':');
        if (!colon) {
          p = k2 + 1;
          continue;
        }
        v1 = strchr(colon, '"');
        if (!v1) {
          p = k2 + 1;
          continue;
        }
        v1++;
        v2 = strchr(v1, '"');
        if (!v2) break;
        kn = (size_t)(k2 - k1);
        vn = (size_t)(v2 - v1);
        if (kn >= sizeof(gid)) kn = sizeof(gid) - 1;
        if (vn >= sizeof(code)) vn = sizeof(code) - 1;
        memcpy(gid, k1, kn);
        gid[kn] = 0;
        memcpy(code, v1, vn);
        code[vn] = 0;
        /* product_code 里任意 Title ID 命中即已安装 */
        for (i = 0; i < n && !hit; i++) {
          if (ids[i][0] && strstr(code, ids[i])) hit = 1;
        }
        /* 也允许 code 大小写混用 */
        if (!hit) {
          char up[256];
          size_t ui;
          for (ui = 0; code[ui] && ui + 1 < sizeof(up); ui++) {
            char c = code[ui];
            up[ui] = (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
          }
          up[ui] = 0;
          for (i = 0; i < n && !hit; i++) {
            if (ids[i][0] && strstr(up, ids[i])) hit = 1;
          }
        }
        olen += (size_t)snprintf(out_codes + olen, sizeof(out_codes) - olen, "%s\"%s\":%s",
                                 olen ? "," : "", gid, hit ? "true" : "false");
        p = v2 + 1;
        continue;
      }
      p++;
    }
  }

  {
    size_t cap = (size_t)(n > 0 ? n : 1) * 24 + olen + 128;
    char *buf = (char *)malloc(cap);
    size_t len;
    if (!buf) return strdup("{\"installed\":{},\"title_ids\":[]}");
    len = (size_t)snprintf(buf, cap, "{\"via\":\"%s\",\"installed\":{%s},\"title_ids\":[", via,
                           out_codes);
    for (i = 0; i < n; i++) {
      int w = snprintf(buf + len, cap - len, "%s\"%s\"", i ? "," : "", ids[i]);
      if (w < 0 || (size_t)w >= cap - len) break;
      len += (size_t)w;
    }
    if (len + 3 < cap) {
      buf[len++] = ']';
      buf[len++] = '}';
      buf[len] = 0;
    }
    return buf;
  }
}

/* POST/GET JSON to Flask; returns malloc'd body (may be empty), status via out_status */
static char *flask_json_auth(const char *method, const char *api_path, const char *req_body,
                             const char *license_token, int *out_status) {
  if (out_status) *out_status = 0;
  char portbuf[16];
  snprintf(portbuf, sizeof(portbuf), "%d", g_api_port);
  struct addrinfo hints, *res = NULL;
  memset(&hints, 0, sizeof(hints));
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_family = AF_UNSPEC;
  if (getaddrinfo(g_api_host, portbuf, &hints, &res) != 0 || !res) return NULL;
  int s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (s < 0) {
    freeaddrinfo(res);
    return NULL;
  }
  {
    struct timeval tv;
    tv.tv_sec = 5;
    tv.tv_usec = 0;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  }
  if (connect(s, res->ai_addr, res->ai_addrlen) != 0) {
    close(s);
    freeaddrinfo(res);
    return NULL;
  }
  freeaddrinfo(res);

  edge_device_t dev;
  ensure_device(&dev);

  size_t body_len = req_body ? strlen(req_body) : 0;
  char hdr[1536];
  int hn = snprintf(hdr, sizeof(hdr),
                    "%s %s HTTP/1.0\r\n"
                    "Host: %s:%d\r\n"
                    "Connection: close\r\n"
                    "x-gamefun-gateway: %s\r\n"
                    "User-Agent: Mozilla/5.0 (PlayStation; PlayStation 5) AppleWebKit/605.1.15\r\n"
                    "Accept: application/json\r\n",
                    method, api_path, g_api_host, g_api_port, GAMEFUN_GATEWAY_SECRET);
  if (license_token && license_token[0]) {
    hn += snprintf(hdr + hn, sizeof(hdr) - (size_t)hn, "x-gamefun-license: %s\r\n",
                   license_token);
  }
  if (dev.device_token[0]) {
    hn += snprintf(hdr + hn, sizeof(hdr) - (size_t)hn, "X-GameFun-Device-Token: %s\r\n",
                   dev.device_token);
  }
  if (body_len) {
    hn += snprintf(hdr + hn, sizeof(hdr) - (size_t)hn,
                   "Content-Type: application/json\r\nContent-Length: %zu\r\n", body_len);
  }
  hn += snprintf(hdr + hn, sizeof(hdr) - (size_t)hn, "\r\n");
  if (hn <= 0 || (size_t)hn >= sizeof(hdr)) {
    close(s);
    return NULL;
  }
  send_raw(s, hdr, (size_t)hn);
  if (body_len) send_raw(s, req_body, body_len);

  size_t cap = 64 * 1024, len = 0;
  char *buf = (char *)malloc(cap);
  if (!buf) {
    close(s);
    return NULL;
  }
  for (;;) {
    if (len + 4096 > cap) {
      cap *= 2;
      char *nbuf = (char *)realloc(buf, cap);
      if (!nbuf) break;
      buf = nbuf;
    }
    ssize_t n = read(s, buf + len, cap - len - 1);
    if (n <= 0) break;
    len += (size_t)n;
  }
  close(s);
  buf[len] = 0;

  if (out_status) {
    if (!strncmp(buf, "HTTP/", 5)) {
      const char *sp = strchr(buf, ' ');
      if (sp) *out_status = atoi(sp + 1);
    }
  }
  char *body = strstr(buf, "\r\n\r\n");
  if (!body) {
    free(buf);
    return strdup("{}");
  }
  body += 4;
  char *out = strdup(body);
  free(buf);
  return out ? out : strdup("{}");
}

static char *flask_json(const char *method, const char *api_path, const char *req_body,
                        int *out_status) {
  return flask_json_auth(method, api_path, req_body, NULL, out_status);
}

static int session_token(char *out, size_t n) {
  if (!out || n == 0) return 0;
  out[0] = 0;
  char *sess = load_or_default("session.json", "{\"bound\":false}");
  extract_string_field(sess, "token", out, n);
  free(sess);
  return out[0] != 0;
}

static void clean_token(const char *raw, char *out, size_t n) {
  size_t j = 0;
  for (size_t i = 0; raw && raw[i] && j + 1 < n; i++) {
    char c = raw[i];
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) out[j++] = c;
  }
  out[j] = 0;
}

static int path_is(const char *path, const char *want) {
  if (!path || !want) return 0;
  size_t n = strlen(want);
  if (!strncmp(path, want, n) && (path[n] == 0 || path[n] == '/' || path[n] == '?')) return 1;
  return 0;
}

static void debug_log_req(const char *method, const char *path, const char *body) {
  char line[1024];
  snprintf(line, sizeof(line), "%s %s body=%zu\n", method ? method : "?", path ? path : "?",
           body ? strlen(body) : 0);
  char pathbuf[PATH_MAX_LEN];
  data_path(pathbuf, sizeof(pathbuf), "http_debug.log");
  FILE *fp = fopen(pathbuf, "ab");
  if (!fp) return;
  fwrite(line, 1, strlen(line), fp);
  if (body && body[0]) {
    size_t n = strlen(body);
    if (n > 400) n = 400;
    fwrite(body, 1, n, fp);
    fwrite("\n", 1, 1, fp);
  }
  fclose(fp);
}

static int hex_nibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static void url_decode_inplace(const char *in, char *out, size_t n) {
  size_t o = 0;
  for (; in && *in && o + 1 < n; in++) {
    if (*in == '%' && hex_nibble(in[1]) >= 0 && hex_nibble(in[2]) >= 0) {
      out[o++] = (char)((hex_nibble(in[1]) << 4) | hex_nibble(in[2]));
      in += 2;
    } else if (*in == '+') {
      out[o++] = ' ';
    } else {
      out[o++] = *in;
    }
  }
  out[o] = 0;
}

static int query_get(const char *path_qs, const char *key, char *out, size_t n) {
  const char *q = path_qs ? strchr(path_qs, '?') : NULL;
  if (!q || !key || !out || n == 0) {
    if (out && n) out[0] = 0;
    return 0;
  }
  size_t klen = strlen(key);
  q++;
  while (*q) {
    const char *amp = strchr(q, '&');
    size_t seglen = amp ? (size_t)(amp - q) : strlen(q);
    if (seglen > klen && !strncmp(q, key, klen) && q[klen] == '=') {
      char raw[1024];
      size_t vlen = seglen - klen - 1;
      if (vlen >= sizeof(raw)) vlen = sizeof(raw) - 1;
      memcpy(raw, q + klen + 1, vlen);
      raw[vlen] = 0;
      url_decode_inplace(raw, out, n);
      return 1;
    }
    if (!amp) break;
    q = amp + 1;
  }
  out[0] = 0;
  return 0;
}

static uint32_t djb2_u32(const char *s) {
  uint32_t hash = 5381;
  for (; s && *s; s++) hash = ((hash << 5) + hash) + (unsigned char)*s;
  return hash;
}

static int cover_src_to_images_path(const char *src, char *out, size_t n) {
  if (!src || !src[0] || !out || n < 16) return 0;
  if (!strncmp(src, "/images/", 8)) {
    strncpy(out, src, n - 1);
    out[n - 1] = 0;
    return 1;
  }
  const char *p = src;
  if (!strncmp(p, "https://", 8))
    p += 8;
  else if (!strncmp(p, "http://", 7))
    p += 7;
  else
    return 0;
  while (*p && *p != '/') p++;
  if (strncmp(p, "/images/", 8) != 0) return 0;
  strncpy(out, p, n - 1);
  out[n - 1] = 0;
  return 1;
}

static void cover_cache_name(const char *src, char *out, size_t n) {
  char pathname[512] = "";
  const char *path = src ? src : "";
  if (!strncmp(path, "http://", 7) || !strncmp(path, "https://", 8)) {
    const char *slash = strchr(path + (*path == 'h' && path[4] == 's' ? 8 : 7), '/');
    if (slash) path = slash;
  }
  while (*path == '/') path++;
  size_t i = 0;
  int last_us = 1;
  for (; *path && *path != '?' && *path != '#' && i + 1 < sizeof(pathname); path++) {
    unsigned char c = (unsigned char)*path;
    int ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' ||
             c == '-' || c == '_';
    if (ok) {
      pathname[i++] = (char)c;
      last_us = 0;
    } else if (!last_us) {
      pathname[i++] = '_';
      last_us = 1;
    }
  }
  pathname[i] = 0;
  while (i > 0 && pathname[i - 1] == '_') pathname[--i] = 0;
  char *p = pathname;
  while (*p == '_') p++;
  if (p != pathname) memmove(pathname, p, strlen(p) + 1);
  const char *ext = "";
  {
    const char *dot = strrchr(pathname, '.');
    if (dot && (!strcmp(dot, ".jpg") || !strcmp(dot, ".jpeg") || !strcmp(dot, ".png") ||
                !strcmp(dot, ".webp") || !strcmp(dot, ".gif") || !strcmp(dot, ".JPG") ||
                !strcmp(dot, ".PNG"))) {
      ext = dot;
    }
  }
  if (strlen(pathname) > 160) {
    size_t elen = strlen(ext);
    size_t keep = 160 > elen ? 160 - elen : 1;
    pathname[keep] = 0;
    if (elen) strncat(pathname, ext, sizeof(pathname) - strlen(pathname) - 1);
  }
  if (!pathname[0]) snprintf(pathname, sizeof(pathname), "cover.jpg");
  snprintf(out, n, "%08x_%s", djb2_u32(src ? src : ""), pathname);
}

static int cover_name_ok(const char *name) {
  if (!name || !name[0] || strstr(name, "..") || strchr(name, '/') || strchr(name, '\\')) return 0;
  for (const char *p = name; *p; p++) {
    char c = *p;
    if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' ||
          c == '-' || c == '_'))
      return 0;
  }
  return 1;
}

static int send_cover_file(int fd, const char *path) {
  char *buf = NULL;
  size_t len = 0;
  if (read_file_max(path, &buf, &len, COVER_MAX) != 0) return 0;
  send_response_ex(fd, 200, "OK", mime_for(path), buf, len, "public, max-age=31536000");
  free(buf);
  return 1;
}

static int cache_fill_cover(const char *images_path, const char *dest) {
  if (!g_api_host[0] || g_api_port <= 0) return -1;
  char *buf = NULL;
  size_t len = 0;
  if (http_fetch_bytes_capped(g_api_host, g_api_port, images_path, &buf, &len, COVER_MAX) != 0)
    return -1;
  int rc = write_file_atomic(dest, buf, len);
  free(buf);
  return rc;
}

static void handle_cached_cover(int fd, const char *method, const char *path_qs,
                                const char *path_only) {
  if (!strcmp(method, "OPTIONS")) {
    send_response(fd, 204, "No Content", "text/plain", "", 0);
    return;
  }
  if (strcmp(method, "GET") && strcmp(method, "HEAD")) {
    send_json(fd, 405, "Method Not Allowed", "{\"error\":\"method\"}");
    return;
  }
  const char *name = path_only + strlen("/cache/covers/");
  if (!cover_name_ok(name)) {
    send_json(fd, 400, "Bad Request", "{\"error\":\"name\"}");
    return;
  }
  char dest[PATH_MAX_LEN];
  snprintf(dest, sizeof(dest), "%s/%s", g_cache_covers, name);
  struct stat st;
  char src_raw[1024] = "";
  char images_path[1024] = "";
  query_get(path_qs, "src", src_raw, sizeof(src_raw));
  int refresh = 0;
  {
    char rv[8] = "";
    if (query_get(path_qs, "refresh", rv, sizeof(rv)) && rv[0] == '1') refresh = 1;
  }
  if (!refresh && stat(dest, &st) == 0 && S_ISREG(st.st_mode)) {
    if (!send_cover_file(fd, dest)) send_json(fd, 404, "Not Found", "{\"error\":\"not_found\"}");
    return;
  }
  if (cover_src_to_images_path(src_raw, images_path, sizeof(images_path)) &&
      cache_fill_cover(images_path, dest) == 0) {
    if (!send_cover_file(fd, dest)) send_json(fd, 404, "Not Found", "{\"error\":\"not_found\"}");
    return;
  }
  if (stat(dest, &st) == 0 && S_ISREG(st.st_mode)) {
    if (!send_cover_file(fd, dest)) send_json(fd, 404, "Not Found", "{\"error\":\"not_found\"}");
    return;
  }
  send_json(fd, 404, "Not Found", "{\"error\":\"not_found\"}");
}

static void handle_client_api(int fd, const char *method, const char *path,
                              const char *body) {
  debug_log_req(method, path, body);

  if (!strcmp(method, "OPTIONS")) {
    send_response(fd, 204, "No Content", "text/plain", "", 0);
    return;
  }

  if (path_is(path, "/api/client/cache/home-list") && !strcmp(method, "GET")) {
    char list_path[PATH_MAX_LEN];
    join_path(list_path, sizeof(list_path), g_cache, "home-list.json");
    char *buf = NULL;
    size_t len = 0;
    if (read_file(list_path, &buf, &len) == 0 && buf) {
      send_response(fd, 200, "OK", "application/json; charset=utf-8", buf, len);
      free(buf);
      return;
    }
    send_json(fd, 200, "OK", "{\"games\":[]}");
    return;
  }
  if (path_is(path, "/api/client/cache/home-list") && !strcmp(method, "PUT")) {
    char list_path[PATH_MAX_LEN];
    join_path(list_path, sizeof(list_path), g_cache, "home-list.json");
    ensure_dir(g_cache);
    if (!body) body = "{\"games\":[]}";
    if (write_file_atomic(list_path, body, strlen(body)) != 0) {
      send_json(fd, 500, "Error", "{\"error\":\"cache_write\"}");
      return;
    }
    send_json(fd, 200, "OK", "{\"ok\":true}");
    return;
  }
  if (path_is(path, "/api/client/cache/cover") && !strcmp(method, "PUT")) {
    char url[1024] = "";
    char images_path[1024] = "";
    char name[220] = "";
    char dest[PATH_MAX_LEN];
    if (body) extract_string_field(body, "url", url, sizeof(url));
    if (!cover_src_to_images_path(url, images_path, sizeof(images_path))) {
      send_json(fd, 400, "Bad Request", "{\"error\":\"url_invalid\"}");
      return;
    }
    ensure_dir(g_cache);
    ensure_dir(g_cache_covers);
    cover_cache_name(url, name, sizeof(name));
    snprintf(dest, sizeof(dest), "%s/%s", g_cache_covers, name);
    if (cache_fill_cover(images_path, dest) != 0) {
      send_json(fd, 502, "Bad Gateway", "{\"error\":\"cover_fetch_failed\"}");
      return;
    }
    send_json(fd, 200, "OK", "{\"ok\":true}");
    return;
  }

  /* 调试探针：前端可用来确认是否打到本机边车 */
  if (path_is(path, "/api/client/debug") && !strcmp(method, "GET")) {
    edge_device_t dev;
    ensure_device(&dev);
    char out[768];
    snprintf(out, sizeof(out),
             "{\"ok\":true,\"edge\":\"login-v3\",\"api_origin\":\"%s\","
             "\"api_host\":\"%s\",\"api_port\":%d,\"device_id\":\"%s\","
             "\"device_label\":\"%s\",\"root\":\"%s\"}",
             g_api_origin, g_api_host, g_api_port, dev.device_id, dev.device_label, g_root);
    send_json(fd, 200, "OK", out);
    return;
  }

  /* ---- 仅改上游地址（登录后连不上时可换 IP/端口）---- */
  if (path_is(path, "/api/client/api-origin") && !strcmp(method, "GET")) {
    char out[512];
    snprintf(out, sizeof(out),
             "{\"api_origin\":\"%s\",\"default_api_origin\":\"%s\",\"configured\":%s}",
             g_api_origin, GAMEFUN_DEFAULT_API_ORIGIN, g_api_origin[0] ? "true" : "false");
    send_json(fd, 200, "OK", out);
    return;
  }
  if (path_is(path, "/api/client/api-origin") && !strcmp(method, "PUT")) {
    char origin_raw[ORIGIN_MAX] = "";
    if (body) extract_string_field(body, "api_origin", origin_raw, sizeof(origin_raw));
    if (!origin_raw[0] || set_api_origin_from_raw(origin_raw) != 0) {
      send_json(fd, 400, "Bad Request", "{\"error\":\"api_origin_invalid\"}");
      return;
    }
    char out[320];
    snprintf(out, sizeof(out), "{\"ok\":true,\"api_origin\":\"%s\"}", g_api_origin);
    send_json(fd, 200, "OK", out);
    return;
  }

  if (path_is(path, "/api/client/settings") && !strcmp(method, "GET")) {
    char token[64] = "";
    char cfg_path[PATH_MAX_LEN];
    char *cfg = NULL;
    join_path(cfg_path, sizeof(cfg_path), g_root, "config.json");
    if (read_file(cfg_path, &cfg, NULL) == 0 && cfg) {
      extract_string_field(cfg, "license_token", token, sizeof(token));
      free(cfg);
    }
    if (!token[0]) {
      char *sess = NULL;
      char sess_path[PATH_MAX_LEN];
      data_path(sess_path, sizeof(sess_path), "session.json");
      if (read_file(sess_path, &sess, NULL) == 0 && sess) {
        extract_string_field(sess, "token", token, sizeof(token));
        free(sess);
      }
    }
    char out[640];
    snprintf(out, sizeof(out), "{\"api_origin\":\"%s\",\"token\":\"%s\"}", g_api_origin, token);
    send_json(fd, 200, "OK", out);
    return;
  }
  if (path_is(path, "/api/client/settings") && !strcmp(method, "PUT")) {
    char origin_raw[ORIGIN_MAX] = "";
    char token_raw[64] = "";
    char token[32] = "";
    if (body) {
      extract_string_field(body, "api_origin", origin_raw, sizeof(origin_raw));
      extract_string_field(body, "token", token_raw, sizeof(token_raw));
    }
    if (!origin_raw[0] || set_api_origin_from_raw(origin_raw) != 0) {
      send_json(fd, 400, "Bad Request", "{\"error\":\"api_origin_invalid\"}");
      return;
    }
    clean_token(token_raw, token, sizeof(token));
    if (token[0] && strlen(token) != 8) {
      send_json(fd, 400, "Bad Request", "{\"error\":\"license_missing\"}");
      return;
    }
    if (token[0] && rewrite_root_config(token) != 0) {
      send_json(fd, 500, "Error", "{\"error\":\"config_write\"}");
      return;
    }
    char out[640];
    snprintf(out, sizeof(out), "{\"ok\":true,\"api_origin\":\"%s\",\"token\":\"%s\"}", g_api_origin,
             token);
    send_json(fd, 200, "OK", out);
    return;
  }

  /* ---- bootstrap / login（对齐 Node local-favorites.js）---- */
  if (path_is(path, "/api/client/bootstrap") && !strcmp(method, "GET")) {
    edge_device_t dev;
    ensure_device(&dev);
    char *sess = load_or_default("session.json", "{\"bound\":false,\"license\":null}");
    int bound = extract_bool_field(sess, "bound");
    char token[64] = "";
    extract_string_field(sess, "token", token, sizeof(token));
    /* GET 启动路径禁止同步云端 bind：上游卡住会堵死单线程边车，WebView 白屏进不了 offline */
    char out[1024];
    snprintf(out, sizeof(out),
             "{\"api_origin\":\"%s\",\"default_api_origin\":\"%s\","
             "\"device_id\":\"%s\",\"device_label\":\"%s\",\"configured\":%s,"
             "\"ready\":%s,\"bound\":%s,\"license\":%s}",
             g_api_origin, GAMEFUN_DEFAULT_API_ORIGIN, dev.device_id, dev.device_label,
             g_api_origin[0] ? "true" : "false",
             (bound && token[0]) ? "true" : "false",
             (bound && token[0]) ? "true" : "false",
             (bound && token[0]) ? "{\"id\":\"local\",\"name\":\"PS5\",\"status\":\"active\","
                                   "\"status_label\":\"有效\",\"token_hint\":\"****\"}"
                                 : "null");
    free(sess);
    send_json(fd, 200, "OK", out);
    return;
  }

  if (path_is(path, "/api/client/login-preview") && !strcmp(method, "POST")) {
    char origin_raw[ORIGIN_MAX] = "";
    char token_raw[64] = "";
    char token[32] = "";
    if (body) {
      extract_string_field(body, "api_origin", origin_raw, sizeof(origin_raw));
      extract_string_field(body, "token", token_raw, sizeof(token_raw));
    }
    clean_token(token_raw, token, sizeof(token));
    if (!origin_raw[0] || set_api_origin_from_raw(origin_raw) != 0) {
      send_json(fd, 400, "Bad Request", "{\"error\":\"api_origin_invalid\"}");
      return;
    }
    if (strlen(token) != 8) {
      send_json(fd, 400, "Bad Request", "{\"error\":\"license_missing\"}");
      return;
    }
    edge_device_t dev;
    ensure_device(&dev);
    char reqb[512];
    snprintf(reqb, sizeof(reqb),
             "{\"token\":\"%s\",\"device_id\":\"%s\",\"device_label\":\"%s\"}", token,
             dev.device_id, dev.device_label);
    int status = 0;
    char *resp = flask_json("POST", "/api/licenses/login-preview", reqb, &status);
    if (!resp) {
      send_json(fd, 502, "Bad Gateway", "{\"error\":\"api_unavailable\"}");
      return;
    }
    if (status < 200 || status >= 300) {
      /* forward cloud error JSON */
      send_json(fd, status > 0 ? status : 502, "Error", resp);
      free(resp);
      return;
    }
    /* reshape to frontend LoginGate expectations */
    char username[128] = "";
    extract_string_field(resp, "username", username, sizeof(username));
    int already = extract_bool_field(resp, "already_bound");
    char out[1536];
    snprintf(out, sizeof(out),
             "{\"ok\":true,\"api_origin\":\"%s\",\"token\":\"%s\",\"username\":\"%s\","
             "\"device_id\":\"%s\",\"device_label\":\"%s\",\"already_bound\":%s,"
             "\"license\":%s}",
             g_api_origin, token, username[0] ? username : "", dev.device_id, dev.device_label,
             already ? "true" : "false",
             strstr(resp, "\"license\"") ? "true" : "null");
    /* Prefer embedding original license object when present */
    const char *lic = strstr(resp, "\"license\"");
    if (lic) {
      const char *brace = strchr(lic, '{');
      if (brace) {
        int depth = 0;
        const char *p = brace;
        for (; *p; p++) {
          if (*p == '{') depth++;
          else if (*p == '}') {
            depth--;
            if (depth == 0) {
              p++;
              break;
            }
          }
        }
        size_t lic_len = (size_t)(p - brace);
        if (lic_len > 0 && lic_len < 1200) {
          snprintf(out, sizeof(out),
                   "{\"ok\":true,\"api_origin\":\"%s\",\"token\":\"%s\",\"username\":\"%s\","
                   "\"device_id\":\"%s\",\"device_label\":\"%s\",\"already_bound\":%s,"
                   "\"license\":%.*s}",
                   g_api_origin, token, username[0] ? username : "", dev.device_id,
                   dev.device_label, already ? "true" : "false", (int)lic_len, brace);
        }
      }
    }
    free(resp);
    send_json(fd, 200, "OK", out);
    return;
  }

  if (path_is(path, "/api/client/bootstrap") && !strcmp(method, "PUT")) {
    char origin_raw[ORIGIN_MAX] = "";
    char token_raw[64] = "";
    char token[32] = "";
    if (body) {
      extract_string_field(body, "api_origin", origin_raw, sizeof(origin_raw));
      extract_string_field(body, "token", token_raw, sizeof(token_raw));
    }
    clean_token(token_raw, token, sizeof(token));
    if (!origin_raw[0] || set_api_origin_from_raw(origin_raw) != 0) {
      send_json(fd, 400, "Bad Request", "{\"error\":\"api_origin_invalid\"}");
      return;
    }
    if (strlen(token) != 8) {
      send_json(fd, 400, "Bad Request", "{\"error\":\"license_missing\"}");
      return;
    }
    edge_device_t dev;
    ensure_device(&dev);
    char reqb[640];
    snprintf(reqb, sizeof(reqb),
             "{\"token\":\"%s\",\"device_id\":\"%s\",\"device_token\":\"%s\","
             "\"device_label\":\"%s\"}",
             token, dev.device_id, dev.device_token, dev.device_label);
    int status = 0;
    char *resp = flask_json("POST", "/api/licenses/bind", reqb, &status);
    if (!resp) {
      send_json(fd, 502, "Bad Gateway", "{\"error\":\"api_unavailable\"}");
      return;
    }
    if (status < 200 || status >= 300) {
      send_json(fd, status > 0 ? status : 502, "Error", resp);
      free(resp);
      return;
    }
    char name[128] = "PS5";
    char hint[32] = "";
    extract_string_field(resp, "name", name, sizeof(name));
    extract_string_field(resp, "token_hint", hint, sizeof(hint));
    if (!hint[0]) strncpy(hint, token, sizeof(hint) - 1);
    char sess[768];
    snprintf(sess, sizeof(sess),
             "{\"bound\":true,\"token\":\"%s\",\"license\":{\"name\":\"%s\","
             "\"token_hint\":\"%s\",\"status\":\"active\",\"status_label\":\"有效\"},"
             "\"device_id\":\"%s\",\"games\":[],\"pending\":0}",
             token, name[0] ? name : "User", hint, dev.device_id);
    /* try pull name from nested license */
    const char *lic = strstr(resp, "\"license\"");
    if (lic) {
      char lname[128] = "";
      extract_string_field(lic, "name", lname, sizeof(lname));
      if (lname[0]) {
        snprintf(sess, sizeof(sess),
                 "{\"bound\":true,\"token\":\"%s\",\"license\":{\"name\":\"%s\","
                 "\"token_hint\":\"%s\",\"status\":\"active\",\"status_label\":\"有效\"},"
                 "\"device_id\":\"%s\",\"games\":[],\"pending\":0}",
                 token, lname, hint, dev.device_id);
      }
    }
    save_data("session.json", sess);
    free(resp);
    char out[1024];
    snprintf(out, sizeof(out),
             "{\"ready\":true,\"bound\":true,\"api_origin\":\"%s\","
             "\"device_id\":\"%s\",\"device_label\":\"%s\",\"license\":{\"name\":\"%s\","
             "\"token_hint\":\"%s\",\"status\":\"active\",\"status_label\":\"有效\"}}",
             g_api_origin, dev.device_id, dev.device_label, name[0] ? name : "User", hint);
    send_json(fd, 200, "OK", out);
    return;
  }

  /* session — shapes match Node local-favorites.js */
  if (!strcmp(path, "/api/client/session") && !strcmp(method, "GET")) {
    char *s = load_or_default("session.json", "{\"bound\":false,\"license\":null}");
    send_json(fd, 200, "OK", s);
    free(s);
    return;
  }
  if (!strcmp(path, "/api/client/session") && !strcmp(method, "PUT")) {
    char token[128] = "";
    if (body) extract_string_field(body, "token", token, sizeof(token));
    if (!token[0]) {
      send_json(fd, 400, "Bad Request", "{\"error\":\"license_missing\"}");
      return;
    }
    char buf[768];
    snprintf(buf, sizeof(buf),
             "{\"bound\":true,\"license\":{\"id\":\"local\",\"name\":\"Local\","
             "\"token_hint\":\"%.16s\",\"status\":\"active\",\"status_label\":\"本机边车\"},"
             "\"games\":[],\"pending\":0}",
             token);
    save_data("session.json", buf);
    {
      char *f = load_or_default("favorites.json", "{\"games\":[]}");
      free(f);
      char *w = load_or_default("wishlists.json", "{\"games\":[]}");
      free(w);
    }
    send_json(fd, 200, "OK", buf);
    return;
  }
  if (!strcmp(path, "/api/client/session") && !strcmp(method, "DELETE")) {
    save_data("session.json", "{\"bound\":false,\"license\":null,\"games\":[]}");
    send_json(fd, 200, "OK", "{\"bound\":false,\"license\":null,\"games\":[]}");
    return;
  }

  /* favorites / wishlists: {"games":[...]} */
  const char *store = NULL;
  int is_fav = 0;
  if (!strncmp(path, "/api/client/favorites", 21)) {
    store = "favorites.json";
    is_fav = 1;
  }
  if (!strncmp(path, "/api/client/wishlists", 21)) store = "wishlists.json";

  if (store && (!strcmp(path, "/api/client/favorites") || !strcmp(path, "/api/client/wishlists"))) {
    if (!strcmp(method, "GET")) {
      char *sess = load_or_default("session.json", "{\"bound\":false}");
      int bound = strstr(sess, "\"bound\":true") != NULL;
      free(sess);
      char *games = load_or_default(store, "{\"games\":[]}");
      /* wrap with bound/license */
      char *out = (char *)malloc(strlen(games) + 256);
      if (!out) {
        free(games);
        send_json(fd, 500, "Error", "{\"error\":\"oom\"}");
        return;
      }
      const char *arr = strchr(games, '[');
      if (!arr) arr = "[]";
      if (bound) {
        snprintf(out, strlen(games) + 256,
                 "{\"bound\":true,\"license\":{\"id\":\"local\",\"name\":\"Local\","
                 "\"status\":\"active\",\"status_label\":\"本机边车\"},\"games\":%s,\"pending\":0}",
                 arr);
      } else {
        snprintf(out, strlen(games) + 256,
                 "{\"bound\":false,\"license\":null,\"games\":[],\"pending\":0}");
      }
      /* fix double-wrap if games file already has games key — extract array only */
      if (arr[0] == '[') {
        /* find matching close: use rest of file from [ */
        char *copy = strdup(arr);
        /* truncate after last ] */
        char *rb = strrchr(copy, ']');
        if (rb) rb[1] = 0;
        if (bound) {
          snprintf(out, strlen(games) + 256,
                   "{\"bound\":true,\"license\":{\"id\":\"local\",\"name\":\"Local\","
                   "\"status\":\"active\",\"status_label\":\"本机边车\"},\"games\":%s,\"pending\":0}",
                   copy);
        }
        free(copy);
      }
      send_json(fd, 200, "OK", out);
      free(out);
      free(games);
      return;
    }
    if (!strcmp(method, "POST") && body) {
      long id = 0;
      extract_int_field(body, "id", &id);
      char title[200] = "", cover[500] = "", platform[32] = "", plat_label[64] = "";
      extract_string_field(body, "title", title, sizeof(title));
      extract_string_field(body, "cover_url", cover, sizeof(cover));
      extract_string_field(body, "platform", platform, sizeof(platform));
      extract_string_field(body, "platform_label", plat_label, sizeof(plat_label));
      char *cur = load_or_default(store, "{\"games\":[]}");
      char item[1200];
      size_t off = 0;
      off += (size_t)snprintf(item + off, sizeof(item) - off, "{\"id\":%ld,\"title\":\"", id);
      json_escape_append(item, sizeof(item), &off, title);
      off += (size_t)snprintf(item + off, sizeof(item) - off, "\",\"cover_url\":\"");
      json_escape_append(item, sizeof(item), &off, cover);
      off += (size_t)snprintf(item + off, sizeof(item) - off, "\",\"platform\":\"");
      json_escape_append(item, sizeof(item), &off, platform);
      off += (size_t)snprintf(item + off, sizeof(item) - off, "\",\"platform_label\":\"");
      json_escape_append(item, sizeof(item), &off, plat_label);
      off += (size_t)snprintf(item + off, sizeof(item) - off, "\",\"synced\":false}");

      char *out = (char *)malloc(strlen(cur) + strlen(item) + 64);
      if (!out) {
        free(cur);
        send_json(fd, 500, "Error", "{\"error\":\"oom\"}");
        return;
      }
      const char *bracket = strchr(cur, '[');
      if (!bracket) {
        snprintf(out, strlen(cur) + strlen(item) + 64, "{\"games\":[%s]}", item);
      } else {
        size_t head = (size_t)(bracket - cur + 1);
        int empty = bracket[1] == ']';
        memcpy(out, cur, head);
        out[head] = 0;
        strcat(out, item);
        if (!empty) strcat(out, ",");
        strcat(out, bracket + 1);
      }
      save_data(store, out);
      /* response: echo list wrapped */
      char *resp = (char *)malloc(strlen(out) + 200);
      const char *arr = strchr(out, '[');
      if (!arr) arr = "[]";
      snprintf(resp, strlen(out) + 200,
               "{\"bound\":true,\"license\":{\"id\":\"local\",\"name\":\"Local\"},"
               "\"games\":%s,\"pending\":0,\"%s\":true}",
               arr, is_fav ? "favorited" : "wished");
      /* fix games array extraction */
      {
        char *copy = strdup(arr);
        char *rb = copy ? strrchr(copy, ']') : NULL;
        if (rb) rb[1] = 0;
        snprintf(resp, strlen(out) + 200,
                 "{\"bound\":true,\"license\":{\"id\":\"local\",\"name\":\"Local\"},"
                 "\"games\":%s,\"pending\":0}",
                 copy ? copy : "[]");
        free(copy);
      }
      send_json(fd, 200, "OK", resp);
      free(resp);
      free(out);
      free(cur);
      return;
    }
  }

  if (store && (strstr(path, "/favorites/") || strstr(path, "/wishlists/"))) {
    const char *slash = strrchr(path, '/');
    long id = slash ? strtol(slash + 1, NULL, 10) : 0;
    if (!strcmp(method, "GET")) {
      char *s = load_or_default(store, "{\"games\":[]}");
      char idpat[32];
      snprintf(idpat, sizeof(idpat), "\"id\":%ld", id);
      int found = strstr(s, idpat) != NULL;
      free(s);
      if (is_fav)
        send_json(fd, 200, "OK", found ? "{\"favorited\":true}" : "{\"favorited\":false}");
      else
        send_json(fd, 200, "OK", found ? "{\"wished\":true}" : "{\"wished\":false}");
      return;
    }
    if (!strcmp(method, "DELETE")) {
      char *s = load_or_default(store, "{\"games\":[]}");
      char idpat[48];
      snprintf(idpat, sizeof(idpat), "\"id\":%ld", id);
      char *hit = strstr(s, idpat);
      if (hit) {
        char *start = hit;
        while (start > s && *start != '{') start--;
        char *end = strchr(hit, '}');
        if (end) {
          end++;
          if (*end == ',') end++;
          else if (start > s && *(start - 1) == ',') {
            start--;
          }
          memmove(start, end, strlen(end) + 1);
          save_data(store, s);
        }
      }
      free(s);
      send_json(fd, 200, "OK",
                is_fav ? "{\"favorited\":false,\"games\":[],\"pending\":0}"
                       : "{\"wished\":false,\"games\":[],\"pending\":0}");
      return;
    }
  }

  /* ShadowMountPlus 已安装 Title ID → 详情页「重新安装」 */
  if (!strcmp(path, "/api/client/installed") && !strcmp(method, "GET")) {
    char *json = build_installed_list_json();
    if (!json) {
      send_json(fd, 500, "Error", "{\"error\":\"installed_scan_failed\"}");
      return;
    }
    send_json(fd, 200, "OK", json);
    free(json);
    return;
  }
  if (!strcmp(path, "/api/client/installed/check") && !strcmp(method, "POST")) {
    char *json = build_installed_check_json(body);
    if (!json) {
      send_json(fd, 500, "Error", "{\"error\":\"installed_check_failed\"}");
      return;
    }
    send_json(fd, 200, "OK", json);
    free(json);
    return;
  }

  if (!strcmp(path, "/api/client/storage") && !strcmp(method, "GET")) {
    char *json = build_storage_json();
    if (!json) {
      send_json(fd, 500, "Error", "{\"error\":\"storage_probe_failed\"}");
      return;
    }
    send_json(fd, 200, "OK", json);
    free(json);
    return;
  }
  if (!strcmp(path, "/api/client/storage/selection") && !strcmp(method, "PUT")) {
    if (body && body[0]) save_data("storage-pref.json", body);
    char *json = build_storage_json();
    if (!json) {
      send_json(fd, 500, "Error", "{\"error\":\"storage_probe_failed\"}");
      return;
    }
    send_json(fd, 200, "OK", json);
    free(json);
    return;
  }

  if (!strcmp(path, "/api/client/inbox/summary") && !strcmp(method, "GET")) {
    char *doc = load_downloads_doc();
    int active = 0;
    if (doc) {
      const char *p = doc;
      while ((p = strstr(p, "\"status\":\"")) != NULL) {
        p += 10;
        if (!strncmp(p, "queued\"", 7) || !strncmp(p, "downloading\"", 12) ||
            !strncmp(p, "waiting_channel\"", 16) || !strncmp(p, "paused\"", 7))
          active++;
      }
      free(doc);
    }
    char out[128];
    snprintf(out, sizeof(out),
             "{\"downloads\":%d,\"downloads_active\":%d,\"notifications\":0,\"unread\":0}",
             active, active);
    send_json(fd, 200, "OK", out);
    return;
  }
  if (!strcmp(path, "/api/client/notifications") && !strcmp(method, "GET")) {
    send_json(fd, 200, "OK", "{\"items\":[]}");
    return;
  }
  if (!strncmp(path, "/api/client/notifications", 25) && !strcmp(method, "POST")) {
    send_json(fd, 200, "OK", "{\"ok\":true}");
    return;
  }
  if (!strcmp(path, "/api/client/downloads") && !strcmp(method, "GET")) {
    g_dl_wake = 1;
    char *doc = load_downloads_doc();
    if (!doc) {
      send_json(fd, 200, "OK", "{\"items\":[],\"temp_suffix\":\".gamefun\"}");
      return;
    }
    send_json(fd, 200, "OK", doc);
    free(doc);
    return;
  }
  if (!strcmp(path, "/api/client/download") && !strcmp(method, "POST")) {
    int code = 500;
    const char *status = "Error";
    char *json = build_download_response(body, &code, &status);
    if (!json) {
      send_json(fd, 500, "Error", "{\"error\":\"download_failed\"}");
      return;
    }
    send_json(fd, code, status, json);
    free(json);
    return;
  }
  if (!strcmp(path, "/api/client/edge-info") && !strcmp(method, "GET")) {
    char json[640];
    const char *stamp = store_embed_stamp();
    snprintf(json, sizeof(json),
             "{\"edge\":\"gamefun-boot\",\"port\":%d,\"stamp\":\"%s\","
             "\"storage\":\"statfs\",\"download\":\"worker\","
             "\"features\":[\"storage\",\"selectable\",\"free_bytes\","
             "\"downloads_queue\",\"content_fetch\"]}",
             GAMEFUN_HTTP_PORT, stamp && stamp[0] ? stamp : "");
    send_json(fd, 200, "OK", json);
    return;
  }
  /* POST /api/client/downloads/kick — 强制唤醒下载泵（解开卡住的 busy） */
  if (!strcmp(path, "/api/client/downloads/kick") && !strcmp(method, "POST")) {
    download_worker_force_kick();
    send_json(fd, 200, "OK", "{\"ok\":true,\"kicked\":true}");
    return;
  }
  /* POST /api/client/downloads/clear-finished — 只清已下载并安装完成的 */
  if (!strcmp(path, "/api/client/downloads/clear-finished") && !strcmp(method, "POST")) {
    char *doc = load_downloads_doc();
    if (!doc) {
      send_json(fd, 200, "OK", "{\"items\":[],\"temp_suffix\":\".gamefun\",\"removed\":0}");
      return;
    }
    const char *items = strstr(doc, "\"items\"");
    const char *arr = items ? strchr(items, '[') : NULL;
    if (!arr) {
      free(doc);
      send_json(fd, 500, "Error", "{\"error\":\"queue_failed\"}");
      return;
    }
    size_t cap = strlen(doc) + 8;
    char *out = (char *)malloc(cap);
    if (!out) {
      free(doc);
      send_json(fd, 500, "Error", "{\"error\":\"queue_failed\"}");
      return;
    }
    size_t head = (size_t)(arr - doc) + 1;
    memcpy(out, doc, head);
    size_t off = head;
    int removed = 0;
    int kept = 0;
    const char *cur = arr + 1;
    while (*cur) {
      while (*cur && (gf_isspace((unsigned char)*cur) || *cur == ',')) cur++;
      if (*cur == ']' || !*cur) break;
      if (*cur != '{') break;
      int depth = 0;
      const char *start = cur;
      for (; *cur; cur++) {
        if (*cur == '{') depth++;
        else if (*cur == '}') {
          depth--;
          if (depth == 0) {
            cur++;
            break;
          }
        }
      }
      size_t ilen = (size_t)(cur - start);
      char *obj = (char *)malloc(ilen + 1);
      if (!obj) break;
      memcpy(obj, start, ilen);
      obj[ilen] = 0;
      if (download_item_is_clearable(obj)) {
        removed++;
      } else {
        if (kept) {
          if (off + 1 >= cap) {
            cap *= 2;
            char *n = (char *)realloc(out, cap);
            if (!n) {
              free(obj);
              break;
            }
            out = n;
          }
          out[off++] = ',';
        }
        if (off + ilen + 8 >= cap) {
          cap = off + ilen + 64;
          char *n = (char *)realloc(out, cap);
          if (!n) {
            free(obj);
            break;
          }
          out = n;
        }
        memcpy(out + off, obj, ilen);
        off += ilen;
        kept++;
      }
      free(obj);
    }
    const char *suffix = "],\"temp_suffix\":\".gamefun\"}";
    /* 尽量保留原 temp_suffix */
    const char *ts = strstr(doc, "\"temp_suffix\"");
    if (ts) {
      /* 从原 doc 的 items 数组后截尾 */
      const char *close = strchr(arr, ']');
      if (close) suffix = close;
    }
    size_t slen = strlen(suffix);
    if (off + slen + 1 >= cap) {
      char *n = (char *)realloc(out, off + slen + 1);
      if (n) {
        out = n;
        cap = off + slen + 1;
      }
    }
    memcpy(out + off, suffix, slen + 1);
    free(doc);
    save_downloads_doc(out);
    send_json(fd, 200, "OK", out);
    free(out);
    (void)removed;
    return;
  }
  /* POST /api/client/downloads/:id/pause|resume|cancel|reinstall-addons */
  if (!strncmp(path, "/api/client/downloads/", 22) && !strcmp(method, "POST")) {
    const char *rest = path + 22;
    const char *slash = strchr(rest, '/');
    char id[80] = "";
    if (slash && (size_t)(slash - rest) < sizeof(id)) {
      memcpy(id, rest, (size_t)(slash - rest));
      id[slash - rest] = 0;
    }
    /* 取消：先停任务并移出队列（立刻回包），再清理临时文件，避免大目录删除拖超时 */
    if (id[0] && slash && !strcmp(slash, "/cancel")) {
      const char *is = NULL, *ie = NULL;
      char *doc = load_downloads_doc();
      char status[32] = "";
      char temp_path[PATH_MAX_LEN] = "";
      char final_path[PATH_MAX_LEN] = "";
      if (!doc || downloads_find_item(doc, id, &is, &ie) != 0) {
        free(doc);
        send_json(fd, 404, "Not Found", "{\"error\":\"queue_item_not_found\"}");
        return;
      }
      extract_string_field(is, "status", status, sizeof(status));
      extract_string_field(is, "temp_path", temp_path, sizeof(temp_path));
      extract_string_field(is, "final_path", final_path, sizeof(final_path));
      if (!strcmp(status, "done")) {
        free(doc);
        send_json(fd, 400, "Bad Request", "{\"error\":\"not_cancellable\",\"status\":\"done\"}");
        return;
      }
      if (g_dl_active_id[0] && !strcmp(g_dl_active_id, id)) g_dl_pause_flag = 1;
      if (downloads_remove_span(&doc, is, ie) != 0) {
        free(doc);
        send_json(fd, 500, "Error", "{\"error\":\"queue_failed\"}");
        return;
      }
      save_downloads_doc(doc);
      send_json(fd, 200, "OK", doc);
      free(doc);
      /* 回包后再删半成品，避免宇宙机器人这类大包清理卡住前端 */
      download_cleanup_artifacts(temp_path, final_path, strcmp(status, "done") != 0);
      if (g_dl_active_id[0] && !strcmp(g_dl_active_id, id)) g_dl_wake = 1;
      return;
    }
    if (id[0] && slash && (!strcmp(slash, "/pause") || !strcmp(slash, "/resume"))) {
      int do_pause = !strcmp(slash, "/pause");
      const char *is = NULL, *ie = NULL;
      char *doc = load_downloads_doc();
      unsigned long long bytes_done = 0, bytes_total = 0;
      double progress = 0;
      if (!doc || downloads_find_item(doc, id, &is, &ie) != 0) {
        free(doc);
        send_json(fd, 404, "Not Found", "{\"error\":\"queue_item_not_found\"}");
        return;
      }
      {
        long bd = 0, bt = 0;
        extract_int_field(is, "bytes_done", &bd);
        extract_int_field(is, "bytes_total", &bt);
        bytes_done = bd > 0 ? (unsigned long long)bd : 0;
        bytes_total = bt > 0 ? (unsigned long long)bt : 0;
        if (bytes_total > 0)
          progress = 100.0 * (double)bytes_done / (double)bytes_total;
      }
      free(doc);
      if (do_pause) {
        if (g_dl_active_id[0] && !strcmp(g_dl_active_id, id)) g_dl_pause_flag = 1;
        downloads_patch_item_progress(id, "paused", progress, bytes_done, bytes_total, 0, "",
                                      "已暂停", NULL);
        send_json(fd, 200, "OK", "{\"ok\":true,\"status\":\"paused\"}");
      } else {
        downloads_patch_item_progress(id, "queued", progress, bytes_done, bytes_total, 0, "", "",
                                      NULL);
        g_dl_wake = 1;
        send_json(fd, 200, "OK", "{\"ok\":true,\"status\":\"queued\",\"resume\":true}");
      }
      return;
    }
    /* 本体已成功时：仅重试失败的 DLC/插件 PKG */
    if (id[0] && slash && !strcmp(slash, "/reinstall-addons")) {
      const char *is = NULL, *ie = NULL;
      char *doc = load_downloads_doc();
      char paths_raw[1600] = "";
      char status[32] = "";
      unsigned long long bytes_done = 0, bytes_total = 0;
      char final_path[400] = "";
      if (!doc || downloads_find_item(doc, id, &is, &ie) != 0) {
        free(doc);
        send_json(fd, 404, "Not Found", "{\"error\":\"queue_item_not_found\"}");
        return;
      }
      extract_string_field(is, "status", status, sizeof(status));
      extract_string_field(is, "addon_fail_paths", paths_raw, sizeof(paths_raw));
      extract_string_field(is, "final_path", final_path, sizeof(final_path));
      {
        long bd = 0, bt = 0;
        extract_int_field(is, "bytes_done", &bd);
        extract_int_field(is, "bytes_total", &bt);
        bytes_done = bd > 0 ? (unsigned long long)bd : 0;
        bytes_total = bt > 0 ? (unsigned long long)bt : 0;
      }
      int install_ok = extract_bool_field(is, "install_ok");
      free(doc);
      if (strcmp(status, "done") != 0 || !install_ok) {
        send_json(fd, 400, "Bad Request", "{\"error\":\"addons_reinstall_requires_main_ok\"}");
        return;
      }
      if (!paths_raw[0]) {
        send_json(fd, 400, "Bad Request", "{\"error\":\"no_addon_failures\"}");
        return;
      }
      if (g_dl_busy) {
        send_json(fd, 409, "Conflict", "{\"error\":\"download_busy\"}");
        return;
      }
      g_dl_busy = 1;
      snprintf(g_dl_active_id, sizeof(g_dl_active_id), "%s", id);
      downloads_patch_item_progress_ex(id, "done", 100.0, bytes_done,
                                       bytes_total > 0 ? bytes_total : bytes_done, 0, "",
                                       "正在重装 DLC/插件…", NULL, 1, NULL, NULL);

      char still_paths[1600] = "";
      char still_reason[500] = "";
      int tried = 0, ok_n = 0;
      const char *cur = paths_raw;
      while (*cur) {
        while (*cur == '|' || gf_isspace((unsigned char)*cur)) cur++;
        if (!*cur) break;
        const char *start = cur;
        while (*cur && *cur != '|') cur++;
        size_t plen = (size_t)(cur - start);
        if (plen == 0 || plen >= PATH_MAX_LEN) continue;
        char pkg_path[PATH_MAX_LEN];
        memcpy(pkg_path, start, plen);
        pkg_path[plen] = 0;
        tried++;
        const char *leaf = strrchr(pkg_path, '/');
        leaf = leaf ? leaf + 1 : pkg_path;
        char one[256] = "";
        downloads_patch_item_progress(id, "done", 100.0, bytes_done,
                                      bytes_total > 0 ? bytes_total : bytes_done, 0, "",
                                      "正在重装附加 PKG", pkg_path);
        struct stat st;
        int ok = 0;
        if (stat(pkg_path, &st) != 0 || !S_ISREG(st.st_mode)) {
          snprintf(one, sizeof(one), "源 PKG 已不存在");
        } else {
          ok = run_pkgmanager_install(pkg_path, one, sizeof(one));
        }
        if (ok) {
          ok_n++;
        } else {
          if (still_paths[0]) {
            size_t used = strlen(still_paths);
            if (used + 1 + strlen(pkg_path) < sizeof(still_paths)) {
              still_paths[used] = '|';
              snprintf(still_paths + used + 1, sizeof(still_paths) - used - 1, "%s", pkg_path);
            }
          } else {
            snprintf(still_paths, sizeof(still_paths), "%s", pkg_path);
          }
          {
            char piece[220] = "";
            snprintf(piece, sizeof(piece), "%s：%s", leaf, one[0] ? one : "安装失败");
            if (!still_reason[0]) {
              snprintf(still_reason, sizeof(still_reason), "%s", piece);
            } else {
              size_t used = strlen(still_reason);
              if (used + 2 + strlen(piece) < sizeof(still_reason)) {
                snprintf(still_reason + used, sizeof(still_reason) - used, "；%s", piece);
              }
            }
          }
        }
      }

      char done_msg[400] = "";
      if (tried <= 0) {
        snprintf(done_msg, sizeof(done_msg), "本体已安装成功；没有可重试的附加 PKG");
      } else if (!still_paths[0]) {
        snprintf(done_msg, sizeof(done_msg), "本体已安装成功；附加内容已全部重装（%d）", ok_n);
      } else {
        snprintf(done_msg, sizeof(done_msg), "本体已安装成功；DLC/插件仍有 %d 个未装上",
                 tried - ok_n);
      }
      downloads_patch_item_progress_ex(id, "done", 100.0, bytes_done,
                                       bytes_total > 0 ? bytes_total : bytes_done, 0, "", done_msg,
                                       final_path[0] ? final_path : NULL, 1, still_reason,
                                       still_paths);
      g_dl_busy = 0;
      g_dl_active_id[0] = 0;
      {
        char resp[256];
        snprintf(resp, sizeof(resp),
                 "{\"ok\":true,\"tried\":%d,\"installed\":%d,\"remaining\":%d}", tried, ok_n,
                 tried - ok_n);
        send_json(fd, 200, "OK", resp);
      }
      return;
    }
  }
  if (!strncmp(path, "/api/client/downloads/", 22) && !strcmp(method, "DELETE")) {
    const char *raw_id = path + 22;
    char id[80];
    size_t il = 0;
    while (raw_id[il] && raw_id[il] != '/' && il + 1 < sizeof(id)) {
      id[il] = raw_id[il];
      il++;
    }
    id[il] = 0;
    char *doc = load_downloads_doc();
    if (!doc) {
      send_json(fd, 200, "OK", "{\"items\":[],\"temp_suffix\":\".gamefun\"}");
      return;
    }
    const char *is = NULL, *ie = NULL;
    if (downloads_find_item(doc, id, &is, &ie) != 0) {
      free(doc);
      send_json(fd, 404, "Not Found", "{\"error\":\"queue_item_not_found\"}");
      return;
    }
    if (!download_item_is_clearable(is)) {
      free(doc);
      send_json(fd, 400, "Bad Request", "{\"error\":\"not_clearable\"}");
      return;
    }
    {
      size_t pre = (size_t)(is - doc);
      const char *end = ie;
      while (pre > 0 && (doc[pre - 1] == ' ' || doc[pre - 1] == '\n')) pre--;
      if (*end == ',') {
        end++;
      } else if (pre > 0 && doc[pre - 1] == ',') {
        pre--;
      }
      size_t total = pre + strlen(end) + 1;
      char *nd = (char *)malloc(total);
      if (nd) {
        memcpy(nd, doc, pre);
        memcpy(nd + pre, end, strlen(end) + 1);
        free(doc);
        doc = nd;
        save_downloads_doc(doc);
      }
    }
    send_json(fd, 200, "OK", doc);
    free(doc);
    return;
  }
  if (!strncmp(path, "/api/client/downloads/", 22)) {
    send_json(fd, 200, "OK", "{\"ok\":true}");
    return;
  }

  /* ---- profile / play-activity / logout：本地会话 + 代理后台 ---- */
  if (path_is(path, "/api/client/profile") && !strcmp(method, "GET")) {
    char token[64] = "";
    if (!session_token(token, sizeof(token))) {
      send_json(fd, 403, "Forbidden", "{\"error\":\"license_missing\"}");
      return;
    }
    char *sess = load_or_default("session.json", "{}");
    char name[128] = "";
    char hint[64] = "";
    char status[64] = "active";
    char status_label[64] = "有效";
    char expires[64] = "";
    const char *lic = strstr(sess, "\"license\"");
    if (lic) {
      extract_string_field(lic, "name", name, sizeof(name));
      extract_string_field(lic, "token_hint", hint, sizeof(hint));
      extract_string_field(lic, "status", status, sizeof(status));
      extract_string_field(lic, "status_label", status_label, sizeof(status_label));
      extract_string_field(lic, "expires_at", expires, sizeof(expires));
    }
    if (!hint[0]) strncpy(hint, token, sizeof(hint) - 1);
    edge_device_t dev;
    ensure_device(&dev);
    char out[768];
    snprintf(out, sizeof(out),
             "{\"profile\":{\"name\":\"%s\",\"token_hint\":\"%s\",\"status\":\"%s\","
             "\"status_label\":\"%s\",\"expires_at\":%s%s%s,\"avatar_url\":\"\","
             "\"device_label\":\"%s\"}}",
             name[0] ? name : "PS5", hint, status[0] ? status : "active",
             status_label[0] ? status_label : "有效",
             expires[0] ? "\"" : "null", expires[0] ? expires : "", expires[0] ? "\"" : "",
             dev.device_label);
    free(sess);
    send_json(fd, 200, "OK", out);
    return;
  }

  if (path_is(path, "/api/client/profile") && !strcmp(method, "PUT")) {
    /* 边车暂不落盘头像文件，直接回读资料 */
    char token[64] = "";
    if (!session_token(token, sizeof(token))) {
      send_json(fd, 403, "Forbidden", "{\"error\":\"license_missing\"}");
      return;
    }
    char *sess = load_or_default("session.json", "{}");
    char name[128] = "PS5";
    char hint[64] = "";
    const char *lic = strstr(sess, "\"license\"");
    if (lic) {
      extract_string_field(lic, "name", name, sizeof(name));
      extract_string_field(lic, "token_hint", hint, sizeof(hint));
    }
    if (!hint[0]) strncpy(hint, token, sizeof(hint) - 1);
    char out[512];
    snprintf(out, sizeof(out),
             "{\"profile\":{\"name\":\"%s\",\"token_hint\":\"%s\",\"status\":\"active\","
             "\"status_label\":\"有效\",\"avatar_url\":\"\"}}",
             name[0] ? name : "PS5", hint);
    free(sess);
    send_json(fd, 200, "OK", out);
    return;
  }

  if (path_is(path, "/api/client/play-activity") && !strcmp(method, "GET")) {
    char token[64] = "";
    save_title_t hits[SAVE_TITLE_MAX];
    int n;
    char *local_json;
    if (!session_token(token, sizeof(token))) {
      send_json(fd, 403, "Forbidden", "{\"error\":\"license_missing\"}");
      return;
    }
    n = scan_save_titles(hits, SAVE_TITLE_MAX);
    local_json = build_local_titles_json(hits, n);
    int status = 0;
    char *resp = flask_json_auth("GET", "/api/play-activity", NULL, token, &status);
    if (!resp) {
      char out[2048];
      snprintf(out, sizeof(out),
               "{\"share\":false,\"cloud_error\":\"api_unavailable\",\"local_titles\":%s,"
               "\"items\":[],\"total\":0}",
               local_json ? local_json : "[]");
      send_json(fd, 200, "OK", out);
      free(local_json);
      return;
    }
    if (status >= 200 && status < 300) {
      /* 附带本机扫描结果，不改云端 JSON 结构（前端读 local_titles） */
      size_t need = strlen(resp) + (local_json ? strlen(local_json) : 2) + 40;
      char *out = (char *)malloc(need);
      if (out) {
        /* resp 形如 {...} → {"local_titles":[...], ...} */
        if (resp[0] == '{') {
          snprintf(out, need, "{\"local_titles\":%s,%s", local_json ? local_json : "[]",
                   resp + 1);
        } else {
          snprintf(out, need,
                   "{\"share\":false,\"local_titles\":%s,\"items\":[],\"total\":0}",
                   local_json ? local_json : "[]");
        }
        send_json(fd, 200, "OK", out);
        free(out);
      } else {
        send_json(fd, 200, "OK", resp);
      }
    } else {
      int share_on = extract_bool_field(resp, "share");
      char out[2048];
      snprintf(out, sizeof(out),
               "{\"share\":%s,\"cloud_error\":\"sync_failed\",\"local_titles\":%s,\"items\":[],"
               "\"total\":0}",
               share_on ? "true" : "false", local_json ? local_json : "[]");
      send_json(fd, 200, "OK", out);
    }
    free(resp);
    free(local_json);
    return;
  }

  if (path_is(path, "/api/client/play-activity") && !strcmp(method, "PUT")) {
    char token[64] = "";
    if (!session_token(token, sizeof(token))) {
      send_json(fd, 403, "Forbidden", "{\"error\":\"license_missing\"}");
      return;
    }
    int share_on = 0;
    int do_scan = 1;
    if (body && strstr(body, "\"share\":true")) share_on = 1;
    if (body && strstr(body, "\"scan\":false")) do_scan = 0;
    char *reqb = build_play_activity_put(share_on, do_scan);
    if (!reqb) {
      send_json(fd, 500, "Error", "{\"error\":\"scan_oom\"}");
      return;
    }
    int status = 0;
    char *resp = flask_json_auth("PUT", "/api/play-activity", reqb, token, &status);
    free(reqb);
    if (!resp) {
      send_json(fd, 502, "Bad Gateway", "{\"error\":\"api_unavailable\"}");
      return;
    }
    if (status < 200 || status >= 300) {
      send_json(fd, status > 0 ? status : 502, "Error", resp);
      free(resp);
      return;
    }
    /* 补 local_titles 给前端提示「扫描到 N 个」 */
    {
      save_title_t hits[SAVE_TITLE_MAX];
      int n = do_scan ? scan_save_titles(hits, SAVE_TITLE_MAX) : 0;
      char *local_json = build_local_titles_json(hits, n);
      size_t need = strlen(resp) + (local_json ? strlen(local_json) : 2) + 48;
      char *out = (char *)malloc(need);
      if (out && resp[0] == '{') {
        snprintf(out, need, "{\"local_titles\":%s,\"title_count\":%d,%s",
                 local_json ? local_json : "[]", n, resp + 1);
        send_json(fd, 200, "OK", out);
        free(out);
      } else {
        send_json(fd, 200, "OK", resp);
      }
      free(local_json);
    }
    free(resp);
    return;
  }

  {
    char miss[256];
    snprintf(miss, sizeof(miss),
             "{\"error\":\"edge_route_not_found\",\"edge\":\"login-v3\",\"method\":\"%s\","
             "\"path\":\"%s\"}",
             method ? method : "", path ? path : "");
    send_json(fd, 404, "Not Found", miss);
  }
}

/* ---------- request parse + serve ---------- */

static void handle_client(int fd) {
  char *req = (char *)malloc(REQ_MAX);
  if (!req) {
    close(fd);
    return;
  }
  size_t total = 0;
  while (total + 1 < REQ_MAX) {
    ssize_t n = read(fd, req + total, REQ_MAX - 1 - total);
    if (n <= 0) break;
    total += (size_t)n;
    req[total] = 0;
    if (strstr(req, "\r\n\r\n")) break;
  }
  if (total == 0) {
    free(req);
    close(fd);
    return;
  }

  char method[16] = "", path[1024] = "";
  if (sscanf(req, "%15s %1023s", method, path) != 2) {
    send_json(fd, 400, "Bad Request", "{\"error\":\"bad_request\"}");
    free(req);
    close(fd);
    return;
  }

  /* strip query for routing file, keep for proxy */
  char path_only[1024];
  strncpy(path_only, path, sizeof(path_only) - 1);
  char *q = strchr(path_only, '?');
  if (q) *q = 0;

  const char *hdr_end = strstr(req, "\r\n\r\n");
  const char *body = hdr_end ? hdr_end + 4 : "";
  size_t body_len = hdr_end ? total - (size_t)(body - req) : 0;

  /* Content-Length may need more reads */
  const char *cl = strcasestr(req, "Content-Length:");
  size_t need = 0;
  if (cl) need = (size_t)strtoul(cl + 15, NULL, 10);
  while (body_len < need && total + 1 < REQ_MAX) {
    ssize_t n = read(fd, req + total, REQ_MAX - 1 - total);
    if (n <= 0) break;
    total += (size_t)n;
    req[total] = 0;
    hdr_end = strstr(req, "\r\n\r\n");
    body = hdr_end ? hdr_end + 4 : "";
    body_len = total - (size_t)(body - req);
  }

  if (!strcmp(method, "OPTIONS")) {
    send_response(fd, 204, "No Content", "text/plain", "", 0);
  } else if (!strncmp(path_only, "/api/client", 11)) {
    handle_client_api(fd, method, path_only, body);
  } else if (!strncmp(path_only, "/cache/covers/", 14)) {
    handle_cached_cover(fd, method, path, path_only);
  } else if (is_catalog_path(path_only)) {
    proxy_catalog(fd, method, path, body_len ? body : NULL, body_len);
  } else {
    if (!send_www_asset(fd, path_only))
      send_json(fd, 404, "Not Found", "{\"error\":\"frontend_not_deployed\"}");
  }

  free(req);
  close(fd);
}

static void write_edge_version(int port) {
  char ver_path[PATH_MAX_LEN];
  char ver[256];
  snprintf(ver, sizeof(ver),
           "{\"version\":\"play-scan-v1\",\"port\":%d,\"features\":[\"bootstrap\","
           "\"login-preview\",\"bind\",\"play-scan\",\"device-token\"]}\n",
           port);
  join_path(ver_path, sizeof(ver_path), g_data, "edge_version.json");
  write_file_atomic(ver_path, ver, strlen(ver));
}

int http_edge_run(int port, void (*on_ready)(int port, void *ud), void *ud) {
  /* 固定主端口：主页图标 / WebView 都写死 31020。占线时不另起端口（避免旧进程叠一堆），
   * 只打开 UI 并提示重启后再加载新 ELF。 */
  int bound_port = port > 0 ? port : GAMEFUN_HTTP_PORT;
  int srv = socket(AF_INET, SOCK_STREAM, 0);
  if (srv < 0) {
    perror("socket");
    return -1;
  }
  int yes = 1;
  setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)bound_port);
  /* 监听全网卡：本机 WebView 用 127.0.0.1，局域网可用 PS5 IP 调试 */
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    fprintf(stderr,
            "[gamefun] bind *:%d failed (edge already running). "
            "Open existing UI; reboot PS5 then reload ELF to upgrade.\n",
            bound_port);
    close(srv);
    {
      char fail_path[PATH_MAX_LEN];
      const char *msg =
          "{\"error\":\"port_in_use\",\"hint\":\"reboot PS5 then load GameFunStore\"}\n";
      join_path(fail_path, sizeof(fail_path), g_data, "edge_bind_failed.json");
      write_file_atomic(fail_path, msg, strlen(msg));
    }
    if (on_ready) on_ready(bound_port, ud);
    return 0;
  }
  if (listen(srv, 16) != 0) {
    perror("listen");
    close(srv);
    return -1;
  }

  write_edge_version(bound_port);
  fprintf(stderr, "[gamefun] listening http://0.0.0.0:%d (play-scan-v1)\n", bound_port);
  g_srv_fd = srv;
  /* 不在启动瞬间泵下载（大文件/路径问题可能导致边车直接退出）；等队列查询或入队再拉 */
  g_dl_wake = 1;
  if (on_ready) on_ready(bound_port, ud);

  for (;;) {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(srv, &rfds);
    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 250000;
    int sel = select(srv + 1, &rfds, NULL, NULL, &tv);
    if (sel < 0) {
      if (errno == EINTR) continue;
      perror("select");
      break;
    }
    /* 有唤醒或 content/api 可用时都尝试泵一次 */
    if (g_dl_wake || g_content_host[0] || g_api_host[0]) download_pump();
    if (sel == 0) continue;
    if (!FD_ISSET(srv, &rfds)) continue;
    struct sockaddr_in peer;
    socklen_t plen = sizeof(peer);
    int c = accept(srv, (struct sockaddr *)&peer, &plen);
    if (c < 0) {
      if (errno == EINTR) continue;
      perror("accept");
      break;
    }
    handle_client(c);
  }
  g_srv_fd = -1;
  close(srv);
  return 0;
}
