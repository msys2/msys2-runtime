/* exit-process-tree.c: End-to-end tests for exit_process_tree(),
   getprocaddr*.exe CtrlRoutine injection, sigExeced synchronization,
   and kill -f handling on multi-process Win32 and mixed MSYS2 trees.

   This file is part of Cygwin / MSYS2.

   This software is a copyrighted work licensed under the terms of the
   Cygwin license.  Please consult the file "CYGWIN_LICENSE" for details. */

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <process.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/cygwin.h>
#include <sys/wait.h>
#include <unistd.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

static char g_suite_dir[PATH_MAX];
static char g_self_win[PATH_MAX];
static char g_helper_posix[PATH_MAX];
static char g_helper_win[PATH_MAX];
static char g_kill_posix[PATH_MAX];
static char g_kill_win[PATH_MAX];

struct test_case
{
  const char *tag;
  pid_t pid;
  int rfd;
  int count;
  unsigned long pids[3];
  HANDLE handles[3];
  char marker_posix[PATH_MAX];
  char marker_win[PATH_MAX];
};

static int
init_paths (void)
{
  char self_path[PATH_MAX];
  ssize_t n = readlink ("/proc/self/exe", self_path, sizeof (self_path) - 1);
  if (n <= 0)
    {
      perror ("readlink(/proc/self/exe)");
      return -1;
    }
  self_path[n] = '\0';

  if (cygwin_conv_path (CCP_POSIX_TO_WIN_A, self_path,
                        g_self_win, sizeof (g_self_win)) != 0)
    {
      perror ("cygwin_conv_path(self)");
      return -1;
    }

  /* Strip binary name (winsup.api/exit-process-tree.exe) and winsup.api dir */
  for (int i = 0; i < 2; i++)
    {
      char *slash = strrchr (self_path, '/');
      if (!slash)
        return -1;
      *slash = '\0';
    }

  int w = snprintf (g_suite_dir, sizeof (g_suite_dir), "%s", self_path);
  if (w <= 0 || (size_t) w >= sizeof (g_suite_dir))
    return -1;

  w = snprintf (g_helper_posix, sizeof (g_helper_posix),
                "%s/mingw/win32-proctree.exe", g_suite_dir);
  if (w <= 0 || (size_t) w >= sizeof (g_helper_posix))
    return -1;
  if (access (g_helper_posix, X_OK) != 0)
    {
      fprintf (stderr, "Helper missing or not executable: %s\n", g_helper_posix);
      return -1;
    }

  if (cygwin_conv_path (CCP_POSIX_TO_WIN_A, g_helper_posix,
                        g_helper_win, sizeof (g_helper_win)) != 0)
    {
      perror ("cygwin_conv_path(helper)");
      return -1;
    }

  if (access ("/usr/libexec/getprocaddr64.exe", F_OK) != 0
      && access ("/usr/libexec/getprocaddr32.exe", F_OK) != 0)
    {
      fprintf (stderr,
               "Console helper missing in testinst: /usr/libexec/getprocaddr*.exe\n");
      return -1;
    }

  w = snprintf (g_kill_posix, sizeof (g_kill_posix),
                "%s/../utils/kill.exe", g_suite_dir);
  if (w <= 0 || (size_t) w >= sizeof (g_kill_posix))
    return -1;
  if (access (g_kill_posix, X_OK) != 0)
    {
      fprintf (stderr, "kill.exe missing or not executable: %s\n", g_kill_posix);
      return -1;
    }
  if (cygwin_conv_path (CCP_POSIX_TO_WIN_A, g_kill_posix,
                        g_kill_win, sizeof (g_kill_win)) != 0)
    {
      perror ("cygwin_conv_path(kill)");
      return -1;
    }
  return 0;
}

static int
make_marker_paths (const char *tag, char *posix_buf, size_t posix_sz,
                   char *win_buf, size_t win_sz)
{
  int w = snprintf (posix_buf, posix_sz, "%s/exit-proctree-%d-%s.tmp",
                    g_suite_dir, (int) getpid (), tag);
  if (w <= 0 || (size_t) w >= posix_sz)
    return -1;
  unlink (posix_buf);
  if (cygwin_conv_path (CCP_POSIX_TO_WIN_A, posix_buf, win_buf, win_sz) != 0)
    {
      perror ("cygwin_conv_path(marker)");
      return -1;
    }
  return 0;
}

static int
read_line_timeout (int fd, HANDLE hpipe, char *buf, size_t cap, DWORD timeout_ms)
{
  if (cap == 0)
    return -1;
  buf[0] = '\0';

  if (fd >= 0)
    {
      int flags = fcntl (fd, F_GETFL, 0);
      if (flags >= 0)
        fcntl (fd, F_SETFL, flags | O_NONBLOCK);
    }

  ULONGLONG deadline = GetTickCount64 () + timeout_ms;
  size_t pos = 0;

  while (pos + 1 < cap)
    {
      char ch = 0;
      if (fd >= 0)
        {
          ssize_t r = read (fd, &ch, 1);
          if (r == 0)
            break;
          if (r < 0)
            {
              if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                {
                  buf[pos] = '\0';
                  return -1;
                }
              if (GetTickCount64 () >= deadline)
                {
                  buf[pos] = '\0';
                  return -1;
                }
              Sleep (10);
              continue;
            }
        }
      else
        {
          DWORD avail = 0, got = 0;
          if (!PeekNamedPipe (hpipe, NULL, 0, NULL, &avail, NULL))
            break;
          if (avail == 0)
            {
              if (GetTickCount64 () >= deadline)
                {
                  buf[pos] = '\0';
                  return -1;
                }
              Sleep (10);
              continue;
            }
          if (!ReadFile (hpipe, &ch, 1, &got, NULL) || got == 0)
            break;
        }
      if (ch == '\r')
        continue;
      if (ch == '\n')
        {
          buf[pos] = '\0';
          return 0;
        }
      buf[pos++] = ch;
    }

  buf[pos] = '\0';
  return pos > 0 ? 0 : -1;
}

static pid_t
waitpid_timeout (pid_t pid, int *status, DWORD timeout_ms)
{
  ULONGLONG deadline = GetTickCount64 () + timeout_ms;
  for (;;)
    {
      pid_t w = waitpid (pid, status, WNOHANG);
      if (w != 0)
        return w;
      if (GetTickCount64 () >= deadline)
        return 0;
      Sleep (10);
    }
}

static int
read_marker_file (const char *posix_path, char *buf, size_t cap)
{
  if (cap == 0)
    return -1;
  buf[0] = '\0';
  int fd = open (posix_path, O_RDONLY);
  if (fd < 0)
    return -1;
  ssize_t total = 0;
  while ((size_t) total + 1 < cap)
    {
      ssize_t r = read (fd, buf + total, cap - 1 - (size_t) total);
      if (r > 0)
        total += r;
      else if (r == 0)
        break;
      else if (errno != EINTR)
        {
          close (fd);
          buf[total] = '\0';
          return -1;
        }
    }
  close (fd);
  buf[total] = '\0';
  return (int) total;
}

static int
open_win32_pids (const char *tag, const unsigned long *pids,
                 HANDLE *handles, int count)
{
  for (int i = 0; i < count; i++)
    {
      handles[i] = pids[i]
        ? OpenProcess (SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION
                       | PROCESS_TERMINATE, FALSE, (DWORD) pids[i])
        : NULL;
      if (!handles[i])
        {
          fprintf (stderr, "%s: OpenProcess(%lu) failed: %lu\n",
                   tag, pids[i], (unsigned long) GetLastError ());
          return -1;
        }
    }
  return 0;
}

static int
expect_win32_exits (const char *tag, const HANDLE *handles,
                    const unsigned long *pids, int count, DWORD expected_ec)
{
  for (int i = 0; i < count; i++)
    {
      DWORD wait_res = WaitForSingleObject (handles[i], 2000);
      if (wait_res != WAIT_OBJECT_0)
        {
          fprintf (stderr,
                   "%s: node[%d] (pid %lu) did not exit (wait=0x%lx, err=%lu)\n",
                   tag, i, pids[i], (unsigned long) wait_res,
                   (unsigned long) GetLastError ());
          return -1;
        }
      DWORD win_ec = 0;
      if (!GetExitCodeProcess (handles[i], &win_ec))
        {
          fprintf (stderr,
                   "%s: node[%d] (pid %lu) GetExitCodeProcess failed: %lu\n",
                   tag, i, pids[i], (unsigned long) GetLastError ());
          return -1;
        }
      if (win_ec != expected_ec)
        {
          fprintf (stderr,
                   "%s: node[%d] (pid %lu) Win32 exit code = 0x%lx (expected 0x%lx)\n",
                   tag, i, pids[i], (unsigned long) win_ec,
                   (unsigned long) expected_ec);
          return -1;
        }
    }
  return 0;
}

static void
cleanup_tc (struct test_case *tc)
{
  if (tc->rfd >= 0)
    {
      close (tc->rfd);
      tc->rfd = -1;
    }

  for (int i = 0; i < 3; i++)
    {
      if (tc->handles[i] != NULL)
        {
          if (WaitForSingleObject (tc->handles[i], 0) == WAIT_TIMEOUT)
            {
              TerminateProcess (tc->handles[i], 99);
              WaitForSingleObject (tc->handles[i], 2000);
            }
          CloseHandle (tc->handles[i]);
          tc->handles[i] = NULL;
        }
    }

  if (tc->pid > 0)
    {
      int st = 0;
      if (waitpid (tc->pid, &st, WNOHANG) == 0)
        {
          kill (tc->pid, SIGKILL);
          waitpid_timeout (tc->pid, &st, 3000);
        }
      tc->pid = -1;
    }

  if (tc->marker_posix[0])
    {
      unlink (tc->marker_posix);
      tc->marker_posix[0] = '\0';
    }
}

static int
start_case (struct test_case *tc, const char *tag, const char *mode,
            int expected_pids, int use_marker,
            const char *arg3, const char *arg4)
{
  int pfd[2];
  char line[128] = "";

  memset (tc, 0, sizeof (*tc));
  tc->tag = tag;
  tc->pid = -1;
  tc->rfd = -1;
  tc->count = expected_pids;

  if (use_marker
      && make_marker_paths (tag, tc->marker_posix, sizeof (tc->marker_posix),
                            tc->marker_win, sizeof (tc->marker_win)) != 0)
    return -1;

  if (pipe (pfd) != 0)
    {
      perror ("pipe");
      cleanup_tc (tc);
      return -1;
    }

  pid_t pid = fork ();
  if (pid < 0)
    {
      perror ("fork");
      close (pfd[0]);
      close (pfd[1]);
      cleanup_tc (tc);
      return -1;
    }
  if (pid == 0)
    {
      close (pfd[0]);
      setsid ();
      int null_fd = open ("/dev/null", O_RDONLY);
      if (null_fd >= 0 && null_fd != STDIN_FILENO)
        {
          dup2 (null_fd, STDIN_FILENO);
          close (null_fd);
        }
      if (pfd[1] != STDOUT_FILENO)
        {
          dup2 (pfd[1], STDOUT_FILENO);
          close (pfd[1]);
        }
      const char *argv[] = {
        "win32-proctree", mode, tc->marker_win, arg3, arg4, NULL
      };
      execv (g_helper_posix, (char *const *) argv);
      _exit (127);
    }

  close (pfd[1]);
  tc->pid = pid;
  tc->rfd = pfd[0];

  int parsed = 0;
  if (read_line_timeout (tc->rfd, NULL, line, sizeof (line), 5000) == 0)
    parsed = sscanf (line, "READY %lu %lu %lu",
                     &tc->pids[0], &tc->pids[1], &tc->pids[2]);
  if (parsed != expected_pids)
    {
      fprintf (stderr, "%s: expected %d READY pids (got '%s')\n",
               tag, expected_pids, line);
      cleanup_tc (tc);
      return -1;
    }

  if (open_win32_pids (tag, tc->pids, tc->handles, expected_pids) != 0)
    {
      cleanup_tc (tc);
      return -1;
    }
  return 0;
}

static int
kill_and_expect_signal (struct test_case *tc, int signo, DWORD timeout_ms,
                        ULONGLONG *out_elapsed)
{
  int status = 0;
  ULONGLONG t0 = GetTickCount64 ();
  if (kill (tc->pid, signo) != 0)
    {
      perror (tc->tag);
      return -1;
    }
  pid_t w = waitpid_timeout (tc->pid, &status, timeout_ms);
  if (w != tc->pid)
    {
      int saved_errno = errno;
      DWORD child_wait = tc->handles[0]
        ? WaitForSingleObject (tc->handles[0], 0) : WAIT_FAILED;
      fprintf (stderr,
               "%s: waitpid %s (rc=%d, errno=%d, child_wait=0x%lx)\n",
               tc->tag, w == 0 ? "timed out" : "failed",
               (int) w, saved_errno, (unsigned long) child_wait);
      return -1;
    }
  tc->pid = -1;
  if (out_elapsed)
    *out_elapsed = GetTickCount64 () - t0;
  if (!WIFSIGNALED (status) || WTERMSIG (status) != signo)
    {
      fprintf (stderr, "%s: waitpid status 0x%x (expected sig %d)\n",
               tc->tag, (unsigned int) status, signo);
      return -1;
    }
  return 0;
}

static int
run_kill_exe (const char *tag, int use_winpid, const char *sig_name,
              unsigned long target_id)
{
  /* Launch via CreateProcessA (inheriting the raw Win32 environment block) so
     CYGWIN_TESTING=1 set by cygrun stays visible to kill.exe's initial_env();
     Cygwin execve() into another Cygwin binary filters the Win32 envblock down
     to spenvs[], putting kill.exe in a different shared-memory namespace. */
  char cmdline[PATH_MAX + 96];
  int w = snprintf (cmdline, sizeof (cmdline),
                    use_winpid ? "\"%s\" -f -s %s -W %lu"
                               : "\"%s\" -f -s %s %lu",
                    g_kill_win, sig_name, target_id);
  if (w <= 0 || (size_t) w >= sizeof (cmdline))
    return -1;

  STARTUPINFOA si;
  PROCESS_INFORMATION pi;
  memset (&si, 0, sizeof (si));
  si.cb = sizeof (si);
  memset (&pi, 0, sizeof (pi));
  if (!CreateProcessA (g_kill_win, cmdline, NULL, NULL, FALSE,
                       CREATE_NO_WINDOW, NULL, NULL, &si, &pi))
    {
      fprintf (stderr, "%s: CreateProcessA(kill.exe) failed: %lu\n",
               tag, (unsigned long) GetLastError ());
      return -1;
    }
  CloseHandle (pi.hThread);

  DWORD ec = 1;
  if (WaitForSingleObject (pi.hProcess, 8000) != WAIT_OBJECT_0)
    {
      fprintf (stderr, "%s: kill.exe timed out\n", tag);
      TerminateProcess (pi.hProcess, 1);
      WaitForSingleObject (pi.hProcess, 2000);
      CloseHandle (pi.hProcess);
      return -1;
    }
  if (!GetExitCodeProcess (pi.hProcess, &ec) || ec != 0)
    {
      fprintf (stderr, "%s: kill.exe failed with exit code %lu\n",
               tag, (unsigned long) ec);
      CloseHandle (pi.hProcess);
      return -1;
    }
  CloseHandle (pi.hProcess);
  return 0;
}

static int
expect_marker_eq (struct test_case *tc, const char *expected)
{
  char marker[256] = "";
  if (read_marker_file (tc->marker_posix, marker, sizeof (marker)) <= 0
      || strcmp (marker, expected) != 0)
    {
      fprintf (stderr, "%s: unexpected marker '%s'\n", tc->tag, marker);
      return -1;
    }
  return 0;
}

static int
expect_marker_has (struct test_case *tc, const char *needle)
{
  char marker[256] = "";
  if (read_marker_file (tc->marker_posix, marker, sizeof (marker)) <= 0
      || strstr (marker, needle) == NULL)
    {
      fprintf (stderr, "%s: missing '%s' in marker '%s'\n",
               tc->tag, needle, marker);
      return -1;
    }
  return 0;
}

/* 1. Multi-threaded lock-holder graceful SIGTERM exit (no ExitProcess injection)
 * 2-3. 3-level Win32 coordinator -> worker -> leaf top-down SIGINT / SIGTERM
 * 4. Win32 coordinator -> MSYS2 child top-down SIGTERM ordering */
static int
test_graceful_case (const char *tag, const char *mode, int count,
                    const char *arg3, int signo, const char *expected_marker)
{
  struct test_case tc;
  ULONGLONG elapsed = 0;
  int rc = 1;

  if (start_case (&tc, tag, mode, count, 1, arg3, NULL) != 0)
    return 1;
  if (kill_and_expect_signal (&tc, signo, 5000, &elapsed) != 0)
    goto out;
  if (elapsed >= 4500)
    {
      fprintf (stderr, "%s: took %llu ms (expected < 4500 ms)\n",
               tag, (unsigned long long) elapsed);
      goto out;
    }
  if (expect_win32_exits (tag, tc.handles, tc.pids, count, 0) != 0)
    goto out;
  if (expect_marker_eq (&tc, expected_marker) != 0)
    goto out;
  rc = 0;
out:
  cleanup_tc (&tc);
  return rc;
}

/* 5. Interactive REPL catching CTRL_C_EVENT without exiting:
 *    - Survives multiple SIGINT signals (exactly one event per kill())
 *    - Cleanly exits on SIGQUIT with WTERMSIG == SIGQUIT
 *    - When catching SIGINT and exiting normally via ExitProcess(0),
 *      exceptions.cc clears sigExeced so waitpid() reports WIFEXITED(0). */
static int
test_repl (void)
{
  struct test_case tc;
  char line[128] = "";
  int status = 0, rc = 1;

  if (start_case (&tc, "repl", "repl", 1, 1, NULL, NULL) != 0)
    return 1;
  for (int attempt = 1; attempt <= 2; attempt++)
    {
      char expected[32];
      snprintf (expected, sizeof (expected), "SIGINT %d", attempt);
      line[0] = '\0';
      if (kill (tc.pid, SIGINT) != 0
          || read_line_timeout (tc.rfd, NULL, line, sizeof (line), 5000) != 0
          || strcmp (line, expected) != 0)
        {
          fprintf (stderr, "repl: expected '%s', got '%s'\n", expected, line);
          goto out;
        }
      /* Wait past coordinator_grace_ms (200ms) so exceptions.cc clears
       * sigExeced and verify SIGINT is neither fatal nor re-queued. */
      Sleep (300);
      if (WaitForSingleObject (tc.handles[0], 0) != WAIT_TIMEOUT
          || waitpid (tc.pid, &status, WNOHANG) != 0)
        {
          fprintf (stderr, "repl: exited unexpectedly on SIGINT #%d\n", attempt);
          goto out;
        }
    }
  if (kill_and_expect_signal (&tc, SIGQUIT, 5000, NULL) != 0
      || expect_win32_exits ("repl", tc.handles, tc.pids, 1, 0) != 0
      || expect_marker_eq (&tc, "SIGINT_COUNT=2\n") != 0)
    goto out;
  cleanup_tc (&tc);

  if (start_case (&tc, "repl-normal-exit", "repl-normal-exit", 1, 1,
                  NULL, NULL) != 0)
    return 1;
  line[0] = '\0';
  if (kill (tc.pid, SIGINT) != 0
      || read_line_timeout (tc.rfd, NULL, line, sizeof (line), 5000) != 0
      || strcmp (line, "SIGINT 1") != 0)
    {
      fprintf (stderr, "repl-normal-exit: expected 'SIGINT 1', got '%s'\n", line);
      goto out;
    }
  if (waitpid_timeout (tc.pid, &status, 5000) != tc.pid)
    {
      fprintf (stderr, "repl-normal-exit: waitpid timed out\n");
      goto out;
    }
  tc.pid = -1;
  if (!WIFEXITED (status) || WEXITSTATUS (status) != 0)
    {
      fprintf (stderr, "repl-normal-exit: status 0x%x (expected exit 0)\n",
               (unsigned int) status);
      goto out;
    }
  if (expect_marker_eq (&tc, "REPL_NORMAL_EXIT\n") != 0)
    goto out;
  rc = 0;
out:
  cleanup_tc (&tc);
  return rc;
}

/* 6. Background Win32 process with SetConsoleCtrlHandler(NULL, TRUE):
 *    ignores CTRL_C_EVENT on SIGINT, terminates on SIGTERM (CTRL_BREAK_EVENT)
 *    with WTERMSIG == SIGTERM and STATUS_CONTROL_C_EXIT. */
static int
test_ignore_ctrl_c (void)
{
  struct test_case tc;
  int status = 0, rc = 1;

  if (start_case (&tc, "ignore-ctrl-c", "ignore-ctrl-c", 1, 0, NULL, NULL) != 0)
    return 1;
  if (kill (tc.pid, SIGINT) != 0)
    goto out;
  Sleep (400);
  if (WaitForSingleObject (tc.handles[0], 0) != WAIT_TIMEOUT
      || waitpid (tc.pid, &status, WNOHANG) != 0)
    {
      fprintf (stderr, "ignore-ctrl-c: died on SIGINT\n");
      goto out;
    }
  if (kill_and_expect_signal (&tc, SIGTERM, 5000, NULL) != 0
      || expect_win32_exits ("ignore-ctrl-c", tc.handles, tc.pids, 1,
                             (DWORD) STATUS_CONTROL_C_EXIT) != 0)
    goto out;
  rc = 0;
out:
  cleanup_tc (&tc);
  return rc;
}

/* 7. Stubborn 3-level Win32 tree on SIGTERM (grace + TerminateProcess fallback)
 *    and SIGKILL (immediate TerminateProcess, no CtrlRoutine). */
static int
test_stubborn_tree (int signo, const char *tag)
{
  struct test_case tc;
  ULONGLONG elapsed = 0;
  int rc = 1;

  if (start_case (&tc, tag, "stubborn-tree", 3, 1, NULL, NULL) != 0)
    return 1;
  if (kill_and_expect_signal (&tc, signo, 8000, &elapsed) != 0)
    goto out;
  if (signo == SIGTERM && (elapsed < 400 || elapsed >= 8000))
    {
      fprintf (stderr, "%s: elapsed %llu ms (expected ~500ms grace)\n",
               tag, (unsigned long long) elapsed);
      goto out;
    }
  if (expect_win32_exits (tag, tc.handles, tc.pids, 3,
                          (DWORD) (128 + signo)) != 0)
    goto out;
  if (signo == SIGTERM)
    {
      /* Assert root and worker received CTRL_BREAK_EVENT; worker runs right
       * after the 200ms coordinator settle wait within the 500ms budget, while
       * leaf (a 3rd getprocaddr*.exe spawn) may legitimately be skipped if
       * worker's helper takes >= 300ms on a busy CI runner. Depth-2 LEAF_BREAK
       * is still asserted by mixed-spawn-term / mixed-exec-term where the
       * middle node is an MSYS2 kill(). */
      if (expect_marker_has (&tc, "GOT_BREAK\n") != 0
          || expect_marker_has (&tc, "WORKER_BREAK\n") != 0)
        goto out;
    }
  else if (access (tc.marker_posix, F_OK) == 0)
    {
      fprintf (stderr, "%s: CtrlRoutine unexpectedly ran on SIGKILL\n", tag);
      goto out;
    }
  rc = 0;
out:
  cleanup_tc (&tc);
  return rc;
}

/* 8. DefaultHandler Win32 process exits with STATUS_CONTROL_C_EXIT for both
 *    CTRL_C_EVENT and CTRL_BREAK_EVENT; verify pinfo::set_exit_code() preserves
 *    SIGINT, SIGTERM, and SIGQUIT. */
static int
test_default_handler (int signo, const char *tag)
{
  struct test_case tc;
  int rc = 1;

  if (start_case (&tc, tag, "default-handler", 1, 0, NULL, NULL) != 0)
    return 1;
  if (kill_and_expect_signal (&tc, signo, 5000, NULL) != 0
      || expect_win32_exits (tag, tc.handles, tc.pids, 1,
                             (DWORD) STATUS_CONTROL_C_EXIT) != 0)
    goto out;
  rc = 0;
out:
  cleanup_tc (&tc);
  return rc;
}

/* 9a. Standalone Win32 tree via `kill.exe -f -s TERM -W <winpid>`. */
static int
test_kill_util_winpid (void)
{
  struct test_case tc;
  char cmdline[PATH_MAX * 2 + 64], line[128] = "";
  HANDLE pipe_rd = NULL, pipe_wr = NULL;
  SECURITY_ATTRIBUTES sa;
  STARTUPINFOA si;
  PROCESS_INFORMATION pi;
  int rc = 1;

  memset (&tc, 0, sizeof (tc));
  tc.tag = "kill-util-winpid";
  tc.pid = -1;
  tc.rfd = -1;

  if (make_marker_paths (tc.tag, tc.marker_posix, sizeof (tc.marker_posix),
                         tc.marker_win, sizeof (tc.marker_win)) != 0)
    return 1;

  memset (&sa, 0, sizeof (sa));
  sa.nLength = sizeof (sa);
  sa.bInheritHandle = TRUE;
  if (!CreatePipe (&pipe_rd, &pipe_wr, &sa, 0))
    goto out;
  SetHandleInformation (pipe_rd, HANDLE_FLAG_INHERIT, 0);

  int w = snprintf (cmdline, sizeof (cmdline), "\"%s\" tree-coord \"%s\"",
                    g_helper_win, tc.marker_win);
  if (w <= 0 || (size_t) w >= sizeof (cmdline))
    goto out;

  memset (&si, 0, sizeof (si));
  si.cb = sizeof (si);
  si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  si.hStdInput = INVALID_HANDLE_VALUE;
  si.hStdOutput = pipe_wr;
  si.hStdError = INVALID_HANDLE_VALUE;
  memset (&pi, 0, sizeof (pi));

  if (!CreateProcessA (g_helper_win, cmdline, NULL, NULL, TRUE,
                       CREATE_NO_WINDOW, NULL, NULL, &si, &pi))
    goto out;
  CloseHandle (pi.hThread);
  CloseHandle (pipe_wr);
  pipe_wr = NULL;
  tc.handles[0] = pi.hProcess;

  if (read_line_timeout (-1, pipe_rd, line, sizeof (line), 5000) != 0
      || sscanf (line, "READY %lu %lu %lu",
                 &tc.pids[0], &tc.pids[1], &tc.pids[2]) != 3)
    {
      fprintf (stderr, "%s: failed to read READY (got '%s')\n", tc.tag, line);
      goto out;
    }
  CloseHandle (pipe_rd);
  pipe_rd = NULL;

  if (open_win32_pids (tc.tag, &tc.pids[1], &tc.handles[1], 2) != 0
      || run_kill_exe (tc.tag, 1, "TERM", tc.pids[0]) != 0
      || expect_win32_exits (tc.tag, tc.handles, tc.pids, 3, 0) != 0
      || expect_marker_eq (&tc, "TREE_ORDER_OK\n") != 0)
    goto out;
  rc = 0;
out:
  if (pipe_rd)
    CloseHandle (pipe_rd);
  if (pipe_wr)
    CloseHandle (pipe_wr);
  cleanup_tc (&tc);
  return rc;
}

/* 9b. Captive mixed Win32 -> MSYS2 -> Win32 tree via `kill.exe -f -s TERM <pid>`
 *     (without -W), exercising kill.cc's CW_GETPINFO_FULL drain loop and
 *     exit_process.h's external CW_NEXTPID lookup. */
static int
test_kill_util_cygpid (void)
{
  struct test_case tc;
  int status = 0, rc = 1;

  if (start_case (&tc, "kill-util-cygpid", "mixed-tree", 3, 1,
                  g_self_win, "--msys-bridge-spawn") != 0)
    return 1;
  if (run_kill_exe (tc.tag, 0, "TERM", (unsigned long) tc.pid) != 0)
    goto out;
  if (waitpid_timeout (tc.pid, &status, 8000) != tc.pid)
    {
      fprintf (stderr, "%s: waitpid timed out\n", tc.tag);
      goto out;
    }
  tc.pid = -1;
  if (!WIFSIGNALED (status) || WTERMSIG (status) != SIGTERM)
    {
      fprintf (stderr, "%s: waitpid status 0x%x (expected SIGTERM)\n",
               tc.tag, (unsigned int) status);
      goto out;
    }
  if (expect_win32_exits (tc.tag, &tc.handles[0], &tc.pids[0], 1,
                          (DWORD) (128 + SIGTERM)) != 0
      || WaitForSingleObject (tc.handles[1], 2000) != WAIT_OBJECT_0
      || expect_win32_exits (tc.tag, &tc.handles[2], &tc.pids[2], 1,
                             (DWORD) (128 + SIGTERM)) != 0)
    goto out;
  rc = 0;
out:
  cleanup_tc (&tc);
  return rc;
}

/* 10. Mixed Win32 -> MSYS2 -> {Win32, MSYS2} trees across spawn, _P_OVERLAY
 *     exec, SIGTERM, SIGKILL, and SIGINT. */
static int
test_mixed_tree (const char *bridge_mode, int signo, int leaf_is_msys,
                 const char *tag)
{
  struct test_case tc;
  int status = 0, rc = 1;

  if (start_case (&tc, tag, "mixed-tree", 3, 1, g_self_win, bridge_mode) != 0)
    return 1;

  if (signo == SIGINT)
    {
      if (kill (tc.pid, SIGINT) != 0)
        goto out;
      if (WaitForSingleObject (tc.handles[1], 3000) != WAIT_OBJECT_0)
        {
          fprintf (stderr, "%s: MSYS2 bridge did not exit on SIGINT\n", tag);
          goto out;
        }
      /* Allow exit_process_tree() to finish signaling the Win32 leaf via
       * getprocaddr*.exe before asserting both Win32 nodes stayed alive. */
      Sleep (300);
      if (WaitForSingleObject (tc.handles[0], 0) != WAIT_TIMEOUT
          || WaitForSingleObject (tc.handles[2], 0) != WAIT_TIMEOUT
          || waitpid (tc.pid, &status, WNOHANG) != 0)
        {
          fprintf (stderr, "%s: stubborn Win32 node died on SIGINT\n", tag);
          goto out;
        }
      rc = 0;
      goto out;
    }

  if (kill_and_expect_signal (&tc, signo, 8000, NULL) != 0)
    goto out;

  if (expect_win32_exits (tag, &tc.handles[0], &tc.pids[0], 1,
                          (DWORD) (128 + signo)) != 0)
    goto out;

  DWORD bridge_ec = 0;
  if (WaitForSingleObject (tc.handles[1], 2000) != WAIT_OBJECT_0
      || !GetExitCodeProcess (tc.handles[1], &bridge_ec))
    {
      fprintf (stderr, "%s: MSYS2 bridge did not exit\n", tag);
      goto out;
    }

  if (leaf_is_msys)
    {
      if (WaitForSingleObject (tc.handles[2], 2000) != WAIT_OBJECT_0)
        {
          fprintf (stderr, "%s: exec'd MSYS2 leaf did not exit\n", tag);
          goto out;
        }
      if (bridge_ec == (DWORD) (128 + signo))
        {
          fprintf (stderr, "%s: _P_OVERLAY MSYS2 stub was TerminateProcess'd\n",
                   tag);
          goto out;
        }
    }
  else if (expect_win32_exits (tag, &tc.handles[2], &tc.pids[2], 1,
                               (DWORD) (128 + signo)) != 0)
    goto out;

  if (signo == SIGTERM)
    {
      if (expect_marker_has (&tc, "GOT_BREAK\n") != 0)
        goto out;
      if (!leaf_is_msys && expect_marker_has (&tc, "LEAF_BREAK\n") != 0)
        goto out;
    }
  else if (access (tc.marker_posix, F_OK) == 0)
    {
      fprintf (stderr, "%s: CtrlRoutine unexpectedly ran on SIGKILL\n", tag);
      goto out;
    }

  rc = 0;
out:
  cleanup_tc (&tc);
  return rc;
}

static void
coord_child_sigterm (int sig)
{
  (void) sig;
  _exit (99);
}

static int
run_helper_mode (int argc, char **argv)
{
  char path[PATH_MAX];

  if (argc == 4 && strcmp (argv[1], "--msys-bridge-spawn") == 0)
    {
      if (cygwin_conv_path (CCP_WIN_A_TO_POSIX, argv[2], path, sizeof (path)))
        return 2;
      spawnl (_P_WAIT, path, "win32-proctree", "stubborn-leaf",
              argv[3], (char *) NULL);
      return 0;
    }
  if (argc == 4 && strcmp (argv[1], "--msys-bridge-exec") == 0)
    {
      if (cygwin_conv_path (CCP_WIN_A_TO_POSIX, argv[2], path, sizeof (path)))
        return 2;
      execl (path, "win32-proctree", "stubborn-leaf", argv[3], (char *) NULL);
      return 2;
    }
  if (argc == 4 && strcmp (argv[1], "--msys-bridge-exec-msys") == 0)
    {
      ssize_t n = readlink ("/proc/self/exe", path, sizeof (path) - 1);
      if (n <= 0)
        return 2;
      path[n] = '\0';
      execl (path, "exit-process-tree", "--msys-sleep", (char *) NULL);
      return 2;
    }
  if (argc == 2 && strcmp (argv[1], "--msys-sleep") == 0)
    {
      printf ("LEAF_READY %lu\n", (unsigned long) GetCurrentProcessId ());
      fflush (stdout);
      for (;;)
        sleep (15);
    }
  if (argc == 2 && strcmp (argv[1], "--msys-coord-child") == 0)
    {
      char ch = 0;
      signal (SIGTERM, coord_child_sigterm);
      printf ("CHILD_READY %lu\n", (unsigned long) GetCurrentProcessId ());
      fflush (stdout);
      return (read (STDIN_FILENO, &ch, 1) == 1 && ch == 'Q') ? 0 : 98;
    }
  return -1;
}

int
main (int argc, char **argv)
{
  int hrc = run_helper_mode (argc, argv);
  if (hrc >= 0)
    return hrc;

  if (init_paths () != 0)
    return 1;

  if (test_graceful_case ("mt-term", "mt-graceful-term", 1, NULL,
                          SIGTERM, "MT_CLEAN_OK\n") != 0)
    return 1;
  if (test_graceful_case ("tree-sigint", "tree-coord", 3, NULL,
                          SIGINT, "TREE_ORDER_OK\n") != 0)
    return 1;
  if (test_graceful_case ("tree-sigterm", "tree-coord", 3, NULL,
                          SIGTERM, "TREE_ORDER_OK\n") != 0)
    return 1;
  if (test_graceful_case ("mixed-coord-term", "mixed-coord", 2, g_self_win,
                          SIGTERM, "MIXED_ORDER_OK\n") != 0)
    return 1;
  if (test_repl () != 0)
    return 1;
  if (test_ignore_ctrl_c () != 0)
    return 1;
  if (test_stubborn_tree (SIGTERM, "stubborn-term") != 0)
    return 1;
  if (test_stubborn_tree (SIGKILL, "stubborn-kill") != 0)
    return 1;
  if (test_kill_util_winpid () != 0)
    return 1;
  if (test_kill_util_cygpid () != 0)
    return 1;
  if (test_default_handler (SIGINT, "default-sigint") != 0)
    return 1;
  if (test_default_handler (SIGTERM, "default-sigterm") != 0)
    return 1;
  if (test_default_handler (SIGQUIT, "default-sigquit") != 0)
    return 1;
  if (test_mixed_tree ("--msys-bridge-spawn", SIGTERM, 0,
                       "mixed-spawn-term") != 0)
    return 1;
  if (test_mixed_tree ("--msys-bridge-exec", SIGTERM, 0,
                       "mixed-exec-term") != 0)
    return 1;
  if (test_mixed_tree ("--msys-bridge-exec-msys", SIGTERM, 1,
                       "mixed-exec-msys") != 0)
    return 1;
  if (test_mixed_tree ("--msys-bridge-spawn", SIGKILL, 0,
                       "mixed-spawn-kill") != 0)
    return 1;
  if (test_mixed_tree ("--msys-bridge-spawn", SIGINT, 0,
                       "mixed-spawn-sigint") != 0)
    return 1;

  return 0;
}
