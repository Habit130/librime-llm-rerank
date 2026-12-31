//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include "selective_choice_scorer.h"

#include <dispatch/dispatch.h>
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

constexpr char kQueriesOnly[] = "READY 3\n";
constexpr char kWithPrepare[] = "READY 4\n";
constexpr size_t kMaxFrame = 3500;
constexpr uint64_t kRefined = uint64_t{1} << 63;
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

// A private one-way pipe per child. Keep completions entirely out of the
// request/reply stream. Only the latest frame can own a callback, and a
// retired child's queued event cannot reach its replacement.
struct ProcessChoiceScorer::CompletionChannel {
  struct Reader {
    int fd;
    std::weak_ptr<CompletionChannel> owner;
  };

  static std::shared_ptr<CompletionChannel> Open(int fd) {
    auto channel = std::make_shared<CompletionChannel>();
    channel->source = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, fd, 0,
                                              dispatch_get_main_queue());
    if (!channel->source) {
      close(fd);
      return nullptr;
    }
    dispatch_set_context(channel->source, new Reader{fd, channel});
    dispatch_source_set_event_handler_f(channel->source, [](void* context) {
      auto* reader = static_cast<Reader*>(context);
      if (auto owner = reader->owner.lock())
        owner->Read(reader->fd);
    });
    dispatch_source_set_cancel_handler_f(channel->source, [](void* context) {
      auto* reader = static_cast<Reader*>(context);
      close(reader->fd);
      delete reader;
    });
    dispatch_resume(channel->source);
    return channel;
  }

  ~CompletionChannel() {
    if (source) {
      dispatch_source_cancel(source);
      dispatch_release(source);
    }
  }

  void Read(int fd) {
    // The only writer sends one native uint64_t per atomic pipe write.
    uint64_t serial = 0;
    const auto count = read(fd, &serial, sizeof(serial));
    if (count < 0 && (errno == EAGAIN || errno == EINTR))
      return;
    if (count != sizeof(serial)) {
      dispatch_source_cancel(source);
      return;
    }
    function<void()> notify;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!serial)
        notify = wake;
      else if (serial == expected)
        notify.swap(callback);
    }
    if (notify)
      notify();
  }

  dispatch_source_t source = nullptr;
  std::mutex mutex;
  uint64_t expected = 0;
  function<void()> wake;
  function<void()> callback;
};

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
  deferred_.reset();
  channel_.reset();
  if (fd_ >= 0)
    close(fd_);
  fd_ = -1;
  partial_reply_.clear();
  pending_ = 0;
  ready_ = false;
  can_prepare_ = false;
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
  bool failed =
      posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT) ||
      posix_spawn_file_actions_adddup2(&actions, ends[1], STDIN_FILENO) ||
      posix_spawn_file_actions_adddup2(&actions, ends[1], STDOUT_FILENO) ||
      posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null",
                                       O_WRONLY, 0);
  // Install the completion descriptor last. Descriptor 3 in the parent may
  // already be one of the socket ends. Old services simply ignore it.
  int completion[2];
  if (pipe(completion) != 0) {
    completion[0] = completion[1] = -1;
  } else if (fcntl(completion[0], F_SETFL, O_NONBLOCK) < 0 ||
             fcntl(completion[1], F_SETFL, O_NONBLOCK) < 0 ||
             posix_spawn_file_actions_adddup2(&actions, completion[1], 3)) {
    close(completion[0]);
    close(completion[1]);
    completion[0] = completion[1] = -1;
  }
  pid_t child = -1;
  if (!failed)
    failed = posix_spawn(&child, argv[0], &actions, &attributes, argv.data(),
                         envp.data()) != 0;
  posix_spawn_file_actions_destroy(&actions);
  posix_spawnattr_destroy(&attributes);
  close(ends[1]);
  if (completion[1] >= 0)
    close(completion[1]);
  if (failed) {
    if (completion[0] >= 0)
      close(completion[0]);
    close(ends[0]);
    return;
  }
  if (completion[0] >= 0)
    channel_ = CompletionChannel::Open(completion[0]);
  pid_ = child;
  fd_ = ends[0];
  launched_ = Clock::now();
  pending_ = 0;
  ready_ = false;
  can_prepare_ = false;
}

int ProcessChoiceScorer::ReadReply(Clock::time_point deadline) {
  // SOCK_STREAM may split a greeting or reply, even across queries. Keep
  // only one bounded line and never renew the foreground time budget.
  for (;;) {
    struct pollfd event {
      fd_, POLLIN, 0
    };
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                          deadline - Clock::now())
                          .count();
    const int count = poll(&event, 1, static_cast<int>(std::max<int64_t>(0, left)));
    if (count == 0 || (count < 0 && errno == EINTR))
      return -1;
    if (count < 0 || !(event.revents & POLLIN))
      break;
    char buffer[64];
    const auto bytes = read(fd_, buffer, sizeof(buffer));
    if (bytes < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
      return -1;
    if (bytes <= 0 || partial_reply_.size() + bytes >= sizeof(buffer))
      break;
    partial_reply_.append(buffer, bytes);
    if (partial_reply_.find('\n') == string::npos)
      continue;
    string reply;
    reply.swap(partial_reply_);
    const auto size = reply.size();
    if (!ready_ && (reply == kQueriesOnly || reply == kWithPrepare)) {
      can_prepare_ = reply == kWithPrepare;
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
    break;
  }
  Retire();
  return -1;
}

void ProcessChoiceScorer::WriteHint(const string& message) {
  // O_NONBLOCK. Drop a busy hint. A partial line would corrupt the next frame.
  if (message.size() > kMaxFrame)
    return;
  const auto size = write(fd_, message.data(), message.size());
  if (size < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
    return;
  if (size != static_cast<ssize_t>(message.size()))
    Retire();
}

void ProcessChoiceScorer::Prepare(uint64_t session, const string& hex_context) {
  std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
  if (lock && can_prepare_ && !pending_ && session && !hex_context.empty())
    WriteHint("W " + std::to_string(session) + " " + hex_context + "\n");
}

void ProcessChoiceScorer::Prefix(uint64_t serial, const string& hex_word) {
  std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
  if (lock && can_prepare_ && !pending_ && serial && serial == serial_ &&
      !hex_word.empty())
    WriteHint("P " + std::to_string(serial) + " " + hex_word + "\n");
}

void ProcessChoiceScorer::Preview(uint64_t serial,
                                  const string& hex_word,
                                  function<void()> ready) {
  std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
  if (!lock || !serial || serial != serial_ || (ready_ && !can_prepare_) ||
      !channel_ || !ready || hex_word.empty() || hex_word.size() > kMaxFrame)
    return;
  const bool queued = !ready_ || (pending_ && pending_ != serial);
  {
    std::lock_guard<std::mutex> guard(channel_->mutex);
    if ((channel_->expected & ~kRefined) == serial)
      return;
    if (queued) {
      auto live = deferred_.lock();
      if (!live || live->serial != serial || live->frame.empty())
        return;
      live->hex_word = hex_word;
    }
    auto weak = weak_from_this();
    channel_->expected = serial;
    channel_->callback = [weak, serial, ready = std::move(ready)] {
      if (auto scorer = weak.lock(); scorer && scorer->AcceptPreview(serial))
        ready();
    };
    if (queued) {
      channel_->wake = [weak, serial] {
        if (auto scorer = weak.lock())
          scorer->ResumePreview(serial);
      };
    }
  }
  if (queued) {
    // If the previous query still owns the socket, ask the reader to wake
    // us after it has written that reply. A wake cannot complete a word.
    if (ready_)
      WriteHint("B\n");
    // A handshake or reply can also be waiting before we arm the callback.
    lock.unlock();
    ResumePreview(serial);
    return;
  }
  WriteHint("F " + std::to_string(serial) + " " + hex_word + "\n");
}

void ProcessChoiceScorer::Refine(uint64_t serial, function<void()> ready) {
  std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
  if (!lock || !serial || serial != serial_ || !can_prepare_ || pending_ ||
      !channel_ || !ready)
    return;
  {
    std::lock_guard<std::mutex> guard(channel_->mutex);
    if (channel_->expected != serial || channel_->callback)
      return;
    channel_->expected = kRefined | serial;
    auto weak = weak_from_this();
    channel_->callback = [weak, serial, ready = std::move(ready)] {
      if (auto scorer = weak.lock(); scorer && scorer->AcceptPreview(serial))
        ready();
    };
  }
  WriteHint("R " + std::to_string(serial) + "\n");
}

void ProcessChoiceScorer::ResumePreview(uint64_t serial) {
  std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
  if (!lock || serial != serial_ ||
      (ready_ ? (!pending_ || pending_ == serial || Clock::now() - sent_ > 1s)
              : Clock::now() - launched_ > 30s))
    return;
  auto live = deferred_.lock();
  if (!live || live->serial != serial || live->frame.empty() ||
      ReadReply() < 0 || !can_prepare_)
    return;
  // ReadReply consumed a verified handshake or discarded the previous
  // answer. Only now can we send the latest frame, followed by its F.
  if (SendFrame(live->frame, live->word_count))
    WriteHint("F " + std::to_string(serial) + " " + live->hex_word + "\n");
  live->frame.clear();
  live->hex_word.clear();
}

bool ProcessChoiceScorer::AcceptPreview(uint64_t serial) {
  std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
  if (!lock || !can_prepare_ || serial != serial_)
    return false;
  // A deferred response cannot reorder a page that was already displayed.
  // If it would have changed the winner, leave the choice to the user.
  return !pending_ || (pending_ == serial && Clock::now() - sent_ <= 1s &&
                       ReadReply() == 0);
}

bool ProcessChoiceScorer::SendFrame(const string& frame, int word_count) {
  const string message = std::to_string(serial_) + " " + frame + "\n";
  if (write(fd_, message.data(), message.size()) !=
      static_cast<ssize_t>(message.size())) {
    Retire();
    return false;
  }
  pending_ = serial_;
  pending_words_ = word_count;
  sent_ = Clock::now();
  return true;
}

int ProcessChoiceScorer::Query(const string& frame,
                               int word_count,
                               Clock::time_point deadline,
                               uint64_t* serial,
                               std::shared_ptr<DeferredChoice>* deferred) {
  std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
  if (!lock)
    return 0;
  Reap();
  if (fd_ < 0)
    Start();
  deferred_.reset();
  if (channel_) {
    std::lock_guard<std::mutex> guard(channel_->mutex);
    channel_->wake = {};
    channel_->callback = {};
  }
  if (fd_ < 0 || Clock::now() >= deadline || frame.size() > kMaxFrame)
    return 0;
  if (serial_ >= kRefined - 1)
    return 0;
  ++serial_;
  const auto defer = [&] {
    if (channel_ && deferred) {
      *deferred = std::make_shared<DeferredChoice>(
          DeferredChoice{serial_, frame, word_count, {}});
      deferred_ = *deferred;
    }
  };
  if (!ready_ && ReadReply() < 0) {
    if (Clock::now() - launched_ > 30s)
      Retire();
    else
      defer();
    return 0;
  }
  // Discard the late answer to an earlier frame before asking again.
  if (pending_ && ReadReply() < 0) {
    if (Clock::now() - sent_ > 1s)
      Retire();
    else if (can_prepare_)
      defer();
    return 0;
  }
  if (Clock::now() >= deadline || !SendFrame(frame, word_count))
    return 0;
  const int choice = ReadReply(deadline);
  if (choice < 0 || Clock::now() >= deadline) {
    if ((pending_ == serial_ || choice == 0) && can_prepare_ && channel_ && deferred)
      *deferred = std::make_shared<DeferredChoice>(DeferredChoice{serial_, {}, 0, {}});
    return 0;
  }
  *serial = serial_;
  return choice;
}

}  // namespace rime
