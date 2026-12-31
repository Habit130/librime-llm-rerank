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
process announces `READY 3` for queries only or `READY 4` for queries and optional forecasts.
An unsupported version leaves the engine order unchanged. Restore the old runtime together
with an older plugin that cannot read version 4.

## Behavior

- It works only in Squirrel, for `luna_pinyin` with `zh_hans` on, for a single segment of plain
  lowercase letters with the caret at the end.
- A frame has 15 ms. While the process is loading, late or gone, the engine's order stays. The
  key path never waits for the process to start. A split greeting or reply can arrive in
  several reads within the same budget. Only a complete line for the expected frame counts.
- The reader can start at the previous commit or during the previous composition. Later keys
  can use the result. The foreground model runs only when a move looks plausible, or on a retry.
- A move must be the only change to the order. It is refused when the words for the whole input
  don't visibly end within 256 candidates.
- An edited composition gets no suggestion. What `rolling_commit` leaves of one counts as new.
- The preceding text includes punctuation, letters and digits. BackSpace takes the last character
  away, and a new line or a canceled composition leaves the text alone. A key that may move the
  caret, such as an arrow, clears it. Squirrel doesn't pass on Command shortcuts or mouse clicks, so
  after a paste, an undo or a click in the same application the text can be out of date until one
  of the other rules clears it. That can only cost accuracy.
- An ordinary move needs a margin greater than 1.5 over every other word. When
  the original first word is a single character, the reader uses a background
  coefficient of 0.6 for that frame. It keeps 0.5 for longer first words and
  immediate retries. The retry margin stays at 0.25.
- Text sent by [`rolling_commit`](rolling-commit.md) counts as context. It is no evidence about the order.
- The process exits after five idle minutes, and the next word starts it again.

## Reading ahead

The version 4 service uses one worker. Its first priority is the current context. Next
comes one proposed cut, followed by possible next contexts. The following hints use
the existing private socket, without a synchronous reply.

| Hint | When the reader uses it |
| --- | --- |
| `W <session> <hex_context>` | After a short commit, adopt an exact match or read the actual preceding text. |
| `P <serial> <hex_prefix>` | While composing a sentence, prepare for a possible cut of up to four characters. |
| `F <serial> <hex_word>` | Read the displayed candidate, then the closest rival if available. The first read alone can signal readiness. |
| `B` | When a preceding query still owns the socket, wake the latest unsent frame after the old reply. |
| `R <serial>` | After an early completion, also prepare the displayed word followed by a Chinese comma or full stop. |

A complete first word must pass the usual spelling checks. A page with exact word
candidates must also include the displayed word and reach a stopping probability of
0.3 before the service accepts F. An F can cover a whole sentence even when the filter
has no word to move. The latter case still requires the processor to verify every
component and the frontend to verify the text client.

Only the next matching attempt can adopt a preparation. A different context, session
or expired history prevents reuse. Each new frame cancels the previous F and R work.
The worker checks for cancellation between model layers. If the exact job
is still needed after a commit, the model can finish the same call. Only a full
result can satisfy the original job.
None of the hints reports a choice or changes a displayed order.

An inherited nonblocking pipe on descriptor 3 carries one native 64-bit unsigned
integer per notice. Zero signals startup or a B wake. A wake lets the filter
check for the handshake or discard the preceding reply. Only the latest live
composition owns an unsent frame and it still needs its own read. A positive
serial identifies a completed F.
The high bit marks an R for that serial. Only the current frame can receive either
notice, at most once each. A missing notice never commits text. The reader can finish
a pending query after its ranking deadline, but a late promotion cannot change the
shown word or authorize automatic acceptance of a different first choice.

## Privacy

Session text is at most 64 characters, and it is held only in memory by the filter and the
process. Neither uses it any more once the client application changes, 90 seconds pass without
input, or the filter meets a key that may have moved the caret. A click or a Command shortcut isn't
such a key, because Squirrel doesn't pass it on. Turning English mode on clears it too, and nothing
typed in that mode is held. The filter checks expiry on the next input, speculative read or
completion. Only input and commits refresh its idle clock. The process checks on the next
request and keeps no state on exit. The process runs in a sandbox without network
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

At startup the native kernel can dequantize 32 × 64 tiles directly into the
packed bfloat16 panels. With an older kernel that has only `project`, the reader
keeps the NumPy conversion. Both paths use the same row order and rounding.
The checkpoint, model and per-key scoring are unchanged by this optimization.

Changing the runtime is a live deployment and needs habit's go-ahead.

## Tests

`test/selective_choice_test.cc` covers the filter with a fake scorer and the process channel with
shell scripts. A Python fixture writes startup and projection results to the actual pipe
and the test pumps the main queue. `eval/test_choice_service.py` covers the scorer with fake models.
`eval/test_choice_background.py` checks the fallback converter and, on SME hardware, compares
packed bits and matrix products with NumPy. No test
covers the real models or live input, so compare a changed runtime with the installed one on
synthetic input before asking to install it.
