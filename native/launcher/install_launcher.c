/* Install GameFun Store as a PS5 home-screen Media shortcut (deeplink),
 * same pattern as Payload Manager / PKG Manager / Web File Manager. */

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef TITLE_ID
#define TITLE_ID "GFNS00001"
#endif

#ifndef STORE_URL
#define STORE_URL "http://127.0.0.1:31020/"
#endif

/* Embedded at link time via .incbin */
extern const unsigned char _binary_icon0_png_start[];
extern const unsigned char _binary_icon0_png_end[];

int sceAppInstUtilInitialize(void);
int sceAppInstUtilAppInstallTitleDir(const char *, const char *, void *);
int sceAppInstUtilAppUnInstall(const char *);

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

static int ensure_dir(const char *path) {
  if (mkdir(path, 0755) == 0 || errno == EEXIST)
    return 0;
  perror(path);
  return -1;
}

int main(void) {
  const char *app_dir = "/user/app/" TITLE_ID;
  const char *sys_dir = "/user/app/" TITLE_ID "/sce_sys";
  char param[768];
  int err;
  size_t icon_size =
      (size_t)(_binary_icon0_png_end - _binary_icon0_png_start);

  snprintf(param, sizeof(param),
           "{\n"
           "  \"titleId\": \"%s\",\n"
           "  \"applicationCategoryType\": 65536,\n"
           "  \"deeplinkUri\": \"%s\",\n"
           "  \"localizedParameters\": {\n"
           "    \"defaultLanguage\": \"en-US\",\n"
           "    \"en-US\": { \"titleName\": \"GameFun Store\" },\n"
           "    \"zh-Hans\": { \"titleName\": \"GameFun 商店\" },\n"
           "    \"zh-Hant\": { \"titleName\": \"GameFun 商店\" }\n"
           "  }\n"
           "}\n",
           TITLE_ID, STORE_URL);

  if ((err = sceAppInstUtilInitialize())) {
    printf("sceAppInstUtilInitialize: 0x%08x\n", err);
    return 1;
  }

  /* Best-effort remove of previous shortcut so icon/URI refresh. */
  sceAppInstUtilAppUnInstall(TITLE_ID);

  if (ensure_dir(app_dir) || ensure_dir(sys_dir))
    return 1;

  if (write_file("/user/app/" TITLE_ID "/sce_sys/param.json", param,
                 strlen(param)))
    return 1;

  if (write_file("/user/app/" TITLE_ID "/sce_sys/icon0.png",
                 _binary_icon0_png_start, icon_size))
    return 1;

  if ((err = sceAppInstUtilAppInstallTitleDir(TITLE_ID, "/user/app/", 0))) {
    printf("sceAppInstUtilAppInstallTitleDir: 0x%08x\n", err);
    return 1;
  }

  printf("Installed %s → %s\n", TITLE_ID, STORE_URL);
  return 0;
}
