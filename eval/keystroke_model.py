"""Optional local MSIME rerank-v2 scorer for headless experiments.

Model cards, interface and checksums are linked in README.md. No downloads,
remote code or persistent caches. Run in an isolated offline scoring process.
"""

import hashlib
import json
from pathlib import Path

if __package__:
    from .choice_history import PAGE_SIZE, valid_word
    from .choice_policy import UnsupportedCandidates
else:
    from choice_history import PAGE_SIZE, valid_word
    from choice_policy import UnsupportedCandidates


_VOCAB = "d7fb2e70de9f0c2c65b822a8fbf604655bfef6d0dcd8f1975d73f1cd5ea7f038"
_DIGESTS = {
    "8M": (
        "e036febfb8f7bdf941f1637be127ff539ea95b937a4c2a27f4c6ab897138fc6c",
        "33e2b903a0d576730488864a007e67d518d8c7123572e6f4f77a80487fb5eda5",
    ),
    "25M": (
        "827d9ecae4fdfb8ac06d15fbcef827705a55f72ea5e39c96f805f2f1350ee58f",
        "fdeb4f150fd6a9f937b130ccef4f3248436a9b783202e125fd0a2d1fe3661283",
    ),
}


def _checked(path, expected):
    with path.open("rb") as stream:
        data = stream.read(32 * 1024 * 1024 + 1)
    if hashlib.sha256(data).hexdigest() != expected:
        raise ValueError("Incompatible model artifact")
    return data


def _prefix_tree(context, candidates):
    # Each position predicts the *next* character. Sibling branches must
    # never be mutually visible, even when they share the same position.
    nodes = list(context)
    positions = list(range(len(context)))
    parents = list(range(-1, len(context) - 1))
    prefixes = {(): len(context) - 1}
    steps = []
    for candidate in candidates:
        row = []
        for j in range(len(candidate)):
            prefix = candidate[:j]
            if prefix not in prefixes:
                prefixes[prefix] = len(nodes)
                nodes.append(prefix[-1])
                positions.append(len(context) + j - 1)
                parents.append(prefixes[prefix[:-1]])
            row.append(prefixes[prefix])
        steps.append(row)
    return nodes, positions, parents, steps


class KeystrokeModel:
    """One stateless request for the first-page words and session suffix."""

    def __init__(self, directory, variant):
        graph_hash, meta_hash = _DIGESTS[variant]
        root = Path(directory)
        graph = _checked(root / "lm_step.ort", graph_hash)
        config = json.loads(_checked(root / "model.json", meta_hash))
        tokens = json.loads(_checked(root / "vocab.json", _VOCAB))["tokens"]

        import numpy as np
        import onnxruntime as ort

        ort.disable_telemetry_events()
        options = ort.SessionOptions()
        options.intra_op_num_threads = 2
        options.inter_op_num_threads = 1
        options.add_session_config_entry("session.intra_op.allow_spinning", "0")
        options.add_session_config_entry("session.inter_op.allow_spinning", "0")
        options.log_severity_level = 3
        self._session = ort.InferenceSession(
            graph, options, providers=["CPUExecutionProvider"])
        self._ids = {token: index for index, token in enumerate(tokens)}
        self._bos, self._unk = config["bos"], config["unk"]
        shape = (config["layers"], config["heads"], 0, config["head_dim"])
        self._empty = dict(cache_k=np.empty(shape, np.float32),
                           cache_v=np.empty(shape, np.float32),
                           cache_h=np.empty((0, config["width"]), np.float32),
                           cache_z=np.empty(0, np.float32))
        self.variant = variant

    def __call__(self, preceding, words):
        """Discount the context-free prior already partly reflected by Rime."""
        contextual = self.raw_scores(preceding[-24:], words)
        prior = self.raw_scores("", words)
        return tuple(score - .25 * base for score, base in zip(contextual, prior))

    def raw_scores(self, preceding, words):
        import numpy as np

        if (not isinstance(preceding, str) or not 1 <= len(words) <= PAGE_SIZE
                or not all(valid_word(w) for w in words)):
            raise ValueError("Unsupported model request")
        context = [self._bos] + [self._ids.get(ch, self._unk) for ch in preceding[-64:]]
        # Quantized execution can depend on the input layout. Fix the tree
        # order independently of Rime rank, then restore the caller's order.
        if any(ch not in self._ids for word in words for ch in word):
            raise UnsupportedCandidates("Unrecognized candidate character")
        order = sorted(range(len(words)), key=words.__getitem__)
        candidates = [tuple(self._ids[ch] for ch in words[i]) for i in order]
        nodes, positions, parents, steps = _prefix_tree(context, candidates)
        visible = np.eye(len(nodes), dtype=bool)
        for i, parent in enumerate(parents[1:], 1):
            visible[i, :i] = visible[parent, :i]
        lengths = [len(c) for c in candidates]
        width = max(lengths)

        def padded(rows):
            return np.array([list(row) + [0] * (width - len(row)) for row in rows],
                            dtype=np.int64)

        inputs = dict(self._empty, nodes=np.array(nodes, dtype=np.int64),
                      positions=np.array(positions, dtype=np.int64), visible=visible,
                      candidates=padded(candidates), steps=padded(steps),
                      lengths=np.array(lengths, dtype=np.int64))
        scores, = self._session.run(["scores"], inputs)
        if scores.shape != (len(words),) or not np.isfinite(scores).all():
            raise ValueError("Invalid character scores")
        restored = [0.] * len(words)
        for i, score in zip(order, scores):
            restored[i] = float(score)
        return tuple(restored)
