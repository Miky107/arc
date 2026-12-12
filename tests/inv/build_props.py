"""Build-machine regressions. Run from the repository root with the builder's Pillow."""
import contextlib
import hashlib
import io
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path("build/reference").resolve()))
import arctl_build as ab


class Build(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.bin = self.root / "out/bin"
        self.bin.mkdir(parents=True)
        for name in ("arc-panel", "arc-bake", "arc-lights"):
            (self.bin / name).touch()
        self.enterContext(patch.object(ab, "BIN", self.bin))
        self.enterContext(patch.object(ab, "INPUTS", set()))

    def test_paths(self):
        child = self.root / "child"
        child.mkdir()
        (self.root / "theme.toml").write_text('[panel.fonts.a]\nfile="old.ttf"\n')
        theme = child / "theme.toml"
        theme.write_text('extends="../theme.toml"\n[panel.fonts.b]\nfile="new.ttf"\n'
                         '[[panel.regions]]\nsource="clip.mkv"\n')
        (self.root / "old.ttf").touch()
        (child / "new.ttf").touch()
        t, base = ab.load_theme(theme)
        panel = ab.resolve_vars(t)["panel"]
        with patch.object(ab.ImageFont, "truetype"):
            for font in panel["fonts"].values():
                font["size"] = 12
            ab.fonts_of(panel, base)
        self.assertEqual((base / panel["regions"][0]["source"]).resolve(), child / "clip.mkv")

    def test_off_limits(self):
        with self.assertRaises(ab.ThemeError):
            ab.build_lights({"lights": {"kind": "off", "zones": 9}}, self.root / "lights", self.root)

    def build(self, name):
        folder = self.root / name
        folder.mkdir()
        (folder / "theme.toml").write_text('[panel]\nkind="off"\n[lights]\nkind="off"\n')
        with contextlib.redirect_stdout(io.StringIO()):
            ab.main([str(folder), "--out", str(self.root / "profiles"), "--cache", str(self.root)])

    def test_name(self):
        with self.assertRaises(ab.ThemeError):
            self.build("blue+gold")

    def test_strip_removed(self):
        preview = self.root / "profiles/.previews/blue.strip.jpg"
        preview.parent.mkdir(parents=True)
        preview.touch()
        self.build("blue")
        self.assertFalse(preview.exists())

    def test_deleted_asset(self):
        old = self.root / "old.ttf"
        old.touch()
        ab.used(old)
        self.build("blue")
        old.unlink()
        rule = self.root / "profiles/.blue.d"
        target = self.root / "profiles/blue/manifest.json"
        result = subprocess.check_output(["make", "-f", "-", str(target), f"THEMES={self.root}"], text=True,
                                         input=f"include {rule}\n{target}:\n\t@echo rebuilt\n")
        self.assertIn("rebuilt", result)

    def test_switched_collection(self):
        # The other collection's theme can be older than the existing output.
        other = self.root / "other/blue"
        other.mkdir(parents=True)
        (other / "theme.toml").touch()
        self.build("blue")
        rule = self.root / "profiles/.blue.d"
        target = self.root / "profiles/blue/manifest.json"
        for folder, expected in ((self.root, False), (other.parent, True)):
            result = subprocess.check_output(["make", "-f", "-", str(target), f"THEMES={folder}"], text=True,
                                             input=f"include {rule}\n{target}:\n\t@echo rebuilt\n")
            self.assertEqual("rebuilt" in result, expected)

    def test_partial_bin(self):
        shutil.copy("Makefile", self.root)
        for src in ("lights/arc-lights.c", "tools/arc-swap.c"):
            (self.root / src).parent.mkdir()
            (self.root / src).touch()
        (self.bin / "arc-swap").touch()
        (self.bin / "arc-panel").touch()
        (self.bin / "arc-bake").unlink()
        (self.root / "arctl").write_text("#!/bin/sh\ntouch out/bin/arc-bake\n")
        (self.root / "arctl").chmod(0o755)
        subprocess.run(["make", "bin"], cwd=self.root, check=True)
        self.assertTrue((self.bin / "arc-bake").exists())

    def test_deploy_selection(self):
        # Use Make's real deploy recipe, with a current manifest and a stale sibling.
        for name in ("active", "stale"):
            (self.root / "profiles" / name).mkdir(parents=True)
        for src in ("tools/arc-swap.c", "native/src/main.rs", "lights/arc-lights.c", "themes/active/theme.toml"):
            path = self.root / src
            path.parent.mkdir(parents=True, exist_ok=True)
            path.touch()
        for name in ("arc-panel", "arc-lights", "arc-bake", "arc-swap", "arc-boot", "arc-compile"):
            (self.bin / name).touch()
        (self.root / "profiles/active/manifest.json").touch()
        for src in ("Makefile", "arctl"):
            shutil.copy(src, self.root)
        for tool in ("ssh", "rsync"):
            stub = self.bin / tool
            stub.write_text('#!/bin/sh\necho "$*" >> calls\n')
            stub.chmod(0o755)
        subprocess.run(["make", "deploy", "THEMES=themes", "OUT=profiles", "HOST=test.invalid"],
                       cwd=self.root, check=True, env=dict(os.environ, PATH=f"{self.bin}:" + os.environ["PATH"]))
        calls = (self.root / "calls").read_text()
        self.assertNotIn("stale", calls)
        self.assertIn("arc-swap .active.new active", calls)

    def video(self):
        return ab.bake_video(dict(source="clip", width=16, x=0, start=0, duration=1, filter="null"),
                             0, 12, 85, self.root, self.root, dict(landscape=[16, 16], rotation=90), 0)

    def test_empty_clip(self):
        (self.root / "clip").touch()
        with patch.object(ab.subprocess, "run"), self.assertRaises(ab.ThemeError):
            self.video()

    def test_changed_clip(self):
        def frames(cmd, **kw):
            ab.Image.new("RGB", (16, 16)).save(Path(cmd[-1]).parent / "00001.jpg")

        def bake(cmd, inputs, outputs, dest):
            dest.mkdir()
            (dest / "strips.bin").touch()
            return "{}"

        paths = []
        with patch.object(ab.subprocess, "run", frames), patch.object(ab, "docker", bake):
            for data in (b"A", b"B"):
                (self.root / "clip").write_bytes(data)
                paths.append(self.video())
        self.assertNotEqual(*paths)

    def test_download_overlap(self):
        spec = dict(url="https://example.org/clip", sha256=hashlib.sha256(b"A").hexdigest())

        class Download(io.BytesIO):
            def read(stream, size):
                if not stream.tell():
                    with patch.object(ab.urllib.request, "urlopen", return_value=io.BytesIO(b"A")):
                        ab.fetch(spec, self.root)
                return super().read(size)

        with patch.object(ab.urllib.request, "urlopen", return_value=Download(b"A")):
            self.assertEqual(ab.fetch(spec, self.root).read_bytes(), b"A")

    def test_preview_overlap(self):
        (self.root / "panel.bin").write_bytes(bytes(32))

        def render(cmd, inputs, outputs, dest):
            dest.mkdir(exist_ok=True, parents=True)
            (dest / "once.jpg").write_bytes(b"preview")
            return '{"ok": true}\n{"bytes": 7}'

        def nested(*args):
            result = render(*args)
            with patch.object(ab, "docker", render):
                ab.check_panel(self.root, self.root / "b.jpg")
            return result

        with patch.object(ab, "docker", nested):
            ab.check_panel(self.root, self.root / "a.jpg")


if __name__ == "__main__":
    unittest.main()
