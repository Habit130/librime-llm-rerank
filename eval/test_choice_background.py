"""The CPU kernel against numpy. Skipped on a Mac without 512-bit SME."""

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "choice"))

from background import BackgroundModel, Kernel  # noqa: E402


def supported():
    if sys.platform != "darwin":
        return False
    names = ("hw.optional.arm.FEAT_SME", "hw.optional.arm.FEAT_BF16")
    result = subprocess.run(["/usr/sbin/sysctl", "-n", *names], capture_output=True, text=True)
    return result.stdout.split() == ["1", "1"]


class CancellationTest(unittest.TestCase):
    def test_cancelled_read_never_starts_another_layer(self):
        model = BackgroundModel.__new__(BackgroundModel)
        model._layers = [object()]  # A layer access would fail the test.
        model._encode = lambda text: [1]
        model._embed = lambda ids: np.zeros((1, 1024), np.float32)
        self.assertIsNone(model.read("上文", cancelled=lambda: True))


def group_fixture():
    rng = np.random.default_rng(17)
    parts = []
    for rows in (64, 128, 64):
        data = rng.integers(0, 256, (rows, 3, 64), dtype=np.uint8)
        scales = rng.random((rows, 3), dtype=np.float32)
        biases = -100 * rng.random((rows, 3), dtype=np.float32)
        parts.append((data, scales, biases))
    reference = np.concatenate([
        (data * scales[..., None] + biases[..., None]).reshape(len(data), -1)
        for data, scales, biases in parts])
    return parts, Kernel.pack(reference)


class PackTest(unittest.TestCase):
    def test_group_pack_on_older_kernel_and_invalid_shapes(self):
        kernel = Kernel.__new__(Kernel)
        kernel._pack = None
        parts, reference = group_fixture()
        self.assertTrue(np.array_equal(kernel.pack_groups(parts), reference))
        data, scales, biases = parts[0]
        for bad in ([], [(data[0], scales, biases)], [(data[:32], scales, biases)],
                    [(data, scales[:, :2], biases)], [(data, scales, biases.astype(np.float64))],
                    [(data[:, :, :-1], scales, biases)], [parts[0]] * 97):
            with self.assertRaises(ValueError):
                kernel.pack_groups(bad)

    def test_rounds_to_even_and_rejects_other_shapes(self):
        matrix = np.zeros((64, 64), np.float32)
        matrix[0, :3] = 1., 1. + 2. ** -8, 1. + 3 * 2. ** -8
        packed = Kernel.pack(matrix)
        self.assertEqual((2, 32, 32, 2), packed.shape)
        self.assertEqual([0x3f80, 0x3f80, 0x3f82],
                         [int(packed[0, i // 2, 0, i % 2]) for i in range(3)])
        for bad in (matrix[:32], matrix.astype(np.float64), np.full((64, 64), np.inf, np.float32)):
            with self.assertRaises(ValueError):
                Kernel.pack(bad)


@unittest.skipUnless(supported(), "needs ARM SME")
class KernelTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.directory.cleanup)
        library = Path(cls.directory.name) / "kernels.dylib"
        subprocess.run(["/usr/bin/clang++", "-mcpu=native", "-O3", "-std=c++17", "-dynamiclib",
                        "-Wall", "-Wextra", "-Werror", str(ROOT / "choice/kernels.cc"),
                        "-o", str(library)], check=True)
        cls.kernel = Kernel(library)

    def test_group_pack_matches_reference_bits(self):
        self.assertIsNotNone(self.kernel._pack)
        parts, reference = group_fixture()
        self.assertTrue(np.array_equal(self.kernel.pack_groups(parts), reference))
        parts[1][2][-1, -1] = np.inf
        with self.assertRaises(ValueError):
            self.kernel.pack_groups(parts)

    def test_matches_numpy(self):
        random = np.random.default_rng(3)
        for count, depth, width in ((1, 64, 64), (16, 128, 192), (17, 1024, 4096), (32, 3072, 1024)):
            # Values that bfloat16 holds exactly, so only the products are compared.
            matrix = random.integers(-64, 64, (width, depth)).astype(np.float32) / 64
            x = random.integers(-64, 64, (count, depth)).astype(np.float32) / 64
            out = self.kernel(x, Kernel.pack(matrix))
            self.assertLess(float(np.abs(out - x @ matrix.T).max()), 1e-3)

    def test_rejects_bad_input(self):
        packed = Kernel.pack(np.ones((64, 64), np.float32))
        for x in (np.ones((33, 64), np.float32), np.ones((1, 128), np.float32)):
            with self.assertRaises(ValueError):
                self.kernel(x, packed)
        with self.assertRaises(FloatingPointError):
            self.kernel(np.full((1, 64), np.nan, np.float32), packed)


if __name__ == "__main__":
    unittest.main()
