/*
 * Copyright 2025 International Digital Economy Academy
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <stdint.h>
#include <moonbit.h>

#if defined(_WIN32)

#include <windows.h>

typedef struct {
  DWORD in;
  DWORD out;
} tty_state_t;

#elif defined(__linux__)

#include <sys/ioctl.h>
#include <asm/ioctls.h>
#include <asm/termbits.h>

typedef int HANDLE;
// We use `struct termios2` from the Linux UAPI for stable ABI.
typedef struct termios2 tty_state_t;

#elif defined(__MACH__)

#include <errno.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <termios.h>
#include <unistd.h>

typedef int HANDLE;
typedef struct termios tty_state_t;

#endif

#ifndef _WIN32
// On macOS `/dev/tty` cannot be polled. We use `KERN_PROC_PID` then `devname`
// to find the actual device behind it.
MOONBIT_EXPORT
const char *moonbit_rt_tty_name(void) {
#if defined(__linux__)
  return "tty";
#elif defined(__MACH__)
  struct kinfo_proc info;
  size_t info_len = sizeof(info);
  int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid() };
  if (sysctl(mib, 4, &info, &info_len, NULL, 0) < 0)
    return NULL;

  if (info.kp_eproc.e_tdev == NODEV) {
    errno = ENXIO;
    return NULL;
  }
  char *dev_name = devname(info.kp_eproc.e_tdev, S_IFCHR);
  if (!dev_name)
    errno = ENXIO;
  return dev_name;
#endif
}
#endif

MOONBIT_EXPORT
int32_t moonbit_rt_tty_get_state(HANDLE input, HANDLE output, tty_state_t *state) {
#if defined(_WIN32)
  if (!GetConsoleMode(input, &state->in) || !GetConsoleMode(output, &state->out))
    return -1;
#elif defined(__linux__)
  (void)output;
  if (ioctl(input, TCGETS2, state) < 0)
    return -1;
#elif defined(__MACH__)
  (void)output;
  if (tcgetattr(input, state) < 0)
    return -1;
#endif

  return 0;
}

MOONBIT_EXPORT
int32_t moonbit_rt_tty_set_state(HANDLE input, HANDLE output, const tty_state_t *state) {
#if defined(_WIN32)
  if (!SetConsoleMode(input, state->in) || !SetConsoleMode(output, state->out))
    return -1;
  return 0;
#elif defined(__linux__)
  (void)output;
  return ioctl(input, TCSETS2, state);
#elif defined(__MACH__)
  (void)output;
  return tcsetattr(input, TCSANOW, state);
#endif
}

MOONBIT_EXPORT
int64_t moonbit_rt_tty_size(HANDLE output) {
  int64_t rows, cols;
#ifdef _WIN32
  CONSOLE_SCREEN_BUFFER_INFO info;
  if (!GetConsoleScreenBufferInfo(output, &info))
    return -1;

  // `dwSize` includes scrollback
  rows = info.srWindow.Bottom - info.srWindow.Top + 1;
  cols = info.srWindow.Right - info.srWindow.Left + 1;
#else
  struct winsize ws;
  if (ioctl(output, TIOCGWINSZ, &ws) < 0)
    return -1;

  rows = ws.ws_row;
  cols = ws.ws_col;
#endif

  return (rows << 32) | cols;
}

// Only Windows needs a job: on Unix the terminal is read through the event bus
#ifdef _WIN32

struct worker;
struct worker *moonbit_rt_get_current_worker(void);
int32_t moonbit_rt_enter_cancellable_region(struct worker *worker);
void moonbit_rt_leave_cancellable_region(struct worker *worker);
void *moonbit_rt_make_job(
  int32_t size,
  void (*free)(void*),
  int32_t (*worker)(void*, int32_t*),
  int32_t (*cancel_handler)(void*)
);

#define MAKE_JOB(name, cancel_handler) (struct name##_job*)moonbit_rt_make_job(\
  sizeof(struct name##_job),\
  (void (*)(void*))free_##name##_job,\
  (int32_t (*)(void*, int32_t*)) name##_job_worker,\
  (int32_t (*)(void*))cancel_handler\
)

enum {
  TTY_READ_RESIZED = -1,
};

struct read_console_input_job {
  HANDLE input;
  HANDLE cancel;
  uint16_t *buf;
  int32_t len;
  int32_t resized;
};

static
void free_read_console_input_job(struct read_console_input_job *job) {
  if (job->cancel)
    CloseHandle(job->cancel);
  moonbit_decref(job->buf);
}

static
int32_t encode_input_records(
  uint16_t *buf,
  DWORD count,
  int32_t *resized
) {
  int32_t pos = 0;
  for (DWORD i = 0; i < count; ++i) {
    const INPUT_RECORD *record = (const INPUT_RECORD *)buf + i;
    switch (record->EventType) {
      case KEY_EVENT: {
        const KEY_EVENT_RECORD *key = &record->Event.KeyEvent;
        WCHAR unit = key->uChar.UnicodeChar;
        // conhost synthesizes the records of VT input with scan code 0,
        // including NUL from Ctrl+Space, Ctrl+2 and Ctrl+@
        int nul = key->wVirtualScanCode == 0;
        // Alt+Numpad and non-BMP characters arrive on the key-up of `VK_MENU`
        if ((unit || nul) && (key->bKeyDown || key->wVirtualKeyCode == VK_MENU))
          buf[pos++] = unit;
        break;
      }
      case WINDOW_BUFFER_SIZE_EVENT:
        *resized = 1;
        break;
      default:
        break;
    }
  }
  return pos;
}

static
int32_t read_console_input_job_worker(
  struct read_console_input_job *job,
  int32_t *err_out
) {
  struct worker *worker = moonbit_rt_get_current_worker();
  uint16_t *buf = job->buf;

  DWORD max_records = (DWORD)job->len * sizeof(*buf) / sizeof(INPUT_RECORD);
  if (max_records == 0) {
    *err_out = ERROR_INSUFFICIENT_BUFFER;
    return -1;
  }

  while (1) {
    if (moonbit_rt_enter_cancellable_region(worker)) {
      *err_out = ERROR_OPERATION_ABORTED;
      return -1;
    }

    HANDLE handles[2] = { job->input, job->cancel };
    DWORD ret = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
    moonbit_rt_leave_cancellable_region(worker);

    if (ret == WAIT_OBJECT_0 + 1) {
      *err_out = ERROR_OPERATION_ABORTED;
      return -1;
    }
    if (ret != WAIT_OBJECT_0) {
      *err_out = GetLastError();
      return -1;
    }

    DWORD n_records = 0;
    if (!ReadConsoleInputW(
      job->input,
      (INPUT_RECORD *)buf,
      max_records,
      &n_records
    )) {
      *err_out = GetLastError();
      return -1;
    }

    int32_t resized = 0;
    int32_t n = encode_input_records(buf, n_records, &resized);
    if (n > 0) {
      job->resized = resized;
      return n;
    }
    if (resized)
      return TTY_READ_RESIZED;
  }
}

static
int32_t cancel_read_console_input_job(struct read_console_input_job *job) {
  if (!SetEvent(job->cancel))
    return -1;
  return 1; // `CANCELLATION_STATUS_NEED_WAIT`
}

MOONBIT_EXPORT
struct read_console_input_job *moonbit_rt_make_read_console_input_job(
  HANDLE input,
  uint16_t *buf,
  int32_t len,
  int32_t *error
) {
  struct read_console_input_job *job = MAKE_JOB(
    read_console_input,
    cancel_read_console_input_job
  );
  job->input = input;
  job->cancel = CreateEventW(NULL, FALSE, FALSE, NULL);
  *error = job->cancel ? 0 : GetLastError();
  job->buf = buf;
  job->len = len;
  job->resized = 0;
  return job;
}

MOONBIT_EXPORT
int32_t moonbit_rt_read_console_input_job_get_resized(
  struct read_console_input_job *job
) {
  return job->resized;
}

#endif
