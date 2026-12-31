//
// Copyright RIME Developers
// Distributed under the BSD License
//
#ifndef RIME_SELECTIVE_CHOICE_SCORER_H_
#define RIME_SELECTIVE_CHOICE_SCORER_H_

#include <sys/types.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>

#include <rime/common.h>

namespace rime {

// Answers one frame with the index of the word to put first. 0 keeps the order.
class SelectiveChoiceScorer {
 public:
  using Clock = std::chrono::steady_clock;

  virtual ~SelectiveChoiceScorer() = default;
  // Never blocks past the deadline. Returns 0 unless a complete answer for this
  // frame arrived in time, and only then sets *serial to the frame's number.
  virtual int Query(const string& frame,
                    int word_count,
                    Clock::time_point deadline,
                    uint64_t* serial) = 0;
};

// One private child process, spoken to over an inherited socket pair. It is
// started on demand and never waited for: while the process loads, answers late
// or fails, every query returns 0.
//
// A request is "<serial> <frame>\n" and a reply is "<serial> <digit>\n". The
// child first announces the protocol version with "READY 3\n". It exits when
// the socket closes.
class ProcessChoiceScorer : public SelectiveChoiceScorer {
 public:
  explicit ProcessChoiceScorer(vector<string> command, string home = "/");
  ~ProcessChoiceScorer() override;
  ProcessChoiceScorer(const ProcessChoiceScorer&) = delete;
  ProcessChoiceScorer& operator=(const ProcessChoiceScorer&) = delete;

  int Query(const string& frame,
            int word_count,
            Clock::time_point deadline,
            uint64_t* serial) override;

  // The process-wide scorer for an installed runtime directory, shared by all
  // sessions so the model loads once. Null unless only this user can change the
  // directory, and service.py and manifest.json are files only they can access.
  static std::shared_ptr<SelectiveChoiceScorer> ForRuntime(
      const string& directory);

 private:
  void Start();
  void Reap();
  void CloseSocket();
  // Drops the child and postpones the next start.
  void Retire();
  // The answer, or -1 when none is available within the time.
  int ReadReply(int timeout_ms);

  const vector<string> command_;
  const string home_;
  std::mutex mutex_;
  int fd_ = -1;
  pid_t pid_ = -1;
  bool ready_ = false;
  uint64_t serial_ = 0;
  uint64_t pending_ = 0;
  int pending_words_ = 0;
  Clock::time_point launched_{};
  Clock::time_point sent_{};
  Clock::time_point retry_after_{};
};

}  // namespace rime

#endif  // RIME_SELECTIVE_CHOICE_SCORER_H_
