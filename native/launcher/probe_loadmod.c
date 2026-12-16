#include <stdio.h>
#include <ps5/kernel.h>
int sceKernelLoadStartModule(const char *name, size_t argc, const void *argv,
                             uint32_t flags, void *opt, int *res);
static void log_msg(const char *m) {
  FILE *f = fopen("/data/gamefun/probe.log", "a");
  if (f) { fprintf(f, "%s\n", m); fflush(f); fclose(f); }
}
int main(void) {
  char buf[192];
  int err, modres = 0;
  log_msg("start");
  kernel_set_ucred_authid(-1, 0x3800000000000010ULL); /* ShellCore */
  log_msg("auth shellcore");
  err = sceKernelLoadStartModule("/system/common/lib/libSceAppInstUtil.sprx", 0, 0, 0, 0, &modres);
  snprintf(buf, sizeof(buf), "load fullpath 0x%08x res=%d", err, modres);
  log_msg(buf);
  err = sceKernelLoadStartModule("libSceAppInstUtil.sprx", 0, 0, 0, 0, &modres);
  snprintf(buf, sizeof(buf), "load short 0x%08x res=%d", err, modres);
  log_msg(buf);
  uint32_t handle = 0;
  err = kernel_dynlib_handle(-1, "libSceAppInstUtil.sprx", &handle);
  snprintf(buf, sizeof(buf), "handle err=%d h=%u", err, handle);
  log_msg(buf);
  if (!err) {
    void *p = (void *)kernel_dynlib_dlsym(-1, handle, "sceAppInstUtilInitialize");
    void *q = (void *)kernel_dynlib_resolve(-1, handle, "Wudg3Xe3heE");
    snprintf(buf, sizeof(buf), "init=%p install=%p", p, q);
    log_msg(buf);
  }
  log_msg("end");
  return 0;
}
