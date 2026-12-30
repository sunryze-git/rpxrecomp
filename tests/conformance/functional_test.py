import struct
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace

from functional import Policy, stride_choices
from functional_gate import HARDWARE_CONFIGS, gate, needs_review
from latte import Binding, Sampler, f32, sampler_words


class FunctionalPolicyTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name)
        (root / "ledger.csv").write_text(
            "id,suite,index,name,finding\n7,variable,2,case,Variable on GX2\n8,context,3,case,Suite context\n"
        )
        (root / "variable-words.csv").write_text("id,word_index\n7,1\n")
        self.policy = Policy(root)

    def test_strict_default(self):
        def score(value, notes=(), status=0, name="ordinary", index=0):
            return self.policy.score(
                name,
                index,
                {},
                {"name": "case"},
                {},
                dict(status=0, words=[0]),
                dict(status=status, words=[value]),
                notes,
            )

        self.assertEqual(score(0), "Exact match")
        self.assertEqual(score(0x80000000), "Mismatch")
        self.assertEqual(score(0, ["unsupported"]), "Review")
        self.assertEqual(score(0, status=3), "Blocked")
        self.assertEqual(score(0, name="context", index=3), "Review")

    def alu(self, x, y, op="ADD", suite="alu", notes=(), status=0, **meta):
        meta = {"int_result": False} | meta
        return self.policy.score(
            suite, 0, {}, dict(name=op), meta, dict(status=0, words=[x]), dict(status=status, words=[y]), notes
        )

    def test_float_classes_and_sign(self):
        self.assertEqual(self.alu(0, 0), "Exact match")
        for x, y in [(0x7FC01234, 0xFF800001), (0, 0x80000000), (0x807FFFFF, 0), (0, 0x007FFFFF)]:
            self.assertEqual(self.alu(x, y), "Equivalent")
        for x, y in [
            (0x7FC00000, 0),
            (0x7F800000, 0x7F800001),
            (0x7F7FFFFF, 0x7F800000),
            (0x7F800000, 0xFF800000),
            (0, 0x00800000),
            (f32(-1), f32(1)),
        ]:
            self.assertEqual(self.alu(x, y), "Mismatch")
        self.assertEqual(self.alu(0, 0x80000000, "MOV srcmod"), "Mismatch")
        self.assertEqual(self.alu(f32(1), f32(1) + 1, "IDENTITY f32"), "Mismatch")
        self.assertEqual(self.alu(f32(-1e-8), f32(1e-8), "SIN"), "Mismatch")

    def test_float_bounds_and_diagnostics(self):
        one = f32(1)
        for op in ("ADD", "MUL_IEEE srcmod", "MULADD", "DOT4", "INT_TO_FLT"):
            self.assertEqual(self.alu(one, one + 2, op, "holdout_alu"), "Equivalent")
            self.assertEqual(self.alu(one, one + 3, op), "Mismatch")
        self.assertEqual(self.alu(one, one + 8, "RECIP_IEEE"), "Equivalent")
        self.assertEqual(self.alu(one, one + 9, "RECIP_IEEE"), "Mismatch")
        self.assertEqual(self.alu(0, f32(2**-20), "SIN"), "Equivalent")
        self.assertEqual(self.alu(0, f32(2**-19), "SIN"), "Mismatch")
        self.assertEqual(self.alu(one, one + 1, notes=["diagnostic"]), "Review")
        self.assertEqual(self.alu(one, one + 1, timing=True), "Review")
        self.assertEqual(self.alu(one, one + 1, status=1), "Blocked")
        for op in ("AND_INT", "PRED_SETGT", "KILLGT", "MOVA", "CNDE_INT", "SETGT_DX10", "UNKNOWN"):
            self.assertEqual(self.alu(0, 1, op), "Mismatch")
        self.assertEqual(self.alu(0, 1, int_result=True), "Mismatch")

    def test_mixed_lanes(self):
        for name, suite, meta, lane in [
            ("MUL_LIT", "holdout_alu_gaps", dict(kind="gap", int_result=True), 2),
            ("CUBE", "alu", dict(kind="reduction", int_result=False), 3),
        ]:
            ref = dict(status=0, words=[f32(1)] * 4)
            got = dict(status=0, words=[f32(1) + 1] + [f32(1)] * 3)
            self.assertEqual(self.policy.score(suite, 0, {}, dict(name=name), meta, ref, got, []), "Equivalent")
            got["words"][lane] += 1
            self.assertEqual(self.policy.score(suite, 0, {}, dict(name=name), meta, ref, got, []), "Mismatch")

    def texture(self, ref, got, fmt=1, op="LD", suite="tex_format", result="float", **sampler):
        case = dict(name="test", bindings=[Binding(2, 0)], samplers=[Sampler(2, sampler_words(**sampler))])
        data = dict(textures=[SimpleNamespace(fmt=fmt)])
        return self.policy.score(
            suite, 0, data, case, dict(result=result, op=op), dict(status=0, words=ref), dict(status=0, words=got), []
        )

    def test_point_decode_and_integer_results(self):
        one = f32(1)
        self.assertEqual(self.texture([one], [one + 2], 0x80E), "Equivalent")
        self.assertEqual(self.texture([one], [one + 3], 0x80E, "SAMPLE_LZ"), "Mismatch")
        self.assertEqual(self.texture([0x7FC12345, 1], [0xFF800001, 0], 0x80E), "Equivalent")
        self.assertEqual(self.texture([0], [0x7FC12345], 0x80E), "Mismatch")
        self.assertEqual(self.texture([0x7F800000], [0xFF800000]), "Mismatch")
        for fmt in (1, 0x08, 0x19, 0x1F):
            self.assertEqual(self.texture([0], [f32(1 / 512)], fmt, "SAMPLE_LZ"), "Equivalent")
            self.assertEqual(self.texture([0], [f32(1 / 512) + 1], fmt, mag=1), "Mismatch")
        for fmt in (0x31, 0x41A):
            self.assertEqual(self.texture([0], [f32(1 / 128)], fmt), "Equivalent")
            self.assertEqual(self.texture([0], [f32(1 / 128) + 1], fmt), "Mismatch")
        self.assertEqual(self.texture([0], [1], 0x101), "Mismatch")
        self.assertEqual(self.texture([0], [1], result="uint"), "Mismatch")

    def test_filtered_every_channel_and_border(self):
        for op, sampler in [
            ("SAMPLE_L", dict(mip=2)),
            ("SAMPLE", dict(aniso=1)),
            ("SAMPLE_C_LZ", {}),
            ("SAMPLE_LZ", dict(mag=1)),
        ]:

            def score(ref, got, fmt=0x1A):
                return self.texture(ref, got, fmt, op, "holdout_tex_address", **sampler)

            ref = [0, f32(0.25), f32(0.5), f32(1)] * 1024
            got = [f32(1 / 256), *ref[1:]]
            self.assertEqual(score(ref, got), "Equivalent")
            got[-1] = f32(0.996)
            self.assertEqual(score(ref, got), "Mismatch")
            got[-1] = 0
            self.assertEqual(score(ref, got), "Mismatch")
            self.assertEqual(score(ref, ref[1:] + ref[:1]), "Mismatch")
            self.assertEqual(score([0], [f32(1 / 64)], 0x08), "Equivalent")
            self.assertEqual(score([0], [f32(1 / 62)], 0x08), "Mismatch")
            self.assertEqual(score([0], [f32(1 / 64)], 0x19), "Mismatch")

    def test_attachment_channels_padding_and_discrete_suites(self):
        def score(x, y, fmt=0x1A, suite="packed_export", depth=0):
            def output(words):
                return dict(status=0, target=words, readback=b"")

            meta = dict(target_format=fmt, regions=[("target", 32)], samples=1, depth_format=depth)
            return self.policy.score(suite, 0, {}, dict(name="test", readbacks=[]), meta, output(x), output(y), [])

        self.assertEqual(score([0x7F7F7F7F], [0x807E807E]), "Equivalent")
        self.assertEqual(score([0x00FF], [0x0100]), "Mismatch")
        self.assertEqual(score([0], [2]), "Mismatch")
        self.assertEqual(score([0, 0], [0, 1]), "Mismatch")
        self.assertEqual(score([0, 1], [0, 2], 0x1F), "Equivalent")
        self.assertEqual(score([0], [1 << 10], 0x19), "Equivalent")
        self.assertEqual(score([0], [1 << 10], 0x1B), "Mismatch")
        self.assertEqual(score([0], [1], 0x21A), "Mismatch")
        self.assertEqual(score([0], [1], depth=17), "Mismatch")
        for suite in ("blend", "float_export"):
            self.assertEqual(score([f32(1)], [f32(1) + 1], 0x823, suite), "Equivalent")
        for suite in ("raster_alpha", "depth", "stencil", "raster_edges", "vtx_index", "msaa"):
            self.assertEqual(score([0], [1], suite=suite), "Mismatch")

    def test_variable_keeps_other_words_strict(self):
        def score(a, b):
            def output(x, y):
                return dict(status=0, target=[], readback=struct.pack("<2I", x, y))

            return self.policy.score(
                "variable",
                2,
                {},
                dict(name="case", readbacks=[(0, 0, 8)]),
                dict(regions=[("buffer", "bytes")]),
                output(0, 0),
                output(a, b),
                [],
            )

        self.assertEqual(score(0, 1), "Review")
        self.assertEqual(score(1, 1), "Mismatch")
        choices = stride_choices(struct.pack(">64I", *range(64)), 3)
        self.assertEqual(choices[3], {0, 1})
        self.assertEqual(choices[52], {63})

    def test_gate_hardware_and_diagnostic_scope(self):
        row = dict(
            state="improved",
            lost_samples=0,
            changed_misses=0,
            new_notes=0,
            before="Mismatch",
            after="Equivalent",
            config="radv_direct",
            suite="alu",
            index=0,
        )
        self.assertFalse(needs_review(row))
        self.assertFalse(needs_review(row | dict(before="Exact match", state="regressed", lost_samples=1)))
        for change in (
            dict(before="Exact match", after="Review"),
            dict(lost_samples=1, after="Mismatch"),
            dict(changed_misses=1, after="Mismatch"),
            dict(new_notes=1),
            dict(state="status changed"),
        ):
            self.assertTrue(needs_review(row | change))
        self.assertEqual(len(HARDWARE_CONFIGS), 3)
        diagnostic = row | dict(config="lavapipe_direct", after="Blocked", state="status changed")
        self.assertEqual(gate([row, diagnostic]), 0)
        self.assertEqual(gate([diagnostic]), 1)
        self.assertEqual(gate([row, diagnostic | dict(config="turnip_shaderc")]), 1)


if __name__ == "__main__":
    unittest.main()
