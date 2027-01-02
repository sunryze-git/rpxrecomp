"""Check that each repository lint finds its mistake, and nothing in the same file without it."""

import contextlib
import io
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

import own_git  # noqa: F401

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO / "scripts"))
import lint_repo

KEY = "-----BEGIN " + "RSA PRIVATE KEY-----\n"


class Lints(unittest.TestCase):
    def lint(self, files):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            for name, text in files.items():
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                (root / name).write_bytes(text if isinstance(text, bytes) else text.encode())
            subprocess.run(["git", "init", "-q", root], check=True)
            subprocess.run(["git", "-C", root, "add", "-Af"], check=True)
            output = io.StringIO()
            with contextlib.redirect_stderr(output):
                failed = lint_repo.main(root)
            self.assertEqual(failed, bool(output.getvalue()))
            return output.getvalue()

    def test_mistakes(self):
        for files, problem in [
            ({"a.qml": "Item {} \n"}, "a.qml:1: trailing whitespace"),
            ({"a.sh": "<<<<<<< HEAD\n"}, "a.sh:1: leftover conflict marker"),
            ({"-a.txt": "text \n"}, "-a.txt:1: trailing whitespace"),
            ({"tests/otp.bin": "text"}, "tests/otp.bin: File"),
            ({"tests/game.RPX": "text"}, "tests/game.RPX: File"),
            ({"bundles/a.txt": "text"}, "bundles/a.txt: Path"),
            ({"docs/shot.png": b"\x89PNG\0\0"}, "docs/shot.png: new binary file"),
            ({"a.txt": KEY}, "a.txt: holds a private key"),
            ({"src/a.rs": "fn a() {\n    unreachable!()\n}\n"}, "src/a.rs:2: unreachable!() gives no reason"),
            ({"src/a.rs": "fn a() {\n    panic! { };\n}\n"}, "src/a.rs:2: panic!() gives no reason"),
            ({"docs/a.md": "[b](b.md)\n"}, "docs/a.md: no such file: b.md"),
            ({"a.md": '<img src="b.svg">\n'}, "a.md: no such file: b.svg"),
            ({"a.md": "[b]\n\n[b]: b.md\n"}, "a.md: no such file: b.md"),
            ({"a.md": "# One\n[b](#two)\n"}, "a.md: no such heading: #two"),
            ({"docs/a.md": "[b](/b.md)\n"}, "docs/a.md: no such file: /b.md"),
            ({"a.md": "[b](<b c.md>)\n"}, "a.md: no such file: b c.md"),
            ({"a.md": '[b](#c)\n```\n<a id="c">\n```\n'}, "a.md: no such heading: #c"),
            ({"a.md": "[b](b.md#two)\n", "b.md": "```sh\n# Two\n```\n"}, "a.md: no such heading: b.md#two"),
        ]:
            with self.subTest(problem):
                found = self.lint(files)
                self.assertTrue(found.startswith(problem), found)
                # Git also quotes the line.
                self.assertEqual(len([line for line in found.splitlines() if line[0] != "+"]), 1, found)

    def test_allowed(self):
        self.assertEqual(
            self.lint(
                {
                    "docs/discord/cafe.png": b"\x89PNG\0\0",
                    "src/a.rs": 'unreachable!("why"); panic!("{x}");\n// Not panic!().\n',
                    "a.md": "# `One` & [two](b.md)!\n# Same\n# Same\n"
                    "[1](#one--two) [2](#same-1) [3](b.md#here) [4](src/) [5](https://a.b/c#d) `[6](no.md)`\n"
                    "```\n[7](no.md)\n```\n",
                    "b.md": '<a id="here"></a>\n',
                    "docs/c.md": "Two words\n---\n[1](#two-words) [2](/b.md?plain=1#here) [3](<d e.md>) [4](f(g).md)\n",
                    "docs/d e.md": "",
                    "docs/f(g).md": "",
                }
            ),
            "",
        )


if __name__ == "__main__":
    unittest.main()
