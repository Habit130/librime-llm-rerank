# Rolling commit

`rolling_commit` is a processor for typing without stopping at every word. While the user types on,
it sends the settled leading words of the composition to the client and leaves the rest composing.
It is off by default, and installing the plugin doesn't enable it.

## Behavior

Typing `womenmingtian` without a space shows a sentence as before. Once 我们 has stopped changing and
enough text follows it, the next letter sends 我们 and leaves the rest composing. Space, digits,
punctuation and Escape work as before on what is left.

- It acts only on a lowercase letter without modifiers. Any other key means the user is deciding,
  and the count of stable keys starts over. Clearing the composition, moving the caret away from
  the end, changing an option or receiving a client change also resets the count, even if it
  happens between keystrokes.
- It judges what the composition showed before that letter. It never sends anything that the user
  hasn't seen as the first candidate.
- It works on `luna_pinyin` with `zh_hans` on, for one untouched segment of plain letters with the
  caret at the end and the first candidate highlighted. It skips a segment marked for paging,
  even after a return to the first page. It never pulls candidates to make this decision.
- It stays out of `dumb` mode, hidden menus and inputs that match
  `translator/disable_user_dict_for_patterns`.
- A word is what the engine used to build the sentence. That can be a longer phrase from its
  vocabulary, such as 我们今天. A phrase without a record of its own stops the processor, even when the
  user often types its parts.
- Words go in order. A word that it isn't sure about stops it, and everything from there on waits for
  the user.

A word is sent when all of these hold:

| Condition | Default |
| --- | --- |
| Displayed text, dictionary entries and input boundaries stayed the same through this word for `stable_keys` keys | 3 |
| At least `characters_ahead` characters follow it, twice as many after a single character | 2 |
| The user dictionary has the word for this code at least `min_uses` times | 3 |
| For a single character, at least `min_single_uses` times | 50 |
| Other words for this code have at most one use for every twenty of this one | fixed |

Only fully spelled words can go. For example, a record for `women` cannot send 我们 for `wm`.
The processor checks the spelling information on each component of the first candidate. It
keeps repeated single characters and adjacent copies of the same fully spelled word together
for manual confirmation while they appear that way.

With fewer than twenty uses, one competing choice would be enough to stop the word. Two extra
checks apply in that case.

- If the letters after the word can extend its last syllable, leave the word editable.
  In `kaifanianqing` the `n` after `kaifa` could finish `fan`. In `bixuanpai` both letters of
  `an` after `bixu` could be part of `xuan`.
- Wait until the following word is fully spelled or its dictionary entry has at least `min_uses`
  confirmations. That following word still has to pass every check before it can go itself.

A failed count or competition check is remembered only as long as the same prefix keeps growing
without interruption. The processor checks again after an edit or a change to the prefix.

Stability alone isn't enough: a wrong homophone is often just as stable as the right one. The user's
own record is what separates them. It also means that a new user dictionary sends nothing at first.

## What it doesn't do

- **It can't take a word back.** Text that has been sent belongs to the client, and BackSpace edits
  the pinyin that is still composing. The user corrects a wrong word like any other text.
- **It teaches nothing.** The text goes to the client without a commit notification. The user
  dictionary doesn't count it and the recorder stores no choice, so a wrong word can't reinforce
  itself. The remaining words still learn when the user confirms them. The cost is that a word that
  is mostly sent this way gets no fresh use, so its weight fades as other words are used. No replay
  has measured that over months.
- **It doesn't run with the input archive.** The archive follows commit notifications and would miss
  this text, so `llm_rerank/input_archive/socket` turns the processor off. The same holds under the
  name that a schema gives the filter with `llm_rerank@name`.

It reads the user dictionary that the engine already keeps. It stores, logs and sends nothing else.
`selective_choice` receives the text as context for the words after it, through the session property
`rolling_commit`, which is cleared at once.

## Configuration

```yaml
patch:
  engine/processors:
    - llm_rerank_recorder   # when used, stays first
    - rolling_commit        # anywhere before speller
    - ascii_composer
    # ... the rest of the schema's list
  rolling_commit/enabled: true
```

The switch option `rolling_commit_off` turns it off within a session.

## Tests

`test/rolling_commit_test.cc` covers the decision rules with a fake dictionary. It also runs
a real engine against a temporary dictionary to check learning from explicit choices, an
ambiguous spelling, the triggering letter and the final space. It does not exercise macOS text
clients. Replay unbroken pinyin through a throwaway user directory before changing a threshold,
and report the wrong words as well as the share of the text that is sent.
