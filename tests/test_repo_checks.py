"""Executable repo hygiene & cross-file parity checks (docs, skills, completions, C tables)."""

import importlib.util
import json
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent


class TestRepoChecks(unittest.TestCase):
    def test_markdown_local_links_resolve(self) -> None:
        md_files = [
            REPO_ROOT / "README.md",
            REPO_ROOT / "packaging" / "README.md",
            *(REPO_ROOT / "docs").glob("*.md"),
            *(REPO_ROOT / "examples" / "skills").glob("**/SKILL.md"),
        ]
        link_re = re.compile(r"!?\[[^\]]*\]\(([^)]+)\)")
        broken = []
        for md in md_files:
            text = md.read_text(encoding="utf-8")
            # Strip fenced code blocks before checking links
            cleaned = re.sub(r"```.*?```", "", text, flags=re.DOTALL)
            for match in link_re.finditer(cleaned):
                target = match.group(1).strip()
                if (
                    not target
                    or target.startswith(("#", "http://", "https://", "mailto:", "markee://"))
                    or "<" in target
                ):
                    continue
                path_part = target.split("#", 1)[0].split("?", 1)[0]
                if not path_part:
                    continue
                resolved = (md.parent / path_part).resolve()
                if not resolved.exists():
                    broken.append(f"{md.relative_to(REPO_ROOT)} -> {target}")
        self.assertEqual(broken, [], f"Broken relative markdown links: {broken}")

    def test_skill_states_match_c_icons_and_sounds(self) -> None:
        script = REPO_ROOT / "examples" / "skills" / "markee-status" / "scripts" / "update_status.py"
        spec = importlib.util.spec_from_file_location("update_status_check", script)
        assert spec and spec.loader
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)

        draw_c = (REPO_ROOT / "src" / "draw.c").read_text(encoding="utf-8")
        icon_block = re.search(r"BUILTIN_ICONS\[\]\s*=\s*\{(.*?)\};", draw_c, flags=re.DOTALL)
        assert icon_block, "Could not locate BUILTIN_ICONS in src/draw.c"
        c_icons = set(re.findall(r'\{"([a-z0-9_-]+)"\s*,', icon_block.group(1)))

        audio_c = (REPO_ROOT / "src" / "audio.c").read_text(encoding="utf-8")
        c_sounds = set(re.findall(r'\{\d+,\s*"([a-z0-9_-]+)"\s*,', audio_c))

        for state, (icon, _color, sound) in mod.STATES.items():
            self.assertIn(icon, c_icons, f"State {state!r} icon {icon!r} missing from src/draw.c")
            if sound is not None:
                self.assertIn(sound, c_sounds, f"State {state!r} sound {sound!r} missing from src/audio.c")

    def test_completions_match_renderer_shapes_and_cases(self) -> None:
        renderer_c = (REPO_ROOT / "src" / "renderer.c").read_text(encoding="utf-8")
        shape_block = re.search(r"PIXEL_SHAPE_NAMES\[.*?\]\s*=\s*\{(.*?)\};", renderer_c, flags=re.DOTALL)
        assert shape_block, "Could not locate PIXEL_SHAPE_NAMES in src/renderer.c"
        shapes = set(re.findall(r'=\s*"([a-z0-9_-]+)"', shape_block.group(1)))
        self.assertTrue(shapes, "Expected non-empty pixel shapes list")

        cases = {"white", "charcoal", "orange", "retro"}
        comp_files = [
            REPO_ROOT / "completions" / "markee.bash",
            REPO_ROOT / "completions" / "_markee",
            REPO_ROOT / "completions" / "markee.fish",
        ]
        for cf in comp_files:
            content = cf.read_text(encoding="utf-8")
            for shape in shapes:
                self.assertIn(shape, content, f"Pixel shape {shape!r} missing from {cf.name}")
            for case in cases:
                self.assertIn(case, content, f"Case theme {case!r} missing from {cf.name}")

    def test_skill_frontmatter_and_scripts(self) -> None:
        skills_dir = REPO_ROOT / "examples" / "skills"
        for skill_md in skills_dir.glob("*/SKILL.md"):
            text = skill_md.read_text(encoding="utf-8")
            self.assertTrue(text.startswith("---\n"), f"{skill_md} missing YAML frontmatter")
            fm_end = text.find("\n---\n", 4)
            self.assertGreater(fm_end, 0, f"{skill_md} unterminated YAML frontmatter")
            fm = text[4:fm_end]
            self.assertRegex(fm, r"(?m)^name:\s+\S+")
            self.assertRegex(fm, r"(?m)^description:\s+\S+")
            scripts_dir = skill_md.parent / "scripts"
            if scripts_dir.is_dir():
                for py in scripts_dir.glob("*.py"):
                    proc = subprocess.run(
                        [sys.executable, str(py), "--help"],
                        capture_output=True,
                        text=True,
                        check=False,
                    )
                    self.assertEqual(proc.returncode, 0, f"{py} --help failed: {proc.stderr}")

    def test_webui_routes_dom_and_js(self) -> None:
        webui_c = (REPO_ROOT / "src" / "webui.c").read_text(encoding="utf-8")
        parts_match = re.search(
            r"WEBUI_PARTS\[\]\s*=\s*\{(.*?)\n\};", webui_c, flags=re.DOTALL
        )
        assert parts_match, "Could not locate WEBUI_PARTS in src/webui.c"

        # Concatenate all C string literals inside WEBUI_PARTS[]
        literals = re.findall(r'"((?:[^"\\]|\\.)*)"', parts_match.group(1))
        self.assertTrue(literals, "Expected C string literals in WEBUI_PARTS")
        html_doc = "".join(
            bytes(lit, "utf-8").decode("unicode_escape") for lit in literals
        )

        # 1. Default #drawJson textarea must be valid JSON
        ta = re.search(
            r"<textarea id='drawJson'>(.*?)</textarea>", html_doc, flags=re.DOTALL
        )
        assert ta, "Missing #drawJson textarea in src/webui.c"
        ops = json.loads(ta.group(1))
        self.assertIsInstance(ops, list)
        self.assertTrue(ops)

        # 2. Every document.getElementById('...') must match an id='...' in the HTML
        dom_ids = set(re.findall(r"\bid='([^']+)'", html_doc))
        used_ids = set(re.findall(r"getElementById\('([^']+)'\)", html_doc))
        self.assertTrue(used_ids, "Expected getElementById calls in webui.c")
        self.assertEqual(
            used_ids - dom_ids,
            set(),
            f"webui.c references missing DOM ids: {used_ids - dom_ids}",
        )

        # 3. Every API path called via fetch/req/post must exist in KNOWN_ROUTES[] in src/server.c
        server_c = (REPO_ROOT / "src" / "server.c").read_text(encoding="utf-8")
        routes_match = re.search(
            r"KNOWN_ROUTES\[\]\s*=\s*\{(.*?)\n\};", server_c, flags=re.DOTALL
        )
        assert routes_match, "Could not locate KNOWN_ROUTES in src/server.c"
        known_routes = set(re.findall(r'\{"(/[^"]+)"\s*,', routes_match.group(1)))

        call_paths: set[str] = set()
        for pat in (
            r"fetch\('(/[^'?]+)",
            r"post\((?:['\"])(/[^'\"?]+)",
            r"req\([^,]+,\s*(?:['\"])(/[^'\"?]+)",
            r"`(/[^`?$]+)",
        ):
            call_paths.update(re.findall(pat, html_doc))
        self.assertTrue(call_paths, "Expected API calls in webui.c")

        missing_routes = []
        for path in sorted(call_paths):
            # /alert/<name> is handled dynamically via alert_path_segment()
            if path.startswith("/alert/"):
                if "/alert" not in known_routes:
                    missing_routes.append(path)
            elif path not in known_routes:
                missing_routes.append(path)
        self.assertEqual(
            missing_routes,
            [],
            f"webui.c calls unknown server routes: {missing_routes}",
        )

        # 4. Syntax-check inline <script> with node --check when available
        script_match = re.search(
            r"<script>(.*?)</script>", html_doc, flags=re.DOTALL
        )
        assert script_match, "Missing <script> block in src/webui.c"
        node = shutil.which("node")
        if node:
            with tempfile.NamedTemporaryFile("w", suffix=".js", encoding="utf-8", delete=True) as tf:
                tf.write(script_match.group(1))
                tf.flush()
                proc = subprocess.run(
                    [node, "--check", tf.name],
                    capture_output=True,
                    text=True,
                    check=False,
                )
                self.assertEqual(proc.returncode, 0, f"webui.c JS syntax error:\n{proc.stderr}")


if __name__ == "__main__":
    unittest.main()
