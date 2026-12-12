#!/usr/bin/env python3
"""Unit tests for tests/shot_diff.py."""

from pathlib import Path
import tempfile

from PIL import Image

import shot_diff


def run_tests() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        base = Image.new("RGBA", (10, 10), (100, 110, 120, 255))
        base_path = root / "base.png"
        base.save(base_path)

        # 1. Exact match passes in strict mode.
        ok, st = shot_diff.compare_files(base_path, base_path)
        assert ok and st.diff_pixels == 0 and st.max_channel_diff == 0 and st.mean_abs == 0.0

        # 2. Alpha-only change passes in RGB mode and fails with include_alpha.
        alpha_only = base.copy()
        alpha_only.putpixel((0, 0), (100, 110, 120, 128))
        alpha_path = root / "alpha.png"
        alpha_only.save(alpha_path)
        ok, st = shot_diff.compare_files(base_path, alpha_path)
        assert ok and st.diff_pixels == 0
        ok, st = shot_diff.compare_files(base_path, alpha_path, shot_diff.Tolerance(include_alpha=True))
        assert not ok and st.diff_pixels == 1 and st.max_channel_diff == 127

        # 3. Single RGB pixel delta=3 fails exact, passes with channel_tol=3 or max_diff_percent=1.0.
        one_px = base.copy()
        one_px.putpixel((5, 5), (103, 110, 120, 255))
        one_path = root / "one.png"
        one_px.save(one_path)
        ok, st = shot_diff.compare_files(base_path, one_path)
        assert not ok and st.diff_pixels == 1 and st.max_channel_diff == 3
        ok, st = shot_diff.compare_files(base_path, one_path, shot_diff.Tolerance(channel_tol=3))
        assert ok and st.diff_pixels == 0 and st.max_channel_diff == 3
        ok, st = shot_diff.compare_files(base_path, one_path, shot_diff.Tolerance(channel_tol=0, max_diff_percent=1.0))
        assert ok and st.diff_pixels == 1 and st.diff_percent == 1.0

        # 4. Uniform tint shift of +2 on every pixel is caught by max_mean_shift even if channel_tol=2.
        tinted = Image.new("RGBA", (10, 10), (102, 110, 120, 255))
        tint_path = root / "tint.png"
        tinted.save(tint_path)
        ok, st = shot_diff.compare_files(
            base_path, tint_path, shot_diff.Tolerance(channel_tol=2, max_mean_shift=1.0)
        )
        assert not ok and st.diff_pixels == 0 and st.max_mean_shift == 2.0
        ok, st = shot_diff.compare_files(
            base_path, tint_path, shot_diff.Tolerance(channel_tol=2, max_mean_shift=2.0)
        )
        assert ok

        # 5. Sub-region box ignores changes outside the box and catches changes inside.
        ok, _ = shot_diff.compare_files(base_path, one_path, box=(0, 0, 5, 5))
        assert ok
        ok, st = shot_diff.compare_files(base_path, one_path, box=(5, 5, 10, 10))
        assert not ok and st.diff_pixels == 1

        # 6. CLI exit codes: 0 pass, 1 fail, 2 dimension mismatch.
        diff_png = root / "out" / "diff.png"
        assert shot_diff.main([str(base_path), str(base_path)]) == 0
        assert shot_diff.main(["--diff-out", str(diff_png), str(base_path), str(one_path)]) == 1
        assert diff_png.is_file()
        assert shot_diff.main(["--channel-tol", "3", str(base_path), str(one_path)]) == 0

        small_path = root / "small.png"
        Image.new("RGBA", (4, 4), (0, 0, 0, 255)).save(small_path)
        assert shot_diff.main([str(base_path), str(small_path)]) == 2

    print("shot_diff_test: ok")


if __name__ == "__main__":
    run_tests()
