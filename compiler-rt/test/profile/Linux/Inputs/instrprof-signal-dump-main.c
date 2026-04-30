#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

extern int lib_foo(void);
extern int lib_bar(void);

int main_foo(void) { return 1; }

int main_bar(void) { return 2; }

int main(void) {
  main_foo();
  main_bar();
  lib_foo();
  lib_bar();

  /* Loop forever, waiting for the signal. */
  while (1)
    sleep(60);

  return 0;
}
