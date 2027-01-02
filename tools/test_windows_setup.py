"""Regression checks for Windows disc setup, hardware auto-tune, INI I/O, and auto-update."""

import hashlib
import io
import json
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import patch
import urllib.error
import zipfile

from tools import windows_setup


def _make_synthetic_xbe(title_id=windows_setup.XBE_TITLE_ID, extra_size=0, marker=b""):
    base_addr = 0x00010000
    cert_off = 0x184
    min_size = cert_off + 0xB0
    buf = bytearray(min_size + extra_size)
    buf[0:4] = b"XBEH"
    struct.pack_into("<I", buf, 0x104, base_addr)
    struct.pack_into("<I", buf, 0x118, base_addr + cert_off)
    struct.pack_into("<I", buf, cert_off + 0x08, title_id)
    if marker:
        buf[min_size:min_size + len(marker)] = marker[:extra_size]
    return bytes(buf)


def _make_synthetic_xiso(path, files):
    """Create a minimal single-directory XDVDFS image containing {name: bytes}."""
    SECTOR = 2048
    root_sector = 33
    dir_buf = bytearray()
    entries = []
    next_sector = 34
    for name, content in files.items():
        name_bytes = name.encode("ascii")
        nsectors = (len(content) + SECTOR - 1) // SECTOR
        entries.append((name_bytes, next_sector, len(content), content))
        next_sector += max(1, nsectors)

    for idx, (name_bytes, sec, sz, _content) in enumerate(entries):
        rec_size = (0x0E + len(name_bytes) + 3) & ~3
        offset = len(dir_buf)
        left = 0
        right = 0
        dir_buf.extend(struct.pack("<HHIIBB", left, right, sec, sz, 0, len(name_bytes)))
        dir_buf.extend(name_bytes)
        dir_buf.extend(b"\x00" * (rec_size - 0x0E - len(name_bytes)))
    dir_buf.extend(b"\xFF" * (SECTOR - len(dir_buf)))

    with path.open("wb") as out:
        out.write(b"\x00" * (32 * SECTOR))
        desc = bytearray(SECTOR)
        desc[0:20] = b"MICROSOFT*XBOX*MEDIA"
        struct.pack_into("<II", desc, 0x14, root_sector, SECTOR)
        out.write(desc)
        out.write(dir_buf)
        for _name_bytes, _sec, _sz, content in entries:
            out.write(content)
            pad = (-len(content)) % SECTOR
            if pad:
                out.write(b"\x00" * pad)


class WindowsSetupTests(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        root = Path(scratch.name)
        self.root = root
        self.source = root / "disc"
        self.install = root / "install"
        self.source.mkdir()
        self.install.mkdir()
        for name in ("Data", "media"):
            directory = self.source / name
            directory.mkdir()
            (directory / "sample.dat").write_bytes(b"disc content")
        (self.source / "default.xbe").write_bytes(_make_synthetic_xbe(extra_size=32, marker=b"rev1"))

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
        # Corrupt / non-XBE header
        (self.source / "default.xbe").write_bytes(b"another build")
        with self.assertRaisesRegex(windows_setup.SetupError, "XBEH header"):
            windows_setup.import_disc(self.source, self.install)
        self.assertEqual(list(self.install.iterdir()), [])

        # Valid XBEH header but wrong Xbox Title ID (not Battlefront II 4C41001A)
        (self.source / "default.xbe").write_bytes(_make_synthetic_xbe(title_id=0x4D530004, extra_size=16))
        with self.assertRaisesRegex(windows_setup.SetupError, "4C41001A"):
            windows_setup.import_disc(self.source, self.install)
        self.assertEqual(list(self.install.iterdir()), [])

    def test_alternate_revision_and_pal_xbe_accepted_folder_and_xiso(self):
        # Folder import with different size & SHA-256 than Rev 1, same Title ID 4C41001A
        pal_xbe = _make_synthetic_xbe(title_id=windows_setup.XBE_TITLE_ID, extra_size=256, marker=b"pal-rev0")
        (self.source / "default.xbe").write_bytes(pal_xbe)
        windows_setup.import_disc(self.source, self.install)
        imported = self.install / "game_files"
        self.assertTrue(windows_setup.has_game_files(imported))
        self.assertEqual((imported / "default.xbe").read_bytes(), pal_xbe)

        # Synthetic XISO import with another revision/size
        install2 = self.root / "install_iso"
        install2.mkdir()
        rev0_xbe = _make_synthetic_xbe(title_id=windows_setup.XBE_TITLE_ID, extra_size=512, marker=b"ntsc-rev0")
        iso_path = self.root / "bf2_rev0.iso"
        _make_synthetic_xiso(iso_path, {
            "default.xbe": rev0_xbe,
            "Data": b"",  # overridden below
        })
        # Write a proper XISO containing default.xbe + Data/ + media/ directories
        SECTOR = 2048
        def _dir_rec(name, sec, sz, attr):
            nb = name.encode("ascii")
            rec = struct.pack("<HHIIBB", 0, 0, sec, sz, attr, len(nb)) + nb
            pad = (-len(rec)) % 4
            return rec + b"\x00" * pad

        root_dir = (
            _dir_rec("default.xbe", 36, len(rev0_xbe), 0x00)
            + _dir_rec("Data", 34, SECTOR, 0x10)
            + _dir_rec("media", 35, SECTOR, 0x10)
        )
        root_dir += b"\xFF" * (SECTOR - len(root_dir))
        data_dir = _dir_rec("a.lvl", 36 + (len(rev0_xbe) + SECTOR - 1) // SECTOR, 4, 0x00)
        data_dir += b"\xFF" * (SECTOR - len(data_dir))
        media_dir = _dir_rec("b.mvs", 36 + (len(rev0_xbe) + SECTOR - 1) // SECTOR + 1, 4, 0x00)
        media_dir += b"\xFF" * (SECTOR - len(media_dir))
        with iso_path.open("wb") as out:
            out.write(b"\x00" * (32 * SECTOR))
            desc = bytearray(SECTOR)
            desc[0:20] = b"MICROSOFT*XBOX*MEDIA"
            struct.pack_into("<II", desc, 0x14, 33, SECTOR)
            out.write(desc)
            out.write(root_dir)
            out.write(data_dir)
            out.write(media_dir)
            out.write(rev0_xbe)
            out.write(b"\x00" * ((-len(rev0_xbe)) % SECTOR))
            out.write(b"DATA" + b"\x00" * (SECTOR - 4))
            out.write(b"MVS!" + b"\x00" * (SECTOR - 4))

        windows_setup.import_disc(iso_path, install2)
        self.assertTrue(windows_setup.has_game_files(install2 / "game_files"))
        self.assertEqual((install2 / "game_files" / "default.xbe").read_bytes(), rev0_xbe)

        # Compressed archive gets a helpful error message
        archive_path = self.root / "bf2.7z"
        archive_path.write_bytes(b"7z")
        install3 = self.root / "install_7z"
        install3.mkdir()
        with self.assertRaisesRegex(windows_setup.SetupError, "compressed archive"):
            windows_setup.import_disc(archive_path, install3)

    def test_unsafe_path_components_are_rejected(self):
        for component in ("..", "..\\outside", "AUX", "script:stream", "name."):
            with self.subTest(component=component), self.assertRaises(windows_setup.SetupError):
                windows_setup.checked_path(("Data", component))

    def test_detect_hardware_schema(self):
        hw = windows_setup.detect_hardware()
        for key in ("cpu_name", "cpu_cores", "cpu_threads", "primary_gpu",
                    "primary_vram_mb", "primary_is_discrete", "has_hybrid_gpu",
                    "ram_gb", "screen_w", "screen_h", "refresh_hz"):
            self.assertIn(key, hw)
        self.assertGreaterEqual(hw["cpu_cores"], 1)
        self.assertGreaterEqual(hw["cpu_threads"], hw["cpu_cores"])
        self.assertGreater(hw["screen_w"], 0)
        self.assertGreater(hw["screen_h"], 0)

    def test_recommend_settings_tiers(self):
        # i5-6200U + GeForce 940M -> PERFORMANCE HD (2x exact, 16x AF)
        rec_940m = windows_setup.recommend_settings({
            "cpu_cores": 2, "cpu_threads": 4,
            "primary_gpu": "NVIDIA GeForce 940M", "primary_vram_mb": 2010,
            "primary_is_discrete": True, "screen_w": 1920, "screen_h": 1080,
        })
        self.assertEqual(rec_940m["tier"], "PERFORMANCE")
        self.assertEqual(rec_940m["settings"]["res_scale"], 2)
        self.assertEqual(rec_940m["settings"]["occlusion_mode"], "exact")
        self.assertEqual(rec_940m["settings"]["anisotropy"], 16)
        self.assertEqual(rec_940m["settings"]["fps_limit"], 0)
        self.assertEqual(rec_940m["settings"]["audio_buffer_count"], 12)

        # Integrated Intel UHD 620 -> PERFORMANCE (1x exact)
        rec_igpu = windows_setup.recommend_settings({
            "cpu_cores": 4, "cpu_threads": 8,
            "primary_gpu": "Intel(R) UHD Graphics 620", "primary_vram_mb": 128,
            "primary_is_discrete": False, "screen_w": 1366, "screen_h": 768,
        })
        self.assertEqual(rec_igpu["tier"], "PERFORMANCE")
        self.assertEqual(rec_igpu["settings"]["res_scale"], 1)
        self.assertEqual(rec_igpu["settings"]["occlusion_mode"], "exact")

        # GTX 1650 4 GB -> BALANCED
        rec_bal = windows_setup.recommend_settings({
            "cpu_cores": 6, "cpu_threads": 12,
            "primary_gpu": "NVIDIA GeForce GTX 1650", "primary_vram_mb": 4096,
            "primary_is_discrete": True, "screen_w": 1920, "screen_h": 1080,
        })
        self.assertEqual(rec_bal["tier"], "BALANCED")
        self.assertEqual(rec_bal["settings"]["res_scale"], 2)
        self.assertEqual(rec_bal["settings"]["occlusion_mode"], "exact")

        # RX 6650 XT 8 GB -> HIGH
        rec_high = windows_setup.recommend_settings({
            "cpu_cores": 8, "cpu_threads": 16,
            "primary_gpu": "AMD Radeon RX 6650 XT", "primary_vram_mb": 8192,
            "primary_is_discrete": True, "screen_w": 2560, "screen_h": 1440,
        })
        self.assertEqual(rec_high["tier"], "HIGH")
        self.assertEqual(rec_high["settings"]["res_scale"], 3)

        # RTX 4080 16 GB -> ULTRA
        rec_ultra = windows_setup.recommend_settings({
            "cpu_cores": 8, "cpu_threads": 16,
            "primary_gpu": "NVIDIA GeForce RTX 4080", "primary_vram_mb": 16384,
            "primary_is_discrete": True, "screen_w": 3840, "screen_h": 2160,
        })
        self.assertEqual(rec_ultra["tier"], "ULTRA")
        self.assertEqual(rec_ultra["settings"]["res_scale"], 4)

    def test_ini_roundtrip_preserves_comments_and_sections(self):
        ini = self.install / "bf2_recomp.ini"
        ini.write_text(
            "; User header comment\n"
            "[Graphics]\n"
            "res_scale=2\n"
            "\n"
            "[Controls]\n"
            "mouse_sens=1.75\n"
            "\n"
            "[Audio]\n"
            "volume=85\n"
            "\n"
            "[Network]\n"
            "player_name=Rex\n",
            encoding="utf-8",
        )
        windows_setup.save_ini_settings(ini, {
            "res_scale": 1,
            "fullscreen": 1,
            "window_width": 1600,
            "window_height": 900,
            "occlusion_mode": "conservative",
            "fps_limit": 60,
            "audio_buffer_count": 12,
            "audio_hrtf": 0,
        })
        text = ini.read_text(encoding="utf-8")
        self.assertIn("; User header comment", text)
        self.assertIn("mouse_sens=1.75", text)
        self.assertIn("player_name=Rex", text)
        self.assertIn("volume=85", text)

        loaded = windows_setup.load_ini_settings(ini)
        self.assertEqual(loaded["res_scale"], 1)
        self.assertEqual(loaded["fullscreen"], 1)
        self.assertEqual(loaded["window_width"], 1600)
        self.assertEqual(loaded["window_height"], 900)
        self.assertEqual(loaded["occlusion_mode"], "conservative")
        self.assertEqual(loaded["fps_limit"], 60)
        self.assertEqual(loaded["audio_buffer_count"], 12)
        self.assertEqual(loaded["audio_hrtf"], 0)

    def test_parse_version_and_is_newer(self):
        self.assertEqual(windows_setup.parse_version("v0.1.3"), ((0, 1, 3), 1, ""))
        self.assertEqual(windows_setup.parse_version("0.1.3-preview.2"), ((0, 1, 3), 0, "preview.2"))
        self.assertIsNone(windows_setup.parse_version("not-a-version"))

        self.assertTrue(windows_setup.is_newer_version("v0.1.4", "v0.1.3"))
        self.assertTrue(windows_setup.is_newer_version("v0.2.0", "v0.1.9"))
        self.assertTrue(windows_setup.is_newer_version("v1.0.0", "v0.9.9"))
        self.assertTrue(windows_setup.is_newer_version("v0.1.3", "v0.1.3-preview.1"))
        self.assertFalse(windows_setup.is_newer_version("v0.1.3", "v0.1.3"))
        self.assertFalse(windows_setup.is_newer_version("v0.1.2", "v0.1.3"))
        self.assertFalse(windows_setup.is_newer_version("invalid", "v0.1.3"))
        self.assertFalse(windows_setup.is_newer_version("v0.1.4-preview.1", "v0.1.4"))

    def test_parse_sha256sums(self):
        digest = "a" * 64
        other = "b" * 64
        text = (
            f"# comment line\n"
            f"{other}  other-file.zip\n"
            f"{digest}  BF2classicRecomp-v0.1.4-Windows-x64.zip\n"
            f"malformed line\n"
        )
        self.assertEqual(
            windows_setup.parse_sha256sums(text, "BF2classicRecomp-v0.1.4-Windows-x64.zip"),
            digest,
        )
        self.assertEqual(
            windows_setup.parse_sha256sums(text, "bf2classicrecomp-v0.1.4-windows-x64.zip"),
            digest,
        )
        self.assertIsNone(windows_setup.parse_sha256sums(text, "missing.zip"))

    def test_fetch_latest_release_filtering(self):
        class FakeResp:
            def __init__(self, payload):
                self._buf = io.BytesIO(json.dumps(payload).encode("utf-8"))

            def read(self):
                return self._buf.read()

            def __enter__(self):
                return self

            def __exit__(self, *args):
                return False

        newer_payload = {
            "tag_name": "v0.1.4",
            "name": "BF2classicRecomp v0.1.4",
            "draft": False,
            "prerelease": False,
            "html_url": "https://github.com/sageajnz-create/BF2classicRecomp/releases/tag/v0.1.4",
            "assets": [
                {
                    "name": "BF2classicRecomp-v0.1.4-Windows-x64.zip",
                    "browser_download_url": "https://github.com/sageajnz-create/BF2classicRecomp/releases/download/v0.1.4/BF2classicRecomp-v0.1.4-Windows-x64.zip",
                    "size": 1234,
                },
                {
                    "name": "SHA256SUMS",
                    "browser_download_url": "https://github.com/sageajnz-create/BF2classicRecomp/releases/download/v0.1.4/SHA256SUMS",
                    "size": 100,
                },
            ],
        }
        with patch.object(windows_setup, "_open_update_url", return_value=FakeResp(newer_payload)):
            rel = windows_setup.fetch_latest_release(current_version="v0.1.3")
        self.assertIsNotNone(rel)
        self.assertEqual(rel["tag"], "v0.1.4")
        self.assertEqual(rel["asset_name"], "BF2classicRecomp-v0.1.4-Windows-x64.zip")
        self.assertIsNotNone(rel["sha256sums_url"])

        # Same version -> None
        same_payload = dict(newer_payload, tag_name="v0.1.3")
        with patch.object(windows_setup, "_open_update_url", return_value=FakeResp(same_payload)):
            self.assertIsNone(windows_setup.fetch_latest_release(current_version="v0.1.3"))

        # Prerelease -> None
        pre_payload = dict(newer_payload, prerelease=True)
        with patch.object(windows_setup, "_open_update_url", return_value=FakeResp(pre_payload)):
            self.assertIsNone(windows_setup.fetch_latest_release(current_version="v0.1.3"))

        # Network error propagates so caller can handle gracefully
        with patch.object(windows_setup, "_open_update_url", side_effect=urllib.error.URLError("offline")):
            with self.assertRaises(urllib.error.URLError):
                windows_setup.fetch_latest_release(current_version="v0.1.3")

    def _make_fake_zip_bytes(self, entries):
        buf = io.BytesIO()
        with zipfile.ZipFile(buf, "w", compression=zipfile.ZIP_DEFLATED) as zf:
            for name, content in entries.items():
                zf.writestr(name, content)
        return buf.getvalue()

    def test_stage_update_verifies_sha256_and_preserves_user_files(self):
        zip_bytes = self._make_fake_zip_bytes({
            "Play Battlefront II.exe": b"new-launcher",
            "swbf2_recomp.exe": b"new-runtime",
            "licenses/test.txt": b"mit",
            "bf2_recomp.ini": b"should-be-skipped",
            "game_files/default.xbe": b"should-be-skipped",
            "bf2_shader_cache.bin": b"should-be-skipped",
            "saves/profile.sav": b"should-be-skipped",
            "auto-tune.txt": b"should-be-skipped",
        })
        digest = hashlib.sha256(zip_bytes).hexdigest()
        asset_name = "BF2classicRecomp-v0.1.4-Windows-x64.zip"
        sums_bytes = f"{digest}  {asset_name}\n".encode("utf-8")

        class FakeResp:
            def __init__(self, data):
                self._buf = io.BytesIO(data)
                self.headers = {"Content-Length": str(len(data))}

            def read(self, size=-1):
                return self._buf.read(size)

            def __enter__(self):
                return self

            def __exit__(self, *args):
                return False

        release = {
            "tag": "v0.1.4",
            "asset_name": asset_name,
            "asset_url": f"https://github.com/sageajnz-create/BF2classicRecomp/releases/download/v0.1.4/{asset_name}",
            "asset_size": len(zip_bytes),
            "sha256sums_url": "https://github.com/sageajnz-create/BF2classicRecomp/releases/download/v0.1.4/SHA256SUMS",
        }
        progress = []

        def fake_open(url, headers=None, timeout=None):
            if url.endswith("SHA256SUMS"):
                return FakeResp(sums_bytes)
            return FakeResp(zip_bytes)

        with patch.object(windows_setup, "_open_update_url", side_effect=fake_open):
            payload = windows_setup.stage_update(self.install, release, report=progress.append)

        self.assertTrue((payload / "Play Battlefront II.exe").is_file())
        self.assertTrue((payload / "swbf2_recomp.exe").is_file())
        self.assertTrue((payload / "licenses" / "test.txt").is_file())
        for protected in ("bf2_recomp.ini", "game_files", "bf2_shader_cache.bin", "saves", "auto-tune.txt"):
            self.assertFalse((payload / protected).exists(), f"{protected} should have been skipped")
        self.assertEqual(progress[-1], 1.0)

        # SHA-256 mismatch fails and cleans up staging directory
        bad_sums = f"{'0' * 64}  {asset_name}\n".encode("utf-8")

        def fake_open_bad(url, headers=None, timeout=None):
            if url.endswith("SHA256SUMS"):
                return FakeResp(bad_sums)
            return FakeResp(zip_bytes)

        with patch.object(windows_setup, "_open_update_url", side_effect=fake_open_bad):
            with self.assertRaisesRegex(windows_setup.SetupError, "checksum mismatch"):
                windows_setup.stage_update(self.install, release)
        self.assertFalse((self.install / windows_setup.UPDATE_STAGING_DIR).exists())

        # Zip-slip member path is rejected and cleans up staging directory
        slip_bytes = self._make_fake_zip_bytes({
            "Play Battlefront II.exe": b"new-launcher",
            "swbf2_recomp.exe": b"new-runtime",
            "../evil.txt": b"boom",
        })
        slip_release = dict(release, asset_size=len(slip_bytes), sha256sums_url=None)
        with patch.object(windows_setup, "_open_update_url", return_value=FakeResp(slip_bytes)):
            with self.assertRaises(windows_setup.SetupError):
                windows_setup.stage_update(self.install, slip_release)
        self.assertFalse((self.install / windows_setup.UPDATE_STAGING_DIR).exists())

    def test_cleanup_update_artifacts_and_script_generation(self):
        staging = self.install / windows_setup.UPDATE_STAGING_DIR / "payload"
        staging.mkdir(parents=True)
        (staging / "Play Battlefront II.exe").write_bytes(b"exe")
        script = self.install / windows_setup.UPDATE_SCRIPT_NAME
        script.write_text("stale", encoding="utf-8")

        windows_setup.cleanup_update_artifacts(self.install)
        self.assertFalse((self.install / windows_setup.UPDATE_STAGING_DIR).exists())
        self.assertFalse(script.exists())

        staging.mkdir(parents=True)
        with patch.object(windows_setup.subprocess, "Popen") as popen:
            created = windows_setup.launch_update_applier(
                self.install, staging, relaunch_args=["--quick-launch"],
            )
        popen.assert_called_once()
        self.assertEqual(created, self.install / windows_setup.UPDATE_SCRIPT_NAME)
        content = created.read_text(encoding="utf-8")
        self.assertIn("robocopy", content)
        self.assertIn("--quick-launch", content)
        self.assertIn("--no-update", content)
        self.assertIn("Play Battlefront II.exe", content)

    def test_prepare_flow_progress_and_wrong_input(self):
        # Fresh import from extracted folder emits progress lines and completes with 0.
        buf = io.StringIO()
        stale = self.install / ".disc-import-stale123"
        stale.mkdir()
        (stale / "partial.bin").write_bytes(b"leftover")
        rc = windows_setup.run_prepare(self.install, source=self.source, stream=buf)
        self.assertEqual(rc, 0)
        self.assertFalse(stale.exists())
        self.assertTrue(windows_setup.has_game_files(self.install / "game_files"))
        lines = buf.getvalue().splitlines()
        self.assertTrue(lines[0].startswith("progress 0.01 "))
        self.assertTrue(lines[-1].startswith("progress 1 "))

        # Re-run without --game (e.g. after Free Up Space) exits 0 with Already set up.
        buf2 = io.StringIO()
        rc2 = windows_setup.run_prepare(self.install, source=None, stream=buf2)
        self.assertEqual(rc2, 0)
        lines2 = buf2.getvalue().splitlines()
        self.assertEqual(lines2[-1], "progress 1 Already set up")

        # Missing game_files and no --game emits wrong-input game.
        empty_install = self.root / "empty_install"
        empty_install.mkdir()
        buf3 = io.StringIO()
        rc3 = windows_setup.run_prepare(empty_install, source=None, stream=buf3)
        self.assertEqual(rc3, 1)
        self.assertTrue(buf3.getvalue().startswith("progress 0.01 "))
        self.assertIn("\nwrong-input game ", buf3.getvalue())

        # Invalid source emits wrong-input game.
        bad_source = self.root / "bad_disc"
        bad_source.mkdir()
        (bad_source / "default.xbe").write_bytes(_make_synthetic_xbe(title_id=0x4D530004))
        for name in ("Data", "media"):
            (bad_source / name).mkdir()
        buf4 = io.StringIO()
        rc4 = windows_setup.run_prepare(empty_install, source=bad_source, stream=buf4)
        self.assertEqual(rc4, 1)
        self.assertIn("\nwrong-input game ", buf4.getvalue())
        self.assertIn("4C41001A", buf4.getvalue())

    def test_recomplauncher_env_disables_registry_writes(self):
        hw = {"has_hybrid_gpu": True}
        with patch.dict("os.environ", {"RECOMPLAUNCHER": "1"}):
            self.assertTrue(windows_setup._is_recomplauncher())
            self.assertFalse(windows_setup.ensure_high_perf_gpu_preference(self.install, hw))

    def test_recomplauncher_manifest_easy_setup_contract(self):
        manifest_path = Path(__file__).resolve().parents[1] / "recomplauncher.json"
        data = json.loads(manifest_path.read_text(encoding="utf-8"))
        self.assertEqual(data["format"], 1)
        self.assertEqual(data["repo"], "sageajnz-create/BF2classicRecomp")
        self.assertIn("Play Battlefront II.exe", data["start"]["program"])
        self.assertEqual(len(data["inputs"]), 1)
        game_in = data["inputs"][0]
        self.assertEqual(game_in["id"], "game")
        self.assertEqual(game_in["role"], "game")
        self.assertEqual(game_in["check"]["file"], "default.xbe")
        self.assertEqual(game_in["check"]["xdvdfs"], "default.xbe")
        prep = data["prepare"]
        self.assertEqual(prep["program"], ["Play Battlefront II.exe", "swbf2_recomp"])
        self.assertIn("--game={input:game}", prep["args"])
        self.assertIn("--prepare", prep["args"])
        self.assertTrue(prep["keeps_copy"])
        self.assertEqual(prep["done"], ["{install}/game_files/default.xbe"])
        self.assertEqual(data["folders"]["game"], [{"path": "{install}/game_files"}])
