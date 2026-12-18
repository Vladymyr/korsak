/* sleepwake <sleep|hibernate|shutdown-h> <countdown_s> <wake_after_s>
 * [--no-input] Hardware test helper. Arms a resume-capable waitable timer, then
 * enters S3 with SetSuspendState, S4 with SetSuspendState or S4 with shutdown
 * /h. After wake it sends a zero mouse move so Windows treats the user as
 * present. */
#include <windows.h>
#include <powrprof.h>
#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
#include <errno.h>
#include <string.h>

static void stamp(const char* what) {
  SYSTEMTIME t;
  GetSystemTime(&t);
  ULONGLONG unbiased = 0;
  QueryUnbiasedInterruptTime(&unbiased);
  printf("%04u-%02u-%02uT%02u:%02u:%02u.%03uZ tick=%llu awake=%llu %s\n",
         t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond,
         t.wMilliseconds, (unsigned long long)GetTickCount64(),
         (unsigned long long)(unbiased / 10000u), what);
  fflush(stdout);
}

static BOOL enable_shutdown_privilege(void) {
  HANDLE token;
  TOKEN_PRIVILEGES tp = {.PrivilegeCount = 1};
  if (!OpenProcessToken(GetCurrentProcess(),
                        TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token))
    return FALSE;
  LookupPrivilegeValueA(NULL, "SeShutdownPrivilege", &tp.Privileges[0].Luid);
  tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
  AdjustTokenPrivileges(token, FALSE, &tp, 0, NULL, NULL);
  DWORD err = GetLastError();
  CloseHandle(token);
  return err == ERROR_SUCCESS;
}

static int seconds(const char* value) {
  if (!*value || value[strspn(value, "0123456789")]) return -1;
  errno = 0;
  long n = strtol(value, NULL, 10);
  return errno || n > INT_MAX ? -1 : (int)n;
}

int main(int argc, char** argv) {
  if (argc < 4 || argc > 5 || (argc == 5 && strcmp(argv[4], "--no-input")) ||
      (strcmp(argv[1], "sleep") && strcmp(argv[1], "hibernate") &&
       strcmp(argv[1], "shutdown-h")) ||
      seconds(argv[2]) < 0 || seconds(argv[3]) <= 0) {
    fprintf(stderr,
            "usage: sleepwake <sleep|hibernate|shutdown-h> <countdown_s> "
            "<wake_after_s> "
            "[--no-input]\n");
    return 2;
  }
  BOOLEAN hibernate = strcmp(argv[1], "hibernate") == 0;
  BOOL shutdown_h = strcmp(argv[1], "shutdown-h") == 0;
  int countdown = seconds(argv[2]), wake_after = seconds(argv[3]);
  BOOL input = !(argc > 4 && strcmp(argv[4], "--no-input") == 0);
  if (!enable_shutdown_privilege()) {
    stamp("ERROR SeShutdownPrivilege");
    return 1;
  }
  for (int i = countdown; i > 0; --i) {
    if (i % 10 == 0 || i <= 5) {
      char b[64];
      sprintf(b, "countdown %d", i);
      stamp(b);
    }
    Sleep(1000);
  }
  HANDLE timer = CreateWaitableTimerW(NULL, TRUE, NULL);
  LARGE_INTEGER due;
  due.QuadPart = -(LONGLONG)wake_after * 10000000LL;
  if (!timer || !SetWaitableTimer(timer, &due, 0, NULL, NULL, TRUE)) {
    stamp("ERROR SetWaitableTimer");
    return 1;
  }
  if (GetLastError() == ERROR_NOT_SUPPORTED)
    stamp("WARN timer resume not supported");
  BOOLEAN ok;
  DWORD err = 0;
  if (shutdown_h) {
    stamp("running shutdown /h");
    int rc = system("shutdown.exe /h");
    ok = rc == 0;
    err = (DWORD)rc;
  } else {
    stamp(hibernate ? "SetSuspendState(hibernate) call"
                    : "SetSuspendState(sleep) call");
    ok = SetSuspendState(hibernate, FALSE, FALSE);
    err = GetLastError();
  }
  char b[96];
  sprintf(b, "SetSuspendState returned %d err=%lu", ok, ok ? 0 : err);
  stamp(b);
  WaitForSingleObject(timer, (DWORD)(wake_after + 120) * 1000u);
  stamp("timer signaled or wait expired");
  if (input) {
    Sleep(3000);
    INPUT in = {0};
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = MOUSEEVENTF_MOVE;
    SendInput(1, &in, sizeof in);
    SetThreadExecutionState(ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);
    stamp("sent zero mouse move (user presence)");
  }
  return ok ? 0 : 1;
}
