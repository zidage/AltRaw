#  Copyright 2026 Yurun Zi
#  SPDX-License-Identifier: Apache-2.0
"""Conversion checks with the pinned Google file. Run in either conversion environment."""

import contextlib
import io
import itertools
import os
from pathlib import Path
import sys
import unittest


@unittest.skipUnless(os.environ.get("SELFIE_TFLITE"), "Set SELFIE_TFLITE to the Google model")
class SelfieConversionTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
        import convert_selfie_multiclass as conversion

        cls.conversion = conversion
        cls.reference = staticmethod(conversion.reference_model(Path(os.environ["SELFIE_TFLITE"])))

    def test_AsymmetricPatternsDistinguishEveryPairOfClasses(self):
        with contextlib.redirect_stdout(io.StringIO()):
            self.conversion.verify(self.reference, self.reference)
            for a, b in itertools.combinations(range(6), 2):
                order = list(range(6))
                order[a], order[b] = b, a
                with self.subTest(classes=(a, b)), self.assertRaisesRegex(ValueError, "probability"):
                    self.conversion.verify(self.reference, lambda x: self.reference(x)[..., order])

    def test_WrongNormalizationChannelOrderAndSpatialAxesFail(self):
        changes = {
            "unit range": lambda x: self.reference((x + 1) / 2),
            "BGR": lambda x: self.reference(x[..., ::-1].copy()),
            "input axes": lambda x: self.reference(x.swapaxes(1, 2).copy()),
            "output axes": lambda x: self.reference(x).swapaxes(1, 2),
        }
        for name, changed in changes.items():
            with self.subTest(change=name), contextlib.redirect_stdout(io.StringIO()):
                with self.assertRaisesRegex(ValueError, "probability"):
                    self.conversion.verify(self.reference, changed)

    def test_InvalidLogitsFailBeforeSoftmax(self):
        import numpy as np

        scores = np.zeros(self.conversion.LOGITS, dtype=np.float32)
        for invalid in [scores.transpose(0, 3, 1, 2), scores[..., :5], scores.astype(np.float16),
                        np.full_like(scores, np.nan), np.full_like(scores, np.inf)]:
            with self.assertRaisesRegex(ValueError, "finite float32 NHWC"):
                self.conversion.probabilities(invalid)

    def test_OtherSourceBytesFailBeforeModelLoad(self):
        with self.assertRaisesRegex(ValueError, "Unexpected SHA-256"):
            self.conversion.reference_model(Path(__file__))
