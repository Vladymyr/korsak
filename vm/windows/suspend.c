/* Request S3 using the actual Windows API and enable its required privilege. */
#include <windows.h>
#include <powrprof.h>
#include <stdio.h>

int main(void) {
  HANDLE token;
  if (!OpenProcessToken(GetCurrentProcess(),
                        TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
    fprintf(stderr, "OpenProcessToken failed: %lu\n", GetLastError());
    return 1;
  }

  TOKEN_PRIVILEGES privileges = {.PrivilegeCount = 1};
  privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
  if (!LookupPrivilegeValueW(NULL, L"SeShutdownPrivilege",
                             &privileges.Privileges[0].Luid) ||
      !AdjustTokenPrivileges(token, FALSE, &privileges, 0, NULL, NULL) ||
      GetLastError() != ERROR_SUCCESS) {
    fprintf(stderr, "Enabling SeShutdownPrivilege failed: %lu\n",
            GetLastError());
    CloseHandle(token);
    return 1;
  }
  CloseHandle(token);

  if (!SetSuspendState(FALSE, FALSE, FALSE)) {
    fprintf(stderr, "SetSuspendState failed: %lu\n", GetLastError());
    return 1;
  }
  return 0;
}
