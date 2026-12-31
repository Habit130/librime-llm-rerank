# Selective choice

`selective_choice` is a filter that can move one of candidates 2–5 to the front when the
preceding text calls for it, and otherwise leaves the engine's order alone. It is the online
form of the policy in [`eval/choice-context.md`](../eval/choice-context.md). It is off by
default, and installing the plugin doesn't start it.

## Parts

| Part | Role |
| --- | --- |
| `src/selective_choice_filter.*` | Follows the session, asks for a decision and applies it. |
| `src/selective_choice_scorer.*` | Starts the scorer process and talks to it over a private socket pair. |
| `choice/service.py` | The scorer: request checks, in-memory history and the decision. |
| `choice/background.py`, `choice/kernels.cc` | Qwen3-0.6B on the CPU, reading the preceding text ahead of time. |
| `eval/choice_*.py`, `eval/keystroke_model.py` | The policy, its features and the small foreground model. |

The filter is compiled with the plugin, so it always matches the engine it is loaded into. The
process announces a protocol version, and the filter ignores any other version. A plugin and a
runtime from different versions therefore leave the engine's order: change and restore them together.

## Behavior

- It works only in Squirrel, for `luna_pinyin` with `zh_hans` on, for a single segment of plain
  lowercase letters with the caret at the end.
- A frame has 15 ms. While the process is loading, late or gone, the engine's order stays. The
  key path never waits for the process to start.
- The background model starts reading when a new word begins. Later keys of that word can use
  the result. The foreground model runs only when the background result makes a move plausible.
- A move must be the only change to the order. It is refused when the words for the whole input
  don't visibly end within 256 candidates.
- An edited composition gets no suggestion. What `rolling_commit` leaves of one counts as new.
- The preceding text includes punctuation, letters and digits. BackSpace takes the last character
  away, and a new line or a canceled composition leaves the text alone. A key that may move the
  caret, such as an arrow, clears it. Squirrel doesn't pass on Command shortcuts or mouse clicks, so
  after a paste, an undo or a click in the same application the text can be out of date until one
  of the other rules clears it. That can only cost accuracy.
- A move needs a margin of 1.5 over every other word.
- Text sent by [`rolling_commit`](rolling-commit.md) counts as context. It is no evidence about the order.
- The process exits after five idle minutes, and the next word starts it again.

## Privacy

Session text is at most 64 characters, and it is held only in memory by the filter and the
process. Neither uses it any more once the client application changes, 90 seconds pass without
input, or the filter meets a key that may have moved the caret. A click or a Command shortcut isn't
such a key, because Squirrel doesn't pass it on. Turning English mode on clears it too, and nothing
typed in that mode is held. No timer erases it: the filter clears it with the next input, and the
process with the next request or when it exits. The process runs in a sandbox without network
access, file writes or child processes. It keeps no log.

The fitted coefficients, the models and the choices they come from are personal. They stay on
the machine: never commit them, print them or attach them to an issue.

## Configuration

```yaml
patch:
  "engine/filters/+":
    - selective_choice   # after uniquifier, before llm_rerank
    - llm_rerank
  selective_choice/enabled: true
  llm_rerank/reranking_enabled: false
```

Reranking has to be turned off explicitly, because two filters must not reorder the same page.
Recording can stay on: `llm_rerank` then sees the order after the move. The switch option
`selective_choice_off` turns the filter off within a session.

`selective_choice/runtime` names the runtime directory. The default is
`~/Library/Application Support/Squirrel/SelectiveChoice/current`.

## Runtime directory

The user must own the directory, nobody else may write to it, and nobody else may read
`service.py` or `manifest.json`. A directory that is missing or fails this check leaves the
engine's order. It needs an Apple silicon Mac with SME and Homebrew's
Python 3.11.

| Path | Content |
| --- | --- |
| `service.py`, `background.py` | From `choice/`. |
| `eval/` | `choice_context.py`, `choice_context_features.py`, `choice_history.py`, `choice_policy.py` and `keystroke_model.py` from `eval/`. |
| `kernels.dylib` | `choice/kernels.cc`, built on this machine with the command in the file. |
| `lib/` | `numpy`, `onnxruntime`, `tokenizers` and their dependencies. |
| `keystroke/` | `lm_step.ort`, `model.json` and `vocab.json` of the 8M foreground model. |
| `background/` | `config.json`, `tokenizer.json` and `model.safetensors`, 8-bit with group size 64. |
| `profile.json` | `version` 1, `before_event`, and the `stopping` and `ranking` coefficients by feature name. |
| `manifest.json` | The SHA-256 of every other file. This detects damage and mixed versions. It is not a defense against someone who can write to the directory. The process refuses to start on any difference, extra files included, and the engine's order then stays without a notice. Test only on a copy: Python and ONNX Runtime leave files behind when they run here outside the sandbox. |

Changing the runtime is a live deployment and needs habit's go-ahead.

## Tests

`test/selective_choice_test.cc` covers the filter with a fake scorer and the process channel with
shell scripts. `eval/test_choice_service.py` covers the scorer with fake models.
`eval/test_choice_background.py` compares the kernel with numpy and skips without SME. No test
covers the real models or live input, so compare a changed runtime with the installed one on
synthetic input before asking to install it.
