# Rolling commit

`rolling_commit` lets a writer type through word boundaries. With `womenmingtian`, a
subsequent letter can send 我们 and leave the remaining pinyin composing. A compatible
frontend and local reader can also finish 明天 when typing stops. There is no synthetic
Space. Space, digits, punctuation and Escape still act on what remains.

Sent text belongs to the client and cannot be taken back. Waiting costs nothing, because
the pinyin stays editable and a longer spelling converts better. So nothing goes by itself
unless it is very likely right. Whatever is less certain waits for the writer.

## Configuration

The processor is off by default. Installing the plugin alone enables nothing.

```yaml
patch:
  engine/processors:
    - llm_rerank_recorder   # when used, stays first
    - rolling_commit        # before speller
    - ascii_composer
    # ... the rest of the schema's list
  rolling_commit/enabled: true
```

- The session option `rolling_commit_off` disables both kinds of commit.
- By default a word needs a clear margin over every other reading of the letters, and a
  choice of it by the user before. See [Certainty](#certainty). A new dictionary sends
  nothing at first.
- `rolling_commit/min_margin` is that margin in log odds. It defaults to 3, about twenty
  to one. A higher value sends less and makes fewer mistakes.
- `rolling_commit/require_history: true` selects the older policy, which counts uses alone.
  Existing explicit `min_uses` or `min_single_uses` settings select it too, unless
  `require_history` is set explicitly.
- `rolling_commit/finish_word` enables the optional last-word handoff. It defaults to
  true in the default mode and false for history mode. Set it to false to keep
  just the rolling prefix. The last word needs the same certainty in both modes.
- `rolling_commit/min_characters` defaults to two in the default mode. A pair of
  single-character words can go together. A character on its own stays editable until
  more input or an explicit choice. Set this to one to allow single-character commits.
- Either mode requires simplified `luna_pinyin`, one untouched segment of plain
  lowercase letters, the caret at the end and the first candidate on the first page.
  It skips hidden menus, `dumb` mode, paging and `translator/disable_user_dict_for_patterns`.
- Configuring an input archive socket under `llm_rerank` or an alias such as
  `llm_rerank@name` disables the processor. The archive relies on commit notifications
  and would miss this text.

## While typing

The processor looks at the first candidate the engine already provided, before a new
lowercase letter reaches the speller. It takes the longest eligible prefix of complete
words from that sentence, sends those characters and keeps the exact remaining
input. The triggering letter reaches the speller once. It never pulls an unseen candidate.
Edits, other keys, option changes and reported client changes interrupt stability.

The same input boundaries, dictionary entries and displayed text must persist up to
each cut. A whole dictionary phrase can span several shorter words. Only full spellings
qualify. For long table entries the engine can count only indexed syllables in
`quality_len`, so the processor also checks the entire canonical spelling when needed.

| Within `rolling_commit` | Default | Require history |
| --- | --- | --- |
| `min_characters` | 2 | 1 |
| `stable_keys` | 2 | 3 |
| `characters_ahead` | 2 | 2 |
| `min_margin` | 3 | last word only |
| Uses of a word | 1 | `min_uses`, 3 |
| Uses of a single character | 50 | `min_single_uses`, 50 |
| Most uses of competing words | half as many | a twentieth |

A cut must leave at least `min_characters` displayed characters composing so a later
completion can finish them. With the default pair, a three-character phrase stays
together even if its first two characters already form a word. In history mode a single
character needs twice the configured lookahead.

In history mode a word must reach its minimum use count and have at least twenty uses
per competing use. With fewer than twenty uses, its last syllable must not grow into
the following input, and the next word needs a complete spelling or its own history.
Repeated single characters and adjacent copies of a fully spelled word stay together.

## Certainty

A stable first candidate can still be wrong. The letters of 去附近 begin with those of
屈服, and most spellings have homophones. Two things have to agree before text goes.

1. **The margin.** `ConversionMargin` reads the same letters in every way the engine's
   dictionaries and grammar allow: other homophones, other word boundaries and other
   syllable splits. It adds up the weight of the readings that keep
   the displayed text up to a cut and of those that don't. The log odds between the two
   must exceed `min_margin`. Each new letter is fresh evidence, so a word can become
   certain later. This needs no model and runs only when the other conditions hold.
   It approximates the engine's own ranking: the grammar sees one preceding word, and
   nothing from before the composition. It can't see letters that haven't been typed. When
   the last syllable is complete, a longer one (xian, xiang) doesn't count as another
   reading. The lookahead covers that for leading words, and the pause for the last word.
2. **The record.** The user has chosen the word for this spelling before, and everything
   else for it at most half as often. The dictionary's general frequencies alone are wrong
   too often. A single character needs fifty uses, because the context decides between its
   many homophones.

A word that fails either one stops everything after it. The next Space or punctuation
sends the whole line as usual.

## Last word

This path requires [selective choice](selective-choice.md), a version 4 reader and a
frontend that implements the handoff. The processor offers a unique `1 <number>` ticket
only on a normal letter append. All properties below start with `rolling_commit_`.

1. The frontend can collapse the list for an offered menu while showing the editable
   spelling. This is a display preference. The engine keeps its real first page and all
   choices. The processor withdraws `offer` on edits, navigation, client changes, option
   changes and commits. It never asks the engine to set `_hide_candidate`. The frontend
   returns the current `offer` in `request`. A fully spelled
   first component can already prime the reader through the transient `prefix` property.
   This step cannot commit a word.
2. The processor verifies the entire displayed spelling. It compares personal confirmations
   of the last component's spelling with longer spellings and phrases. Homophones
   count towards the same stopping point. The predictive dictionary lookup requests
   up to 64 entries to bound work during typing. Continuations beyond
   that window can be missed. This estimates where typing usually ends
   without favoring any particular candidate. A likely continuation of a
   standalone word stays editable. Inside a sentence the same evidence leaves the
   spelling open for a cadence check. When single-character commits are enabled, a standalone character with
   more than one confirmation of its spelling per twenty continuations can also get an open ticket.
3. Every word must then pass the checks under [Certainty](#certainty). Without an answer
   in `open` or `check`, the processor is not sure, and the frontend should show the choices
   when typing stops.
4. A ticket in `open` marks a spelling that one more letter could extend, such as `youxian`
   to `youxiang`. A ticket in `check` identifies a settled spelling. Once the
   client and marked range are known, `project` asks for an actual background read.
5. Only a matching reader result can produce the `rolling_commit_ready` message. It says
   that the text may go, not that the writer has stopped. Even a certain 屈服 can turn into
   去附近, and a read finishes between two letters. The frontend must wait for a pause that
   is long for this writer and drain queued edits before delivery. It can also request one
   `refine` read for an open spelling to prepare the next clause. The ticket then needs the
   `rolling_commit_refined` result.
6. After validating the client, source, marked range and ticket, the frontend may
   return `finish` once. The processor rechecks the menu, first candidate and exact
   spelling, sends the same first choice and clears the composition.

A new key, changed menu, old reader, missing reply or unsupported client can leave the
last word for the next key or manual confirmation. A pause inside a word can still finish
it early when the part before the pause is certain by itself. BackSpace edits the
remaining pinyin first.

## Learning and tests

Automatic text goes through the engine's commit sink without a selection or context
commit notification. It never teaches the dictionary or recorder. Explicit confirmations
still learn. An automatically sent word can lose weight over time as other words are
confirmed. The short-lived `rolling_commit` property passes committed text to the local
reader as context. No input is logged by this processor.

`test/rolling_commit_test.cc` exercises the policy and a temporary dictionary. The
frontend's separate probes cover handoff, timing and cancellation. Before changing
thresholds, replay continuous pinyin through a throwaway user directory. Count the lines
with a wrong commit, what a stop at each letter would send, and automatic coverage. An engine test alone cannot verify
what a macOS text client receives.
