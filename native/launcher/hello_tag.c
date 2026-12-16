#include <stdio.h>
#ifndef TAG
#define TAG "base"
#endif
int main(void) {
  FILE *f = fopen("/data/gamefun/hello_" TAG ".log", "w");
  if (f) {
    fputs(TAG "\n", f);
    fclose(f);
  }
  return 0;
}
