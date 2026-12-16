/*
 * GameFun Store boot ELF:
 *   1) 释放内嵌 www 到 root
 *   2) start localhost HTTP edge (www + /api/client + proxy catalog)
 *   3) 优先 LaunchWebApp（全屏），失败回退 LaunchWebBrowser
 *   4) keep serving until process exits
 *
 * HOST_BUILD: no SCE APIs — for macOS/Linux smoke test of the edge server.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "gamefun_config.h"
#include "http_edge.h"
#include "store_embed.h"

#ifndef HOST_BUILD
int sceUserServiceInitialize(void *);
int sceUserServiceTerminate(void);
int sceSystemServiceLaunchWebApp(const char *uri, void *);
int sceSystemServiceLaunchWebBrowser(const char *uri, void *);

__attribute__((constructor)) static void constructor(void) {
  if (sceUserServiceInitialize(0)) {
    perror("sceUserServiceInitialize");
  }
}

__attribute__((destructor)) static void destructor(void) {
  sceUserServiceTerminate();
}

static void launch_store_ui(const char *url) {
  int rc = sceSystemServiceLaunchWebApp(url, 0);
  if (rc == 0) {
    fprintf(stderr, "[gamefun] LaunchWebApp ok %s\n", url);
    return;
  }
  fprintf(stderr, "[gamefun] LaunchWebApp failed rc=%d, fallback Browser\n", rc);
  if (sceSystemServiceLaunchWebBrowser(url, 0)) {
    perror("sceSystemServiceLaunchWebBrowser");
  } else {
    fprintf(stderr, "[gamefun] LaunchWebBrowser ok %s\n", url);
  }
}
#endif

static void on_http_ready(int port, void *ud) {
  (void)ud;
  char url[160];
  /* 带版本参数，避免 WebView 死缓存旧 index/js */
  snprintf(url, sizeof(url), "http://127.0.0.1:%d/?v=%ld", port, (long)time(NULL));
  fprintf(stderr, "[gamefun] HTTP edge ready: %s\n", url);
#ifndef HOST_BUILD
  launch_store_ui(url);
#else
  fprintf(stderr, "[gamefun] HOST_BUILD: open %s in a browser\n", url);
#endif
}

int main(int argc, char **argv) {
  const char *root = getenv("GAMEFUN_ROOT");
  if (!root || !root[0]) root = GAMEFUN_ROOT;
  if (argc > 1 && argv[1] && argv[1][0]) root = argv[1];

  /* 首次启动：从 ELF 内嵌 blob 解出 www/ 和默认 config.json */
  store_embed_extract(root);

  int port = GAMEFUN_HTTP_PORT;
  const char *port_env = getenv("GAMEFUN_HTTP_PORT");
  if (port_env && port_env[0]) port = atoi(port_env);

  http_edge_init(root);
  int rc = http_edge_run(port, on_http_ready, NULL);
  return rc == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}