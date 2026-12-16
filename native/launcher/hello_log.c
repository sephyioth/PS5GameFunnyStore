#include <stdio.h>
int main(void) {
  FILE *f = fopen("/data/gamefun/hello.log", "w");
  if (f) {
    fputs("hello\n", f);
    fclose(f);
  }
  return 0;
}
