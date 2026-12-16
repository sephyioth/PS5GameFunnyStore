/*
 * GameFun Store 主页图标入口（eboot）：
 * 带详细日志（/data/gamefun/open_store.log），排查启动失败根因。
 *
 * 端口从 /data/homebrew/GameFunStore/data/edge_version.json 读取。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <ps5/kernel.h>

#ifndef STORE_URL
#define STORE_URL "http://127.0.0.1:31100/"
#endif

#define EDGE_VER "/data/homebrew/GameFunStore/data/edge_version.json"
#define LOG_PATH "/data/gamefun/open_store.log"

int sceUserServiceInitialize(void *);
int sceUserServiceTerminate(void);
int sceSystemServiceLaunchWebApp(const char *uri, const char *param, unsigned int flags);
int sceSystemServiceLaunchWebBrowser(const char *uri, const char *param, unsigned int flags);

static FILE *log_fp = NULL;

static void log_open(void) {
  log_fp = fopen(LOG_PATH, "a");
  if (!log_fp) {
    /* 目录可能不存在，尝试创建 */
    mkdir("/data/gamefun", 0755);
    log_fp = fopen(LOG_PATH, "a");
  }
}

static void log_write(const char *msg) {
  if (!log_fp) return;
  fprintf(log_fp, "%s\n", msg);
  fflush(log_fp);
}

static void log_close(void) {
  if (log_fp) {
    fclose(log_fp);
    log_fp = NULL;
  }
}

static int read_edge_port(void) {
  FILE *f = fopen(EDGE_VER, "r");
  char buf[512];
  size_t n;
  char *p;
  int port;
  if (!f) {
    log_write("edge_version.json not found, using default port");
    return 0;
  }
  n = fread(buf, 1, sizeof(buf) - 1, f);
  fclose(f);
  if (n == 0) {
    log_write("edge_version.json empty");
    return 0;
  }
  buf[n] = 0;
  {
    char tmp[768];
    snprintf(tmp, sizeof(tmp), "edge_version raw: %.500s", buf);
    log_write(tmp);
  }
  p = strstr(buf, "\"port\"");
  if (!p) {
    log_write("no \"port\" key in edge_version.json");
    return 0;
  }
  p = strchr(p, ':');
  if (!p) {
    log_write("malformed \"port\" value");
    return 0;
  }
  port = atoi(p + 1);
  {
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "parsed port=%d", port);
    log_write(tmp);
  }
  return (port > 0 && port < 65536) ? port : 0;
}

static void build_url(char *out, size_t n, int *used_edge) {
  int port = read_edge_port();
  if (port > 0) {
    snprintf(out, n, "http://127.0.0.1:%d/", port);
    *used_edge = 1;
    return;
  }
  snprintf(out, n, "%s", STORE_URL);
  *used_edge = 0;
}

static int launch_store(const char *url) {
  char buf[320];
  int rc;

  /* eboot 从主页启动，已有 SystemService 权限；仍尝试提权以防万一 */
  kernel_set_ucred_authid(-1, 0x4801000000000013ULL);

  snprintf(buf, sizeof(buf), "authid set, url=%s", url);
  log_write(buf);

  rc = sceUserServiceInitialize(0);
  snprintf(buf, sizeof(buf), "UserService init rc=0x%08x", rc);
  log_write(buf);

  /* LaunchWebApp 三种参数组合 */
  rc = sceSystemServiceLaunchWebApp(url, NULL, 0);
  snprintf(buf, sizeof(buf), "LaunchWebApp(url,NULL,0) rc=0x%08x", rc);
  log_write(buf);
  if (rc == 0) {
    sceUserServiceTerminate();
    log_write("SUCCESS: LaunchWebApp");
    return 0;
  }

  rc = sceSystemServiceLaunchWebApp(url, "", 0);
  snprintf(buf, sizeof(buf), "LaunchWebApp(url,\"\",0) rc=0x%08x", rc);
  log_write(buf);
  if (rc == 0) {
    sceUserServiceTerminate();
    log_write("SUCCESS: LaunchWebApp (empty param)");
    return 0;
  }

  rc = sceSystemServiceLaunchWebApp(url, "", 1);
  snprintf(buf, sizeof(buf), "LaunchWebApp(url,\"\",1) rc=0x%08x", rc);
  log_write(buf);
  if (rc == 0) {
    sceUserServiceTerminate();
    log_write("SUCCESS: LaunchWebApp (flags=1)");
    return 0;
  }

  /* Browser 回退 */
  log_write("--- falling back to Browser ---");

  rc = sceSystemServiceLaunchWebBrowser(url, NULL, 0);
  snprintf(buf, sizeof(buf), "LaunchWebBrowser(url,NULL,0) rc=0x%08x", rc);
  log_write(buf);
  if (rc == 0) {
    sceUserServiceTerminate();
    log_write("SUCCESS: LaunchWebBrowser");
    return 0;
  }

  rc = sceSystemServiceLaunchWebBrowser(url, "", 0);
  snprintf(buf, sizeof(buf), "LaunchWebBrowser(url,\"\",0) rc=0x%08x", rc);
  log_write(buf);
  if (rc == 0) {
    sceUserServiceTerminate();
    log_write("SUCCESS: LaunchWebBrowser");
    return 0;
  }

  rc = sceSystemServiceLaunchWebBrowser(url, "", 1);
  snprintf(buf, sizeof(buf), "LaunchWebBrowser(url,\"\",1) rc=0x%08x", rc);
  log_write(buf);
  if (rc == 0) {
    sceUserServiceTerminate();
    log_write("SUCCESS: LaunchWebBrowser (flags=1)");
    return 0;
  }

  log_write("FAILED: all launch methods returned non-zero");
  sceUserServiceTerminate();
  return 1;
}

int main(void) {
  char url[160];
  int rc;
  int used_edge;

  mkdir("/data/gamefun", 0755);
  log_open();
  if (!log_fp) {
    /* 也没有 log，只能 stdout */
    return 1;
  }

  log_write("=== open_store started ===");
  build_url(url, sizeof(url), &used_edge);
  {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "target_url=%s used_edge=%d", url, used_edge);
    log_write(tmp);
  }

  rc = launch_store(url);
  {
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "final rc=%d", rc);
    log_write(tmp);
  }
  log_write("=== open_store done ===");
  log_close();

  if (rc == 0) sleep(2);
  return rc == 0 ? 0 : 1;
}