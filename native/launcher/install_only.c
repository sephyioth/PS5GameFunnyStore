/* Register /user/app/GFNS00001 as a home-screen Media shortcut. */
#include <stdio.h>
#include <ps5/kernel.h>

#ifndef TITLE_ID
#define TITLE_ID "GFNS00001"
#endif

int sceKernelLoadStartModule(const char *name, size_t argc, const void *argv,
                             uint32_t flags, void *opt, int *res);

typedef int (*fn_init_t)(void);
typedef int (*fn_install_dir_t)(const char *, const char *, void *);
typedef int (*fn_install_all_t)(void *);

static void log_msg(const char *msg) {
  FILE *f = fopen("/data/gamefun/launcher.log", "a");
  if (f) {
    fprintf(f, "%s\n", msg);
    fflush(f);
    fclose(f);
  }
}

int main(void) {
  char buf[160];
  int err = 0;
  int modres = 0;
  uint32_t handle = 0;
  fn_init_t init_fn = 0;
  fn_install_dir_t install_dir = 0;
  fn_install_all_t install_all = 0;

  log_msg("start");

  /* Match websrv / pkg installers: elevate then load AppInstUtil. */
  kernel_set_ucred_authid(-1, 0x4801000000000013ULL);
  log_msg("authid ok");

  err = sceKernelLoadStartModule("/system/common/lib/libSceAppInstUtil.sprx", 0,
                                 0, 0, 0, &modres);
  snprintf(buf, sizeof(buf), "LoadStartModule 0x%08x res=%d", err, modres);
  log_msg(buf);

  if (kernel_dynlib_handle(-1, "libSceAppInstUtil.sprx", &handle)) {
    log_msg("dynlib_handle failed");
    return 1;
  }

  init_fn = (fn_init_t)kernel_dynlib_dlsym(-1, handle, "sceAppInstUtilInitialize");
  install_dir = (fn_install_dir_t)kernel_dynlib_dlsym(
      -1, handle, "sceAppInstUtilAppInstallTitleDir");
  install_all =
      (fn_install_all_t)kernel_dynlib_dlsym(-1, handle, "sceAppInstUtilAppInstallAll");
  if (!install_dir)
    install_dir =
        (fn_install_dir_t)kernel_dynlib_resolve(-1, handle, "Wudg3Xe3heE");

  snprintf(buf, sizeof(buf), "handle=%u init=%p dir=%p all=%p", handle,
           (void *)init_fn, (void *)install_dir, (void *)install_all);
  log_msg(buf);

  if (!init_fn) {
    log_msg("no Initialize");
    return 1;
  }
  err = init_fn();
  snprintf(buf, sizeof(buf), "init 0x%08x", err);
  log_msg(buf);
  if (err)
    return 1;

  if (install_dir) {
    err = install_dir(TITLE_ID, "/user/app/", 0);
    snprintf(buf, sizeof(buf), "InstallTitleDir 0x%08x", err);
    log_msg(buf);
    if (err == 0) {
      log_msg("done");
      return 0;
    }
  }

  if (install_all) {
    err = install_all(0);
    snprintf(buf, sizeof(buf), "InstallAll 0x%08x", err);
    log_msg(buf);
    if (err == 0) {
      log_msg("done-all");
      return 0;
    }
  }

  return 1;
}
