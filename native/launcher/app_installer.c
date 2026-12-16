/* GameFun Store home-screen launcher installer.
 * Same approach as owendswang/ps5-web-file-manager src/app_installer.c:
 * write /user/app/<TITLE>/sce_sys/{param.json,icon0.png}, then
 * sceAppInstUtilAppInstallTitleDir (NID Wudg3Xe3heE) / AppInstallAll.
 * Does NOT edit app.db / appinfo.db directly. */

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <ps5/kernel.h>

#ifndef TITLE_ID
#define TITLE_ID "GFNS00001"
#endif

#ifndef STORE_URL
#define STORE_URL "http://127.0.0.1:31100/"
#endif

#define INCASSET(name, file)                                                   \
  __asm__(".section .rodata\n"                                                 \
          ".global " #name "\n"                                                \
          ".global " #name "_end\n"                                            \
          ".global " #name "_size\n"                                           \
          ".align 16\n" #name ":\n"                                            \
          ".incbin \"" file "\"\n" #name "_end:\n" #name                       \
          "_size:\n"                                                           \
          ".quad " #name "_end - " #name "\n"                                  \
          ".previous\n");                                                      \
  extern const unsigned char name[];                                           \
  extern const size_t name##_size

INCASSET(param_json, "assets/param.json");
INCASSET(icon0_png, "assets/icon0.png");

/* Deeplink 模式不需要 eboot；图标点开直接跳转 deeplinkUri */

int sceAppInstUtilInitialize(void);
int sceAppInstUtilAppInstallAll(void *);
int sceAppInstUtilAppUnInstall(const char *);

static void log_msg(const char *msg) {
  FILE *f = fopen("/data/gamefun/launcher_install.log", "a");
  if (f) {
    fprintf(f, "%s\n", msg);
    fflush(f);
    fclose(f);
  }
  puts(msg);
}

static int write_file(const char *path, const void *data, size_t size) {
  FILE *f = fopen(path, "wb");
  if (!f) {
    perror(path);
    return -1;
  }
  if (fwrite(data, 1, size, f) != size) {
    perror("fwrite");
    fclose(f);
    return -1;
  }
  fclose(f);
  return 0;
}

static int ensure_dir(const char *path, mode_t mode) {
  if (mkdir(path, mode) == 0 || errno == EEXIST)
    return 0;
  perror(path);
  return -1;
}

static int install_app(const char *title_id, const char *dir) {
  int (*install_title_dir)(const char *, const char *, void *) = 0;
  const char *nid = "Wudg3Xe3heE";
  uint32_t handle = 0;

  if (!kernel_dynlib_handle(-1, "libSceAppInstUtil.sprx", &handle)) {
    install_title_dir =
        (void *)kernel_dynlib_resolve(-1, handle, nid);
  }

  if (install_title_dir) {
    int err = install_title_dir(title_id, dir, 0);
    char buf[96];
    snprintf(buf, sizeof(buf), "InstallTitleDir 0x%08x", err);
    log_msg(buf);
    return err;
  }

  log_msg("InstallTitleDir unavailable, AppInstallAll");
  {
    int err = sceAppInstUtilAppInstallAll(0);
    char buf[96];
    snprintf(buf, sizeof(buf), "AppInstallAll 0x%08x", err);
    log_msg(buf);
    return err;
  }
}

int main(void) {
  const char *title_id = TITLE_ID;
  char base_dir[128];
  char sce_sys_dir[160];
  char param_path[192];
  char icon_path[192];
  char buf[192];
  int err;

  log_msg("start");
  snprintf(buf, sizeof(buf), "title=%s url=%s", title_id, STORE_URL);
  log_msg(buf);

  /* Match websrv / WFM privilege raise before AppInstUtil. */
  kernel_set_ucred_authid(-1, 0x4801000000000013ULL);
  log_msg("authid ok");

  if ((err = sceAppInstUtilInitialize())) {
    snprintf(buf, sizeof(buf), "sceAppInstUtilInitialize 0x%08x", err);
    log_msg(buf);
    return 1;
  }
  log_msg("AppInstUtil init ok");

  /* Best-effort remove previous broken registration. */
  sceAppInstUtilAppUnInstall(title_id);

  snprintf(base_dir, sizeof(base_dir), "/user/app/%s", title_id);
  snprintf(sce_sys_dir, sizeof(sce_sys_dir), "/user/app/%s/sce_sys", title_id);
  snprintf(param_path, sizeof(param_path), "%s/param.json", sce_sys_dir);
  snprintf(icon_path, sizeof(icon_path), "%s/icon0.png", sce_sys_dir);

  if (ensure_dir("/user/app", 0700) || ensure_dir(base_dir, 0755) ||
      ensure_dir(sce_sys_dir, 0755))
    return 1;

  /* Deeplink 模式：只写 param.json + icon0.png，不写 eboot */
  if (write_file(param_path, param_json, param_json_size) ||
      write_file(icon_path, icon0_png, icon0_png_size)) {
    log_msg("write assets failed");
    return 1;
  }
  log_msg("assets written");

  if ((err = install_app(title_id, "/user/app/"))) {
    snprintf(buf, sizeof(buf), "install_app failed 0x%08x", err);
    log_msg(buf);
    return 1;
  }

  log_msg("done");
  return 0;
}
