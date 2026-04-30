/*===- InstrProfilingSignal.c - Signal-triggered profile dumping ---------===*\
|*
|* Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
|* See https://llvm.org/LICENSE.txt for license information.
|* SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
|*
\*===----------------------------------------------------------------------===*/

#include "InstrProfiling.h"
#include "InstrProfilingInternal.h"
#include "InstrProfilingPort.h"

/* Dump counter: shared between signal dumper and filename generation.
 * Always defined so that lprofGetSignalDumpFilename can resolve it. */
static unsigned SignalDumpCounter = 0;

int lprofGetDumpCounter(void) { return (int)SignalDumpCounter; }

void lprofIncrementDumpCounter(void) { ++SignalDumpCounter; }

#if defined(__linux__) || defined(__APPLE__) || defined(__FreeBSD__) ||        \
    defined(__NetBSD__)

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int SignalDumpSigno = 0;
static volatile sig_atomic_t SignalReceived = 0;
static volatile sig_atomic_t DumpInProgress = 0;
static volatile sig_atomic_t ThreadRunning = 0;
static int SignalPipe[2] = {-1, -1};
static pthread_t SignalThread;
/* Saved previous signal handler for chaining across DSOs. When multiple
 * instrumented DSOs are loaded, each registers its own handler. The handler
 * chains to the previous one so that all DSOs dump their profile data. */
static struct sigaction OldSigAction;
static int OldHandlerSaved = 0;

static void *signalThreadFunc(void *Arg);

static int parseSignalString(const char *Str) {
  if (!Str || !Str[0])
    return 0;

  /* Try known signal names. */
  if (strncmp(Str, "SIG", 3) == 0) {
#define CHECK_SIG(SIGNAME)                                                     \
  if (strcmp(Str, #SIGNAME) == 0)                                              \
    return SIGNAME;
#ifdef SIGUSR1
    CHECK_SIG(SIGUSR1)
#endif
#ifdef SIGUSR2
    CHECK_SIG(SIGUSR2)
#endif
#ifdef SIGTERM
    CHECK_SIG(SIGTERM)
#endif
#ifdef SIGHUP
    CHECK_SIG(SIGHUP)
#endif
#ifdef SIGINT
    CHECK_SIG(SIGINT)
#endif
#ifdef SIGQUIT
    CHECK_SIG(SIGQUIT)
#endif
    return 0;
#undef CHECK_SIG
  }

  /* Try parsing as a decimal number. */
  char *End = NULL;
  long Val = strtol(Str, &End, 10);
  if (*End == '\0' && Val > 0 && Val < NSIG)
    return (int)Val;

  return 0;
}

static void signalHandler(int Signo) {
  SignalReceived = 1;
  /* Write one byte to the pipe to wake up the thread. write() is
   * async-signal-safe. The byte is always written, even if a dump is
   * in progress; the thread will simply check SignalReceived on wakeup. */
  if (SignalPipe[1] >= 0) {
    char C = '1';
    ssize_t Ret;
    do {
      Ret = write(SignalPipe[1], &C, 1);
    } while (Ret == -1 && errno == EINTR);
  }

  /* Chain to the previously registered signal handler, so that all
   * instrumented DSOs can dump their profile data. */
  if (OldHandlerSaved &&
      OldSigAction.sa_handler != SIG_DFL &&
      OldSigAction.sa_handler != SIG_IGN &&
      OldSigAction.sa_handler != signalHandler) {
    if (OldSigAction.sa_flags & SA_SIGINFO)
      ; /* SA_SIGINFO handler requires siginfo_t; not chainable. Skip. */
    else
      OldSigAction.sa_handler(Signo);
  }
}

/* Perform the actual profile dump from a safe context. */
static void performSignalDump(void) {
  if (DumpInProgress)
    return;
  DumpInProgress = 1;

  int Length = lprofGetSignalDumpFilenameLength();
  char *FilenameBuf = (char *)COMPILER_RT_ALLOCA(Length + 1);
  const char *Filename = lprofGetSignalDumpFilename(FilenameBuf);

  if (!Filename) {
    PROF_ERR("%s\n", "Failed to determine filename for signal dump");
    DumpInProgress = 0;
    return;
  }

  lprofIncrementDumpCounter();

  int rc = lprofWriteFileForSignal(Filename);
  if (rc)
    PROF_ERR("Failed to write signal dump to \"%s\": %s\n", Filename,
             strerror(errno))
  else if (getenv("LLVM_PROFILE_VERBOSE"))
    PROF_NOTE("Signal-triggered profile dumped to \"%s\"\n", Filename)

  DumpInProgress = 0;
  SignalReceived = 0;
}

static void *signalThreadFunc(void *Arg) {
  (void)Arg;
  while (ThreadRunning) {
    /* Block until data is available on the pipe. */
    char Buf[64];
    ssize_t N = read(SignalPipe[0], Buf, sizeof(Buf));
    if (N < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    if (N == 0)
      break; /* Pipe closed. */

    if (SignalReceived && !DumpInProgress)
      performSignalDump();
  }
  return NULL;
}

COMPILER_RT_VISIBILITY
int __llvm_profile_register_signal_dumper(int Signo) {
  if (ThreadRunning)
    return 0;
  if (Signo <= 0)
    return 1;

  SignalDumpSigno = Signo;

  /* Create a pipe for waking the thread. */
  if (pipe(SignalPipe) == -1) {
    PROF_ERR("Failed to create pipe for signal dumper: %s\n", strerror(errno));
    return 1;
  }

  /* Save the existing signal handler so we can chain to it. This allows
   * multiple instrumented DSOs to each register a handler for the same
   * signal: when the signal fires, each DSO's handler runs in turn. */
  struct sigaction OldSa;
  if (sigaction(Signo, NULL, &OldSa) == 0 &&
      OldSa.sa_handler != signalHandler) {
    OldSigAction = OldSa;
    OldHandlerSaved = 1;
  }

  /* Install our signal handler. */
  struct sigaction Sa;
  memset(&Sa, 0, sizeof(Sa));
  Sa.sa_handler = signalHandler;
  sigemptyset(&Sa.sa_mask);
  Sa.sa_flags = SA_RESTART;
  if (sigaction(Signo, &Sa, NULL) == -1) {
    PROF_ERR("Failed to install signal handler: %s\n", strerror(errno));
    close(SignalPipe[0]);
    close(SignalPipe[1]);
    SignalPipe[0] = SignalPipe[1] = -1;
    OldHandlerSaved = 0;
    return 1;
  }

  /* Start the background thread. */
  ThreadRunning = 1;
  if (pthread_create(&SignalThread, NULL, signalThreadFunc, NULL) != 0) {
    PROF_ERR("%s\n", "Failed to create signal dump thread");
    ThreadRunning = 0;
    /* Restore the previous signal handler. */
    if (OldHandlerSaved)
      sigaction(Signo, &OldSigAction, NULL);
    else
      signal(Signo, SIG_DFL);
    OldHandlerSaved = 0;
    close(SignalPipe[0]);
    close(SignalPipe[1]);
    SignalPipe[0] = SignalPipe[1] = -1;
    return 1;
  }

  return 0;
}

COMPILER_RT_VISIBILITY
void __llvm_profile_unregister_signal_dumper(void) {
  if (!ThreadRunning)
    return;

  /* Restore the previously saved signal handler. */
  if (OldHandlerSaved)
    sigaction(SignalDumpSigno, &OldSigAction, NULL);
  else
    signal(SignalDumpSigno, SIG_DFL);
  OldHandlerSaved = 0;

  /* Signal the thread to exit. */
  ThreadRunning = 0;

  /* Write to the pipe to wake up the thread. */
  if (SignalPipe[1] >= 0) {
    char C = '0';
    write(SignalPipe[1], &C, 1);
  }

  /* Wait for the thread to exit. */
  void *Ret;
  pthread_join(SignalThread, &Ret);

  /* Close the pipe. */
  if (SignalPipe[0] >= 0) {
    close(SignalPipe[0]);
    close(SignalPipe[1]);
    SignalPipe[0] = SignalPipe[1] = -1;
  }
}

/* Initialize the signal dumper from the LLVM_PROFILE_SIGNAL_DUMP environment
 * variable. Called from __llvm_profile_initialize. */
COMPILER_RT_VISIBILITY
void __llvm_profile_initialize_signal_dumper(void) {
  const char *EnvStr = getenv("LLVM_PROFILE_SIGNAL_DUMP");
  if (!EnvStr || !EnvStr[0])
    return;

  int Signo = parseSignalString(EnvStr);
  if (Signo <= 0) {
    PROF_ERR("Invalid signal in LLVM_PROFILE_SIGNAL_DUMP: \"%s\"\n", EnvStr);
    return;
  }

  if (getenv("LLVM_PROFILE_VERBOSE"))
    PROF_NOTE("Registering signal %d (%s) for profile dumping.\n", Signo,
              EnvStr);

  __llvm_profile_register_signal_dumper(Signo);
}

#else /* defined(__linux__) || defined(__APPLE__) || ... */

#include "InstrProfiling.h"

COMPILER_RT_VISIBILITY
int __llvm_profile_register_signal_dumper(int Signo) {
  (void)Signo;
  PROF_ERR("%s\n",
           "Signal-triggered profile dumping is not supported on this "
           "platform.");
  return 1;
}

COMPILER_RT_VISIBILITY
void __llvm_profile_unregister_signal_dumper(void) {}

COMPILER_RT_VISIBILITY
void __llvm_profile_initialize_signal_dumper(void) {}

#endif
