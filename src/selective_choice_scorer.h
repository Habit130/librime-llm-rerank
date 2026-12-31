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

// Only the live composition owns a deferred frame. It cannot influence the
// displayed order or provide feedback. After a successful write, the scorer
// needs only the frame number, never a second copy of the query.
struct DeferredChoice {
  uint64_t serial;
  string frame;
  int word_count;
  string hex_word;
};

// Answers one frame with the index of the word to put first. 0 keeps the order.
class SelectiveChoiceScorer {
 public:
  using Clock = std::chrono::steady_clock;

  virtual ~SelectiveChoiceScorer() = default;
  // A one-way hint after a commit. Never starts or waits for a scorer.
  virtual void Prepare(uint64_t session, const string& hex_context) {}
  // Read ahead for a possible leading cut, without committing or notifying.
  virtual void Prefix(uint64_t serial, const string& hex_word) {}
  // Ask the reader to evaluate the displayed word for this exact frame.
  // A successful completion is delivered on the main queue, at most once.
  virtual void Preview(uint64_t serial,
                       const string& hex_word,
                       function<void()> ready) {}
  // One optional read of likely clause boundaries after a fast completion.
  virtual void Refine(uint64_t serial, function<void()> ready) {}
  // Never blocks past the deadline. Returns 0 unless a complete answer for this
  // frame arrived in time, and only then sets *serial to the frame's number.
  // A deferred frame is only for the optional read of the displayed word.
  virtual int Query(const string& frame,
                    int word_count,
                    Clock::time_point deadline,
                    uint64_t* serial,
                    std::shared_ptr<DeferredChoice>* deferred) = 0;
};

// One private child process, spoken to over an inherited socket pair. It is
// started on demand and never waited for: while the process loads, answers late
// or fails, every query returns 0.
//
// A request is "<serial> <frame>\n" and a reply is "<serial> <digit>\n". The
// child announces "READY 3\n" (queries only) or "READY 4\n" (also accepts
// "W <session> <hex_context>\n", "P <serial> <hex_prefix>\n",
// "F <serial> <hex_word>\n", "R <serial>\n" and "B\n"). Hints get no reply
// on this socket. On fd 3, F returns its positive serial and R sets the
// high bit as well. Zero wakes the latest unsent request after startup
// or after B signals that the preceding reply is available.
class ProcessChoiceScorer : public SelectiveChoiceScorer,
                            public std::enable_shared_from_this<ProcessChoiceScorer> {
 public:
  explicit ProcessChoiceScorer(vector<string> command, string home = "/");
  ~ProcessChoiceScorer() override;
  ProcessChoiceScorer(const ProcessChoiceScorer&) = delete;
  ProcessChoiceScorer& operator=(const ProcessChoiceScorer&) = delete;

  void Prepare(uint64_t session, const string& hex_context) override;
  void Prefix(uint64_t serial, const string& hex_word) override;
  void Preview(uint64_t serial,
               const string& hex_word,
               function<void()> ready) override;
  void Refine(uint64_t serial, function<void()> ready) override;
  int Query(const string& frame,
            int word_count,
            Clock::time_point deadline,
            uint64_t* serial,
            std::shared_ptr<DeferredChoice>* deferred = nullptr) override;

  // The process-wide scorer for an installed runtime directory, shared by all
  // sessions so the model loads once. Null unless only this user can change the
  // directory, and service.py and manifest.json are files only they can access.
  static std::shared_ptr<SelectiveChoiceScorer> ForRuntime(
      const string& directory);

 private:
  bool SendFrame(const string& frame, int word_count);
  void ResumePreview(uint64_t serial);
  bool AcceptPreview(uint64_t serial);
  void WriteHint(const string& message);
  void Start();
  void Reap();
  void CloseSocket();
  // Drops the child and postpones the next start.
  void Retire();
  // The answer, or -1 when none is available within the time.
  int ReadReply(Clock::time_point deadline = {});

  const vector<string> command_;
  const string home_;
  std::mutex mutex_;
  int fd_ = -1;
  pid_t pid_ = -1;
  bool ready_ = false;
  bool can_prepare_ = false;
  struct CompletionChannel;
  std::shared_ptr<CompletionChannel> channel_;
  std::weak_ptr<DeferredChoice> deferred_;
  uint64_t serial_ = 0;
  uint64_t pending_ = 0;
  int pending_words_ = 0;
  string partial_reply_;
  Clock::time_point launched_{};
  Clock::time_point sent_{};
  Clock::time_point retry_after_{};
};

}  // namespace rime

#endif  // RIME_SELECTIVE_CHOICE_SCORER_H_
