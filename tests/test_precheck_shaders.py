import importlib.util
import tempfile
import types
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("precheck", ROOT / "tools/precheck-shaders/precheck.py")
precheck = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(precheck)


class FeatureSetTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        for name in ("UnifiedWater", "TreeWind"):
            ini = self.root / "features" / name / "Shaders/Features" / f"{name}.ini"
            ini.parent.mkdir(parents=True)
            ini.write_text("[Info]\n")
        self.tool = types.SimpleNamespace(
            feature_define_map=lambda root: {"UnifiedWater": "UNIFIED_WATER", "TreeWind": None},
            profile_strip_defines=lambda root, profile, runtime="SE": ({"VR"}, {"Common"}, {"VR"}),
        )

    def test_disabled_features_lose_their_define(self):
        precheck.limit_features(self.tool, self.root, {"UnifiedWater", "TreeWind"})
        strip, include, off = self.tool.profile_strip_defines(self.root, "aio")
        self.assertEqual(strip, {"VR", "UNIFIED_WATER"})
        self.assertEqual(include, {"Common"})
        self.assertEqual(off, {"VR", "UnifiedWater", "TreeWind"})

    def test_a_misspelled_feature_is_refused(self):
        with self.assertRaisesRegex(ValueError, "Unified Water"):
            precheck.limit_features(self.tool, self.root, {"Unified Water"})


if __name__ == "__main__":
    unittest.main()
