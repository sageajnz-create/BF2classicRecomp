"""Regression checks for Windows disc setup. Run with python -m unittest."""

import hashlib
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from tools import windows_setup


class WindowsSetupTests(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        root = Path(scratch.name)
        self.source = root / "disc"
        self.install = root / "install"
        self.source.mkdir()
        self.install.mkdir()
        for name in ("Data", "media"):
            directory = self.source / name
            directory.mkdir()
            (directory / "sample.dat").write_bytes(b"disc content")
        image = b"synthetic executable"
        (self.source / "default.xbe").write_bytes(image)
        digest = patch.object(windows_setup, "XBE_SHA256", hashlib.sha256(image).hexdigest())
        digest.start()
        self.addCleanup(digest.stop)

    def test_folder_import_preserves_existing_install_on_repeat(self):
        (self.source / "settings.txt").write_text("outside the disc layout")
        progress = []
        windows_setup.import_disc(self.source, self.install, progress.append)
        imported = self.install / "game_files"
        self.assertTrue(windows_setup.has_game_files(imported))
        self.assertFalse((imported / "settings.txt").exists())
        self.assertEqual(progress[-1], 1.0)
        (imported / "keep.txt").touch()
        windows_setup.import_disc(self.source, self.install)
        self.assertTrue((imported / "keep.txt").exists())

    def test_failed_copy_leaves_no_partial_install(self):
        with patch.object(windows_setup.shutil, "copyfile", side_effect=OSError("copy failed")):
            with self.assertRaisesRegex(OSError, "copy failed"):
                windows_setup.import_disc(self.source, self.install)
        self.assertEqual(list(self.install.iterdir()), [])

    def test_wrong_build_leaves_no_partial_install(self):
        (self.source / "default.xbe").write_bytes(b"another build")
        with self.assertRaisesRegex(windows_setup.SetupError, "different Xbox executable"):
            windows_setup.import_disc(self.source, self.install)
        self.assertEqual(list(self.install.iterdir()), [])

    def test_unsafe_path_components_are_rejected(self):
        for component in ("..", "..\\outside", "AUX", "script:stream", "name."):
            with self.subTest(component=component), self.assertRaises(windows_setup.SetupError):
                windows_setup.checked_path(("Data", component))
