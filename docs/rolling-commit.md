# Rolling commit

`rolling_commit` is a processor for typing without stopping at every word. While the user types on,
it sends the settled leading words of the composition to the client and leaves the rest composing.
It is off by default, and installing the plugin doesn't enable it.

## Behavior

Typing `womenmingtian` without a space shows a sentence as before. Once 我们 has stopped changing and
enough text follows it, the next letter sends 我们 and leaves the rest composing. Space, digits,
punctuation and Escape work as before on what is left.

- It acts only on a lowercase letter without modifiers. Any other key means the user is deciding,
  and the count of stable keys starts over.
- It judges what the composition showed before that letter. It never sends anything that the user
  hasn't seen as the first candidate.
- It works on `luna_pinyin` with `zh_hans` on, for one untouched segment of plain letters with the
  caret at the end and the first candidate highlighted.
- A word is what the engine used to build the sentence. That can be a longer phrase from its
  vocabulary, such as 我们今天. A phrase without a record of its own stops the processor, even when the
  user often types its parts.
- Words go in order. A word that it isn't sure about stops it, and everything from there on waits for
  the user.

A word is sent when all of these hold:

| Condition | Default |
| --- | --- |
| The word and everything before it stayed the same for `stable_keys` keys | 3 |
| At least `characters_ahead` characters follow it, twice as many after a single character | 2 |
| The user dictionary has the word for this code at least `min_uses` times | 3 |
| For a single character, at least `min_single_uses` times | 50 |
| Other words for this code have at most one use for every twenty of this one | fixed |

"This code" covers every spelling that the schema accepts, so a record for `women` also counts when
the user types `wm`. Competing words are matched just as broadly.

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

`test/rolling_commit_test.cc` covers the rules with a fake dictionary and a composition built by
hand. No test covers the dictionary lookup, the real segmentation or live typing. Replay unbroken
pinyin through a throwaway user directory before changing a threshold, and report the wrong words as
well as the share of the text that is sent.
