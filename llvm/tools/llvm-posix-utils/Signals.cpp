//===- Signals.cpp - Interruptions and the processes of the shell ---------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "llvm/Support/Signals.h"
#include "Shell.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/Process.h"
#include <condition_variable>
#include <csignal>
#include <mutex>
#include <set>

#ifdef _WIN32
#include "llvm/Support/Windows/WindowsSupport.h"
#include "llvm/Support/WindowsError.h"
#else
#include <fcntl.h>
#include <unistd.h>
#endif

using namespace llvm;

namespace gmake {

namespace {
struct SignalName {
  const char *Name;
  int Number;
};
} // namespace

// The numbers that POSIX fixes, and those of this system for the others.
static const SignalName Names[] = {
    {"HUP", 1},   {"INT", 2},   {"QUIT", 3},  {"ABRT", 6},
    {"KILL", 9},  {"ALRM", 14}, {"TERM", 15}, {"PIPE", 13},
#ifdef _WIN32
    {"USR1", 10}, {"USR2", 12}, {"CHLD", 17},
#else
    {"USR1", SIGUSR1}, {"USR2", SIGUSR2}, {"CHLD", SIGCHLD}, {"CONT", SIGCONT},
    {"STOP", SIGSTOP}, {"TSTP", SIGTSTP},
#endif
};

int signalNumber(StringRef Name) {
  int N;
  if (!Name.getAsInteger(10, N))
    return N >= 0 && N < 32 ? N : -1;
  if (Name == "EXIT")
    return 0;
  Name.consume_front("SIG");
  for (const SignalName &X : Names)
    if (Name.equals_insensitive(X.Name))
      return X.Number;
  return -1;
}

StringRef signalName(int N) {
  if (N == 0)
    return "EXIT";
  for (const SignalName &X : Names)
    if (X.Number == N)
      return X.Name;
  return "";
}

namespace {
/// Never destroyed: threads that wait for a job in the background may outlive
/// main().
struct Shared {
  std::mutex M;
  std::condition_variable CV;
  std::map<long long, std::weak_ptr<ShellProcess>> Shells;
  std::set<long long> Children;
  std::vector<std::shared_ptr<ShellProcess>> Background;
  long long Next = 0;
  std::function<void()> Wake;
};
} // namespace

static Shared &shared() {
  static Shared *S = new Shared;
  return *S;
}

static std::atomic<int> Came{0};

static bool OnlyShell = false;

void ShellState::needSignals() {
  if (shared().Wake)
    return;
  OnlyShell = true;
  watchInterruptions(nullptr);
}

bool takeInterruption() {
  if (OnlyShell)
    Came = 0;
  return OnlyShell;
}

int interruption() { return Came.load(std::memory_order_relaxed); }

void wakeWaiters() {
  // The lock keeps the change from getting lost between a look and a wait.
  { std::lock_guard<std::mutex> G(shared().M); }
  shared().CV.notify_all();
}

bool waitUntil(std::chrono::steady_clock::time_point T,
               function_ref<bool()> Stop) {
  Shared &S = shared();
  std::unique_lock<std::mutex> L(S.M);
  return !S.CV.wait_until(L, T, [&] { return Stop(); });
}

void noteBackground(const std::shared_ptr<ShellProcess> &P) {
  std::lock_guard<std::mutex> G(shared().M);
  llvm::erase_if(shared().Background,
                 [](const auto &B) { return B->Done.load(); });
  shared().Background.push_back(P);
}

void finishBackground() {
  Shared &S = shared();
  // Someone who interrupts has had enough, but most need a moment.
  auto Over = [&] {
    return llvm::all_of(S.Background,
                        [](const auto &B) { return B->Done || B->Native; });
  };
  std::unique_lock<std::mutex> L(S.M);
  S.CV.wait(L, [&] { return interruption() || Over(); });
  if (interruption())
    S.CV.wait_for(L, std::chrono::seconds(2), Over);
}

void reserveProcessNumber() { shared().Next = 1; }

void ShellProcess::identify(const std::shared_ptr<ShellProcess> &P,
                            long long Native) {
  if (P->Pid.load(std::memory_order_relaxed))
    return;
  Shared &S = shared();
  {
    std::lock_guard<std::mutex> G(S.M);
    if (P->Pid)
      return;
    long long N = Native;
    if (!N)
      N = (S.Next++ << 22) +
          static_cast<long long>(sys::Process::getProcessId());
    P->Native = Native != 0;
    P->Pid = N;
    if (S.Shells.size() > 256)
      for (auto It = S.Shells.begin(); It != S.Shells.end();)
        It = It->second.expired() ? S.Shells.erase(It) : std::next(It);
    S.Shells[N] = P;
  }
  S.CV.notify_all();
}

size_t childCount() {
  std::lock_guard<std::mutex> G(shared().M);
  return shared().Children.size();
}

void noteChild(long long Pid, bool Running) {
  Shared &S = shared();
  {
    std::lock_guard<std::mutex> G(S.M);
    if (Running)
      S.Children.insert(Pid);
    else
      S.Children.erase(Pid);
  }
  if (!Running)
    S.CV.notify_all();
}

static void woken();

static std::error_code signalNative(long long Pid, int Signal) {
#ifdef _WIN32
  if (Signal && Pid == static_cast<long long>(::GetCurrentProcessId())) {
    // As if it had come from the console.
    int None = 0;
    Came.compare_exchange_strong(None, Signal);
    woken();
    return std::error_code();
  }
  HANDLE H = ::OpenProcess(Signal ? PROCESS_TERMINATE
                                  : PROCESS_QUERY_LIMITED_INFORMATION,
                           FALSE, static_cast<DWORD>(Pid));
  if (!H)
    return ::GetLastError() == ERROR_INVALID_PARAMETER
               ? std::make_error_code(std::errc::no_such_process)
               : mapWindowsError(::GetLastError());
  std::error_code EC;
  if (Signal && !::TerminateProcess(H, 128 + Signal))
    EC = mapWindowsError(::GetLastError());
  ::CloseHandle(H);
  return EC;
#else
  if (::kill(static_cast<pid_t>(Pid), Signal))
    return std::error_code(errno, std::generic_category());
  return std::error_code();
#endif
}

void signalChildren(int Signal) {
  std::set<long long> L;
  {
    std::lock_guard<std::mutex> G(shared().M);
    L = shared().Children;
  }
  for (long long P : L)
    signalNative(P, Signal);
}

std::error_code sendSignal(long long Pid, int Signal) {
  std::shared_ptr<ShellProcess> P;
  {
    std::lock_guard<std::mutex> G(shared().M);
    auto It = shared().Shells.find(Pid);
    if (It != shared().Shells.end())
      P = It->second.lock();
  }
  if (!P) {
    // No number of ours that is over may hit another process.
    if (Pid >= (1LL << 22) + 1 && Pid > 0xffffffffLL)
      return std::make_error_code(std::errc::no_such_process);
    return signalNative(Pid, Signal);
  }
  if (P->Done)
    return std::make_error_code(std::errc::no_such_process);
  if (!Signal)
    return std::error_code();
  if (P->Native)
    return signalNative(Pid, Signal);
  bool Trapped = Signal < 32 && Signal != 9 && (P->Trapped >> Signal & 1);
  P->Signal = Signal;
  if (!Trapped)
    if (long long C = P->Child)
      signalNative(C, Signal);
  wakeWaiters();
  return std::error_code();
}

//===----------------------------------------------------------------------===//
// Interruptions
//===----------------------------------------------------------------------===//

static void woken() {
  wakeWaiters();
  if (shared().Wake)
    shared().Wake();
}

#ifdef _WIN32

static BOOL WINAPI onControl(DWORD Type) {
  int None = 0;
  Came.compare_exchange_strong(None, Type == CTRL_C_EVENT       ? 2
                                     : Type == CTRL_BREAK_EVENT ? 15
                                                                : 1);
  // This runs on a thread of its own.
  woken();
  // When the console closes, the process ends as soon as this returns.
  if (Type != CTRL_C_EVENT && Type != CTRL_BREAK_EVENT)
    ::Sleep(INFINITE);
  return TRUE;
}

void watchInterruptions(std::function<void()> Wake) {
  shared().Wake = std::move(Wake);
  ::SetConsoleCtrlHandler(onControl, TRUE);
}

void dieOf(int Signal) {
  sys::RunInterruptHandlers(); // removes temporary files
  // What an interrupted program returns to cmd.exe.
  ::TerminateProcess(::GetCurrentProcess(),
                     Signal == 2 ? STATUS_CONTROL_C_EXIT : 128 + Signal);
  std::abort();
}

#else

static int Pipe[2] = {-1, -1};
static std::atomic<int> Harder{0};      // what the programs still have to get
static std::atomic<int> Stage{0};       // of those who press Ctrl-C again
static std::atomic<long long> Since{0}; // when that stage began

/// Someone who presses Ctrl-C again does not want to wait for programs that
/// take their time.  The targets are removed even so: this process ends at once
/// only where that does not help either.  A key that is held down comes many
/// times in a second.
static void pressedAgain(int Signal) {
  timespec T;
  ::clock_gettime(CLOCK_MONOTONIC, &T);
  long long Now = T.tv_sec * 1000LL + T.tv_nsec / 1000000;
  if (Stage && Now - Since < 1000)
    return;
  Since = Now;
  switch (++Stage) {
  case 1:
    Harder = SIGTERM; // other makes among them can still put things in order
    break;
  case 2:
    Harder = SIGKILL;
    break;
  default:
    sys::RunInterruptHandlers();
    ::signal(Signal, SIG_DFL);
    ::raise(Signal);
  }
}

static void onSignal(int Signal) {
  int Saved = errno;
  int None = 0;
  if (!Came.compare_exchange_strong(None, Signal) && Signal == SIGINT &&
      !OnlyShell)
    pressedAgain(Signal);
  char C = 0;
  ssize_t Ignored = ::write(Pipe[1], &C, 1);
  (void)Ignored;
  errno = Saved;
}

void watchInterruptions(std::function<void()> Wake) {
  shared().Wake = std::move(Wake);
  if (Pipe[0] >= 0)
    return;
  if (::pipe(Pipe))
    return;
  for (int FD : Pipe)
    ::fcntl(FD, F_SETFD, FD_CLOEXEC);
  llvm::thread([] {
    char C;
    while (true) {
      ssize_t N = ::read(Pipe[0], &C, 1);
      if (N == 1) {
        if (int Signal = Harder.exchange(0))
          signalChildren(Signal);
        woken();
      } else if (N == 0 || errno != EINTR)
        return;
    }
  }).detach();
  for (int Signal : {SIGINT, SIGTERM, SIGHUP, SIGQUIT}) {
    struct sigaction Old, New = {};
    // What nohup ignores stays ignored.
    if (::sigaction(Signal, nullptr, &Old) || Old.sa_handler == SIG_IGN)
      continue;
    New.sa_handler = onSignal;
    New.sa_flags = SA_RESTART;
    ::sigaction(Signal, &New, nullptr);
  }
}

void dieOf(int Signal) {
  sys::RunInterruptHandlers(); // removes temporary files
  ::signal(Signal, SIG_DFL);
  sigset_t Set;
  ::sigemptyset(&Set);
  ::sigaddset(&Set, Signal);
  ::pthread_sigmask(SIG_UNBLOCK, &Set, nullptr);
  ::kill(::getpid(), Signal);
  ::usleep(100000);
  ::_exit(128 + Signal);
}

#endif

} // namespace gmake
