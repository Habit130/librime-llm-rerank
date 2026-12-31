//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include "selective_choice_scorer.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>

namespace rime {

using namespace std::chrono_literals;

namespace {

constexpr char kReady[] = "READY 2\n";
constexpr size_t kMaxFrame = 3500;
constexpr char kPython[] = "/opt/homebrew/opt/python@3.11/bin/python3.11";
// The scorer gets no network, writes no file and starts no process.
constexpr char kSandbox[] =
    "(version 1)(allow default)(deny network*)(deny file-write*)"
    "(deny process-fork)";

bool IsPrivateFile(const string& path) {
  struct stat info {};
  return lstat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode) &&
         info.st_uid == getuid() && !(info.st_mode & 0077);
}

bool IsOwnDirectory(const string& path) {
  struct stat info {};
  return stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode) &&
         info.st_uid == getuid() && !(info.st_mode & 0022);
}

vector<char*> Pointers(const vector<string>& values) {
  vector<char*> result;
  for (const auto& value : values)
    result.push_back(const_cast<char*>(value.c_str()));
  result.push_back(nullptr);
  return result;
}

}  // namespace

ProcessChoiceScorer::ProcessChoiceScorer(vector<string> command, string home)
    : command_(std::move(command)), home_(std::move(home)) {}

ProcessChoiceScorer::~ProcessChoiceScorer() {
  CloseSocket();
}

std::shared_ptr<SelectiveChoiceScorer> ProcessChoiceScorer::ForRuntime(
    const string& directory) {
  static std::mutex mutex;
  static map<string, std::shared_ptr<SelectiveChoiceScorer>> scorers;
  const string service = directory + "/service.py";
  if (directory.empty() || directory[0] != '/' ||
      !IsOwnDirectory(directory) || !IsPrivateFile(service) ||
      !IsPrivateFile(directory + "/manifest.json"))
    return nullptr;
  std::lock_guard<std::mutex> lock(mutex);
  auto& scorer = scorers[directory];
  if (!scorer) {
    scorer = std::make_shared<ProcessChoiceScorer>(
        vector<string>{"/usr/bin/sandbox-exec", "-p", kSandbox, kPython, "-IBS",
                       service},
        directory);
  }
  return scorer;
}

void ProcessChoiceScorer::CloseSocket() {
  if (fd_ >= 0)
    close(fd_);
  fd_ = -1;
  pending_ = 0;
  ready_ = false;
}

void ProcessChoiceScorer::Retire() {
  CloseSocket();
  if (pid_ > 0) {
    const pid_t status = waitpid(pid_, nullptr, WNOHANG);
    if (status == 0)
      kill(pid_, SIGTERM);  // Reaped by a later query.
    else if (status == pid_ || errno == ECHILD)
      pid_ = -1;
  }
  retry_after_ = Clock::now() + 15s;
}

void ProcessChoiceScorer::Reap() {
  if (pid_ <= 0)
    return;
  const pid_t status = waitpid(pid_, nullptr, WNOHANG);
  if (status == pid_ || (status < 0 && errno == ECHILD)) {
    pid_ = -1;
    CloseSocket();
    // An idle exit after a healthy run may restart at once.
    if (Clock::now() - launched_ > 20s)
      retry_after_ = Clock::time_point{};
  }
}

void ProcessChoiceScorer::Start() {
  if (Clock::now() < retry_after_ || pid_ > 0)
    return;
  retry_after_ = Clock::now() + 20s;
  int ends[2];
  int one = 1;
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, ends))
    return;
  posix_spawnattr_t attributes;
  posix_spawn_file_actions_t actions;
  if (ends[0] < 3 || ends[1] < 3 ||
      setsockopt(ends[0], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) ||
      fcntl(ends[0], F_SETFL, O_NONBLOCK) < 0 ||
      posix_spawnattr_init(&attributes)) {
    close(ends[0]);
    close(ends[1]);
    return;
  }
  if (posix_spawn_file_actions_init(&actions)) {
    posix_spawnattr_destroy(&attributes);
    close(ends[0]);
    close(ends[1]);
    return;
  }
  const vector<string> environment{
      "HOME=" + home_,          "TMPDIR=" + home_,
      "PATH=/usr/bin:/bin",     "LC_CTYPE=UTF-8",
      "OMP_NUM_THREADS=1",      "VECLIB_MAXIMUM_THREADS=4",
      "HF_HUB_OFFLINE=1",       "HF_HUB_DISABLE_TELEMETRY=1",
      "TOKENIZERS_PARALLELISM=false"};
  auto argv = Pointers(command_);
  auto envp = Pointers(environment);
  pid_t child = -1;
  const bool failed =
      posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT) ||
      posix_spawn_file_actions_adddup2(&actions, ends[1], STDIN_FILENO) ||
      posix_spawn_file_actions_adddup2(&actions, ends[1], STDOUT_FILENO) ||
      posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null",
                                       O_WRONLY, 0) ||
      posix_spawn(&child, argv[0], &actions, &attributes, argv.data(),
                  envp.data());
  posix_spawn_file_actions_destroy(&actions);
  posix_spawnattr_destroy(&attributes);
  close(ends[1]);
  if (failed) {
    close(ends[0]);
    return;
  }
  pid_ = child;
  fd_ = ends[0];
  launched_ = Clock::now();
  pending_ = 0;
  ready_ = false;
}

int ProcessChoiceScorer::ReadReply(int timeout_ms) {
  struct pollfd event {
    fd_, POLLIN, 0
  };
  const int count = poll(&event, 1, timeout_ms);
  if (count == 0 || (count < 0 && errno == EINTR))
    return -1;
  char buffer[64];
  const ssize_t size = count > 0 && (event.revents & POLLIN)
                           ? read(fd_, buffer, sizeof(buffer))
                           : -1;
  if (size > 0 && size < static_cast<ssize_t>(sizeof(buffer))) {
    const string reply(buffer, size);
    if (!ready_ && reply == kReady) {
      ready_ = true;
      return 0;
    }
    if (ready_ && pending_ && size > 2) {
      const int choice = reply[size - 2] - '0';
      if (choice >= 0 && (choice == 0 || choice < pending_words_) &&
          reply == std::to_string(pending_) + " " + std::to_string(choice) +
                       "\n") {
        pending_ = 0;
        return choice;
      }
    }
  }
  Retire();
  return -1;
}

int ProcessChoiceScorer::Query(const string& frame,
                               int word_count,
                               Clock::time_point deadline,
                               uint64_t* serial) {
  std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
  if (!lock)
    return 0;
  Reap();
  if (fd_ < 0) {
    Start();
    return 0;
  }
  if (!ready_ && ReadReply(0) < 0) {
    if (Clock::now() - launched_ > 30s)
      Retire();
    return 0;
  }
  // Discard the late answer to an earlier frame before asking again.
  if (pending_ && ReadReply(0) < 0) {
    if (Clock::now() - sent_ > 1s)
      Retire();
    return 0;
  }
  if (Clock::now() >= deadline || frame.size() > kMaxFrame)
    return 0;
  const string message = std::to_string(++serial_) + " " + frame + "\n";
  if (write(fd_, message.data(), message.size()) !=
      static_cast<ssize_t>(message.size())) {
    Retire();
    return 0;
  }
  pending_ = serial_;
  pending_words_ = word_count;
  sent_ = Clock::now();
  const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                        deadline - Clock::now())
                        .count();
  const int choice = ReadReply(static_cast<int>(std::max<int64_t>(0, left)));
  if (choice < 0 || Clock::now() >= deadline)
    return 0;
  *serial = serial_;
  return choice;
}

}  // namespace rime
