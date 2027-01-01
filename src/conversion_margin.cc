//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include "conversion_margin.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

#include <rime/algo/syllabifier.h>
#include <rime/dict/dictionary.h>
#include <rime/dict/prism.h>
#include <rime/dict/user_dictionary.h>
#include <rime/gear/grammar.h>

namespace rime {

namespace {

// Words read per edge and per dictionary, and lines kept per state.
constexpr int kHomophones = 6;
constexpr size_t kLines = 4;
// The same reach as the translator's own sentence query.
constexpr size_t kUserPhraseSyllables = 5;

constexpr double kNever = -std::numeric_limits<double>::infinity();

double AddLogs(double a, double b) {
  if (a < b)
    std::swap(a, b);
  return b == kNever ? a : a + std::log1p(std::exp(b - a));
}

// How far a line follows the displayed text, in bytes, and whether it has left.
using Progress = std::pair<size_t, bool>;
// The weight of all lines that share a progress and a last word.
using Lines = map<string, double>;

using Words = map<size_t, map<string, an<DictEntry>>>;

template <class Collector>
void Enroll(const an<Collector>& found, Words* words) {
  if (!found)
    return;
  for (auto& edge : *found) {
    auto& same_end = (*words)[edge.first];
    for (int i = 0; i < kHomophones && !edge.second.exhausted(); ++i) {
      const auto entry = edge.second.Peek();
      if (!entry)
        break;
      auto& known = same_end[entry->text];
      if (!known || known->weight < entry->weight)
        known = entry;
      if (!edge.second.Next())
        break;
    }
  }
}

}  // namespace

vector<double> ConversionMargin::Measure(const string& input,
                                         const vector<string>& words) const {
  if (!dictionary_ || !dictionary_->loaded() || !dictionary_->prism() ||
      input.empty() || words.empty())
    return {};
  SyllableGraph graph;
  Syllabifier syllabifier("", true);
  if (syllabifier.BuildSyllableGraph(input, *dictionary_->prism(), &graph) !=
      static_cast<int>(input.size()))
    return {};
  string shown;
  for (const auto& word : words)
    shown += word;

  map<size_t, map<Progress, Lines>> states;
  states[0][{0, false}][""] = 0;
  for (const auto& edge : graph.edges) {
    const auto state = states.find(edge.first);
    if (state == states.end())
      continue;
    Words next;
    if (user_dictionary_ && user_dictionary_->loaded())
      Enroll(user_dictionary_->Lookup(graph, edge.first, kUserPhraseSyllables),
             &next);
    Enroll(dictionary_->Lookup(graph, edge.first), &next);
    for (const auto& [progress, lines] : state->second) {
      vector<std::pair<string, double>> best(lines.begin(), lines.end());
      const size_t count = std::min(best.size(), kLines);
      std::partial_sort(
          best.begin(), best.begin() + count, best.end(),
          [](const auto& a, const auto& b) { return a.second > b.second; });
      best.resize(count);
      for (const auto& [end, entries] : next) {
        for (const auto& [text, entry] : entries) {
          Progress after = progress;
          if (!progress.second) {
            const size_t rest = shown.size() - progress.first;
            const size_t limit = std::min(rest, text.size());
            size_t same = 0;
            while (same < limit && shown[progress.first + same] == text[same])
              ++same;
            after = {progress.first + same, same < text.size()};
          }
          for (const auto& [last, weight] : best) {
            const double total =
                weight + Grammar::Evaluate(last, text, entry->weight,
                                           end == input.size(), grammar_);
            auto& lines_after = states[end][after];
            const auto known = lines_after.find(text);
            if (known == lines_after.end())
              lines_after[text] = total;
            else
              known->second = AddLogs(known->second, total);
          }
        }
      }
    }
  }
  const auto whole = states.find(input.size());
  if (whole == states.end())
    return {};

  vector<double> margins;
  size_t end = 0;
  for (const auto& word : words) {
    end += word.size();
    double with = kNever;
    double against = kNever;
    for (const auto& [progress, lines] : whole->second) {
      // Two characters can share leading bytes. Leaving inside the last
      // character of a word still leaves before its end.
      double& side = progress.first >= end ? with : against;
      for (const auto& line : lines)
        side = AddLogs(side, line.second);
    }
    margins.push_back(with == kNever ? kNever : with - against);
  }
  return margins;
}

}  // namespace rime
