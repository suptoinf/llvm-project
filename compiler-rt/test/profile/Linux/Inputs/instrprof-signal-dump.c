#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int global_counter = 0;

void foo(void) { global_counter++; }

void bar(void) { global_counter += 2; }

int main(int argc, char **argv) {
  int iterations = argc > 1 ? atoi(argv[1]) : 0;

  /* Do some work to populate counters. */
  foo();
  bar();

  /* If iterations is 0, loop forever (for signal test). */
  if (iterations == 0) {
    while (1) {
      sleep(60);
    }
  }

  /* Run N iterations then exit (for normal test). */
  for (int i = 0; i < iterations; i++) {
    foo();
    bar();
  }

  return 0;
}
