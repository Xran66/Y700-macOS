// SPDX-License-Identifier: BSD-2-Clause-Patent
// Event-driven power-key lock-then-sleep bridge for Lenovo Y700 Gen 4 (TB322FC / elden).
//
// Two paths supported cleanly via Sm8750Policy IOService interest notifications (<1 ms wakeup, 0% idle CPU):
//   1. sm8750-sleep=1 (active s2idle state=3 baseline):
//      - Registers machdep.sm8750_policy_sleep_defer = 5000 ms (cleared to 0 on exit) so Sm8750Policy
//        defers kIOPMSleepNow on short power-key presses while the screen is awake (with a 5 s kernel
//        watchdog fallback so the power key can never stop working if userspace hangs).
//      - When sm8750-policy-power-sleep-seq increments:
//          * If already on UID 0 lockscreen, OR lock-on-sleep is OFF, OR EldenUnlock AuthDB is OFF:
//            immediately acks machdep.sm8750_policy_sleep_ack = seq (<2 ms, zero extra latency).
//          * Otherwise (desktop UID >= 500 + lock-on-sleep ON + AuthDB ON):
//            writes seq to /Users/Shared/elden-powerkey-req and posts "org.elden.powerkey.prelock" so
//            EldenStatus raises its instant black curtain (<20 ms), writes "PRELOCK <seq>", and invokes
//            SACSwitchToLoginWindow() in the Aqua session (falling back to elden-unlock-ctl lock once
//            only if EldenStatus does not ack within 300 ms).
//            Waits specifically for EldenStatus's "OFFCONSOLE <seq>" (written inside
//            NSWorkspace.sessionDidResignActiveNotification at the exact millisecond FUSServer
//            sessionWentOffConsole completes AFTER EldenUnlockPlugin UI SHOWN — NOT the premature
//            SCDynamicStoreCopyConsoleUser flip!), aborting and posting "org.elden.powerkey.cancel"
//            immediately if the user double-presses the power button (pending != seq).
//            Once OFFCONSOLE completes (+100 ms settle), writes machdep.sm8750_policy_sleep_ack = seq
//            so Sm8750Policy invokes the exact kernel kIOPMSleepNow -> s2idle state=3 deep sleep path.
//   2. sm8750-sleep=0 (legacy display-sleep fallback):
//      - Watches sm8750-policy-display-sleep-seq and runs optional lock + pmset displaysleepnow.

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <SystemConfiguration/SystemConfiguration.h>
#include <errno.h>
#include <fcntl.h>
#include <notify.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define kDeferWatchdogMs       5000
#define kUnlockSockPath        "/var/run/org.elden.unlock.sock"
#define kLockOnSleepFlagPath   "/Users/Shared/elden-lock-on-sleep"
#define kPowerKeyReqPath       "/Users/Shared/elden-powerkey-req"
#define kPowerKeyAckPath       "/Users/Shared/elden-powerkey-ack"
#define kNotifyPrelock         "org.elden.powerkey.prelock"
#define kNotifyCancel          "org.elden.powerkey.cancel"

typedef struct {
  io_service_t svc;
  io_object_t interest;
  IONotificationPortRef notifyPort;
  uint64_t lastDisplaySeq;
  bool haveDisplaySeq;
  uint64_t lastPowerSeq;
  bool havePowerSeq;
  uint64_t lastPendingSeq;
} BridgeState;

static volatile sig_atomic_t gStopping = 0;
static volatile uint64_t gLatestPowerSeq = 0;
static CFRunLoopRef gMainRunLoop = NULL;

static uint64_t now_ms(void) {
  struct timespec ts = {0, 0};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static bool write_sysctl_int(const char *name, int val) {
  return sysctlbyname(name, NULL, NULL, &val, sizeof(val)) == 0;
}

static void set_kernel_defer_ms(int ms) {
  (void)write_sysctl_int("machdep.sm8750_policy_sleep_defer", ms);
}

static void ack_kernel_sleep(uint64_t seq) {
  if (seq == 0) return;
  int v = (int)(seq & 0x7fffffffULL);
  (void)write_sysctl_int("machdep.sm8750_policy_sleep_ack", v);
}

static void on_exit_signal(int sig) {
  (void)sig;
  gStopping = 1;
  int zero = 0;
  (void)sysctlbyname("machdep.sm8750_policy_sleep_defer", NULL, NULL, &zero, sizeof(zero));
  if (gMainRunLoop) CFRunLoopStop(gMainRunLoop);
}

static void write_shared_file(const char *path, const char *text) {
  // Non-atomic O_TRUNC write avoids sticky /Users/Shared rename EPERM (Pitfall #29).
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (fd >= 0) {
    size_t len = strlen(text);
    if (len > 0) (void)write(fd, text, len);
    close(fd);
    chmod(path, 0666);
  }
}

static bool read_shared_file(const char *path, char *buf, size_t cap) {
  if (!buf || cap == 0) return false;
  buf[0] = '\0';
  int fd = open(path, O_RDONLY);
  if (fd < 0) return false;
  ssize_t n = read(fd, buf, cap - 1);
  close(fd);
  if (n < 0) return false;
  buf[n] = '\0';
  return true;
}

static bool read_u64_prop(io_service_t svc, CFStringRef key, uint64_t *out) {
  if (svc == IO_OBJECT_NULL) return false;
  CFTypeRef ref = IORegistryEntryCreateCFProperty(svc, key, kCFAllocatorDefault, 0);
  if (!ref) return false;
  bool ok = false;
  if (CFGetTypeID(ref) == CFNumberGetTypeID()) {
    int64_t val = 0;
    if (CFNumberGetValue((CFNumberRef)ref, kCFNumberSInt64Type, &val) && val >= 0) {
      *out = (uint64_t)val;
      ok = true;
    }
  }
  CFRelease(ref);
  return ok;
}

static bool lock_on_sleep_enabled(void) {
  char buf[16];
  if (!read_shared_file(kLockOnSleepFlagPath, buf, sizeof(buf))) return false;
  return buf[0] == '1';
}

static bool is_console_at_loginwindow(uid_t *outDesktopUid) {
  uid_t uid = 0;
  gid_t gid = 0;
  CFStringRef user = SCDynamicStoreCopyConsoleUser(NULL, &uid, &gid);
  if (!user) {
    if (outDesktopUid) *outDesktopUid = 0;
    return true;
  }
  bool atLogin = (uid == 0 || CFEqual(user, CFSTR("loginwindow")) || CFStringGetLength(user) == 0);
  CFRelease(user);
  if (outDesktopUid) *outDesktopUid = atLogin ? 0 : uid;
  return atLogin;
}

static bool is_elden_unlock_authdb_enabled(void) {
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) return false;
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
  struct timeval tv = {0, 180000};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  strlcpy(addr.sun_path, kUnlockSockPath, sizeof(addr.sun_path));
  if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    close(fd);
    return false;
  }
  static const char req[] = "{\"cmd\":\"status\"}\n";
  if (write(fd, req, sizeof(req) - 1) != (ssize_t)(sizeof(req) - 1)) {
    close(fd);
    return false;
  }
  char buf[2048];
  size_t total = 0;
  while (total + 1 < sizeof(buf)) {
    ssize_t n = read(fd, buf + total, sizeof(buf) - 1 - total);
    if (n <= 0) break;
    total += (size_t)n;
    if (memchr(buf, '\n', total) != NULL) break;
  }
  close(fd);
  buf[total] = '\0';
  return strstr(buf, "\"authdbEnabled\":true") != NULL;
}

static void spawn_fallback_unlock_ctl_lock(uid_t desktopUid) {
  if (desktopUid < 500) return;
  if (access("/usr/local/bin/elden-unlock-ctl", X_OK) != 0) return;
  char uidBuf[32];
  char userSpec[32];
  snprintf(uidBuf, sizeof(uidBuf), "%u", (unsigned)desktopUid);
  snprintf(userSpec, sizeof(userSpec), "#%u", (unsigned)desktopUid);
  char *const argv[] = {"/bin/launchctl", "asuser", uidBuf, "/usr/bin/sudo", "-u", userSpec,
                        "/usr/local/bin/elden-unlock-ctl", "lock", NULL};
  pid_t pid = 0;
  if (posix_spawn(&pid, "/bin/launchctl", NULL, NULL, argv, environ) == 0 && pid > 0) {
    int status = 0;
    (void)waitpid(pid, &status, 0);
  }
}

typedef struct {
  io_service_t svc;
  uint64_t seq;
} PowerSleepTask;

static bool is_seq_still_pending(io_service_t svc, uint64_t mySeq) {
  if (gStopping) return false;
  if (__atomic_load_n(&gLatestPowerSeq, __ATOMIC_ACQUIRE) != mySeq) return false;
  uint64_t pending = 0;
  if (!read_u64_prop(svc, CFSTR("sm8750-policy-power-sleep-pending"), &pending)) return false;
  return pending == mySeq;
}

static bool ack_matches(const char *prefix, uint64_t seq) {
  char want[64];
  snprintf(want, sizeof(want), "%s %llu", prefix, (unsigned long long)seq);
  char got[64];
  if (!read_shared_file(kPowerKeyAckPath, got, sizeof(got))) return false;
  return strncmp(got, want, strlen(want)) == 0;
}

static void *power_sleep_worker(void *arg) {
  PowerSleepTask *task = (PowerSleepTask *)arg;
  const uint64_t mySeq = task->seq;
  io_service_t svc = task->svc;
  free(task);

  uid_t desktopUid = 0;
  const bool alreadyLocked = is_console_at_loginwindow(&desktopUid);
  const bool wantLock = !alreadyLocked && lock_on_sleep_enabled() && is_elden_unlock_authdb_enabled();

  if (!wantLock) {
    if (is_seq_still_pending(svc, mySeq)) {
      ack_kernel_sleep(mySeq);
    }
    IOObjectRelease(svc);
    return NULL;
  }

  // Write seq & clear ack, then post Darwin notification to EldenStatus (<20 ms instant black curtain).
  char reqBuf[32];
  snprintf(reqBuf, sizeof(reqBuf), "%llu\n", (unsigned long long)mySeq);
  write_shared_file(kPowerKeyReqPath, reqBuf);
  write_shared_file(kPowerKeyAckPath, "");
  (void)notify_post(kNotifyPrelock);

  const uint64_t t0 = now_ms();
  bool eldenStatusAcked = false;
  while (now_ms() - t0 < 300ULL) {
    if (!is_seq_still_pending(svc, mySeq)) {
      (void)notify_post(kNotifyCancel);
      IOObjectRelease(svc);
      return NULL;
    }
    if (ack_matches("PRELOCK", mySeq) || ack_matches("OFFCONSOLE", mySeq)) {
      eldenStatusAcked = true;
      break;
    }
    usleep(20000);
  }

  // Fallback ONLY if EldenStatus is not running: invoke SACSwitchToLoginWindow() once via elden-unlock-ctl,
  // then allow ~3.4 s for SecurityAgentHelper + FUSServer sessionWentOffConsole to finish before sleeping.
  if (!eldenStatusAcked) {
    if (is_seq_still_pending(svc, mySeq)) {
      spawn_fallback_unlock_ctl_lock(desktopUid);
    }
    while (now_ms() - t0 < 3600ULL) {
      if (!is_seq_still_pending(svc, mySeq)) {
        (void)notify_post(kNotifyCancel);
        IOObjectRelease(svc);
        return NULL;
      }
      usleep(40000);
    }
    if (is_seq_still_pending(svc, mySeq)) {
      ack_kernel_sleep(mySeq);
    }
    IOObjectRelease(svc);
    return NULL;
  }

  // Primary path: wait specifically for EldenStatus's "OFFCONSOLE <mySeq>" (fired inside
  // NSWorkspace.sessionDidResignActiveNotification AFTER EldenUnlockPlugin UI SHOWN & FUSServer
  // sessionWentOffConsole). Bounded strictly under the 5000 ms kernel watchdog.
  while (now_ms() - t0 < 4700ULL) {
    if (!is_seq_still_pending(svc, mySeq)) {
      (void)notify_post(kNotifyCancel);
      IOObjectRelease(svc);
      return NULL;
    }
    if (ack_matches("OFFCONSOLE", mySeq)) {
      // Brief 20 ms settle after sessionWentOffConsole (EldenUnlockPlugin UI SHOWN already completed ~100 ms earlier).
      usleep(20000);
      if (is_seq_still_pending(svc, mySeq)) {
        ack_kernel_sleep(mySeq);
      } else {
        (void)notify_post(kNotifyCancel);
      }
      IOObjectRelease(svc);
      return NULL;
    }
    usleep(15000);
  }

  // Safety fallback if OFFCONSOLE did not arrive within 4.7 s: still allow sleep.
  if (is_seq_still_pending(svc, mySeq)) {
    ack_kernel_sleep(mySeq);
  }
  IOObjectRelease(svc);
  return NULL;
}

static void sleep_display_now_legacy(void) {
  uid_t desktopUid = 0;
  if (lock_on_sleep_enabled() && !is_console_at_loginwindow(&desktopUid) && is_elden_unlock_authdb_enabled()) {
    spawn_fallback_unlock_ctl_lock(desktopUid);
    usleep(120000);
  }
  char *const argv[] = {"/usr/bin/pmset", "displaysleepnow", NULL};
  pid_t pid = 0;
  if (posix_spawn(&pid, "/usr/bin/pmset", NULL, NULL, argv, environ) == 0 && pid > 0) {
    int status = 0;
    (void)waitpid(pid, &status, 0);
  }
}

static void check_and_fire(BridgeState *st) {
  if (st->svc == IO_OBJECT_NULL) return;

  // 1. Deferred power-key sleep sequence (sm8750-sleep=1 Plan A path)
  uint64_t pseq = 0;
  if (read_u64_prop(st->svc, CFSTR("sm8750-policy-power-sleep-seq"), &pseq)) {
    if (!st->havePowerSeq) {
      st->lastPowerSeq = pseq;
      st->havePowerSeq = true;
    } else if (pseq > st->lastPowerSeq) {
      st->lastPowerSeq = pseq;
      __atomic_store_n(&gLatestPowerSeq, pseq, __ATOMIC_RELEASE);
      PowerSleepTask *task = (PowerSleepTask *)malloc(sizeof(PowerSleepTask));
      if (task) {
        IOObjectRetain(st->svc);
        task->svc = st->svc;
        task->seq = pseq;
        pthread_t th;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &attr, power_sleep_worker, task) != 0) {
          IOObjectRelease(st->svc);
          free(task);
          ack_kernel_sleep(pseq);
        }
        pthread_attr_destroy(&attr);
      } else {
        ack_kernel_sleep(pseq);
      }
    }
  }

  // If kernel cancelled a pending deferred sleep (double-press), immediately notify EldenStatus to drop curtain.
  uint64_t pending = 0;
  if (read_u64_prop(st->svc, CFSTR("sm8750-policy-power-sleep-pending"), &pending)) {
    if (st->lastPendingSeq != 0 && pending == 0) {
      (void)notify_post(kNotifyCancel);
    }
    st->lastPendingSeq = pending;
  }

  // 2. Legacy display-sleep sequence (sm8750-sleep=0)
  uint64_t dseq = 0;
  if (read_u64_prop(st->svc, CFSTR("sm8750-policy-display-sleep-seq"), &dseq)) {
    if (!st->haveDisplaySeq) {
      st->lastDisplaySeq = dseq;
      st->haveDisplaySeq = true;
    } else if (dseq > st->lastDisplaySeq) {
      st->lastDisplaySeq = dseq;
      sleep_display_now_legacy();
    }
  }
}

static void on_service_interest(void *refcon, io_service_t service, uint32_t messageType,
                                void *messageArgument) {
  (void)service;
  (void)messageArgument;
  BridgeState *st = (BridgeState *)refcon;
  if (!st) return;
  if (messageType == kIOMessageServicePropertyChange) {
    check_and_fire(st);
  } else if (messageType == kIOMessageServiceIsTerminated) {
    if (st->interest != IO_OBJECT_NULL) {
      IOObjectRelease(st->interest);
      st->interest = IO_OBJECT_NULL;
    }
    if (st->svc != IO_OBJECT_NULL) {
      IOObjectRelease(st->svc);
      st->svc = IO_OBJECT_NULL;
    }
    st->haveDisplaySeq = false;
    st->havePowerSeq = false;
    st->lastPendingSeq = 0;
  }
}

static void attach_if_needed(BridgeState *st) {
  if (st->svc != IO_OBJECT_NULL) return;
  io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("Sm8750Policy"));
  if (svc == IO_OBJECT_NULL) return;
  st->svc = svc;
  uint64_t initial = 0;
  st->lastDisplaySeq = read_u64_prop(svc, CFSTR("sm8750-policy-display-sleep-seq"), &initial) ? initial : 0;
  st->haveDisplaySeq = true;
  uint64_t pinit = 0;
  st->lastPowerSeq = read_u64_prop(svc, CFSTR("sm8750-policy-power-sleep-seq"), &pinit) ? pinit : 0;
  st->havePowerSeq = true;
  __atomic_store_n(&gLatestPowerSeq, st->lastPowerSeq, __ATOMIC_RELEASE);
  (void)IOServiceAddInterestNotification(st->notifyPort, svc, kIOGeneralInterest,
                                         on_service_interest, st, &st->interest);
  // Arm kernel pre-lock defer watchdog once attached to Sm8750Policy.
  set_kernel_defer_ms(kDeferWatchdogMs);
}

static void on_fallback_timer(CFRunLoopTimerRef timer, void *info) {
  (void)timer;
  BridgeState *st = (BridgeState *)info;
  if (!st) return;
  attach_if_needed(st);
  check_and_fire(st);
}

int main(void) {
  signal(SIGPIPE, SIG_IGN);
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_exit_signal;
  sigaction(SIGTERM, &sa, NULL);
  sigaction(SIGINT, &sa, NULL);

  BridgeState st;
  memset(&st, 0, sizeof(st));
  st.notifyPort = IONotificationPortCreate(kIOMainPortDefault);
  if (!st.notifyPort) return 1;

  gMainRunLoop = CFRunLoopGetCurrent();
  CFRunLoopSourceRef src = IONotificationPortGetRunLoopSource(st.notifyPort);
  CFRunLoopAddSource(gMainRunLoop, src, kCFRunLoopDefaultMode);

  attach_if_needed(&st);

  // Low-frequency fallback timer (500 ms) handles early boot attach & older kernels.
  CFRunLoopTimerContext tctx = {0, &st, NULL, NULL, NULL};
  CFRunLoopTimerRef timer = CFRunLoopTimerCreate(
      kCFAllocatorDefault, CFAbsoluteTimeGetCurrent() + 0.5, 0.5, 0, 0, on_fallback_timer, &tctx);
  if (timer) {
    CFRunLoopAddTimer(gMainRunLoop, timer, kCFRunLoopDefaultMode);
    CFRelease(timer);
  }

  CFRunLoopRun();

  set_kernel_defer_ms(0);
  if (st.interest != IO_OBJECT_NULL) IOObjectRelease(st.interest);
  if (st.svc != IO_OBJECT_NULL) IOObjectRelease(st.svc);
  IONotificationPortDestroy(st.notifyPort);
  return 0;
}
