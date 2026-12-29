"""Exercise the FSR shader bundle reader without AMD SDK or GPU dependencies."""

from dataclasses import asdict
import hashlib
import json
from pathlib import Path
import struct
from tempfile import TemporaryDirectory
import unittest

from fsr3_spirv_test import instruction, text
from fsr3_compile import variants
from fsr3_embed import BUNDLE_PROFILE, generate_source, load_bundle, write_source


def compute_module():
    words = [0x07230203, 0x00010300, 0, 5, 0]
    for operation in (
        instruction(17, 1),                         # Shader capability
        instruction(14, 0, 1),                      # Logical GLSL450
        instruction(15, 5, 3, *text("CS")),
        instruction(16, 3, 17, 8, 8, 1),
        instruction(19, 1),                         # void
        instruction(33, 2, 1),                      # void()
        instruction(54, 1, 3, 0, 2),
        instruction(248, 4),
        instruction(253),
        instruction(56),
    ):
        words.extend(operation)
    return struct.pack(f"<{len(words)}I", *words)


class FsrEmbedTest(unittest.TestCase):
    def setUp(self):
        temp = TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.directory = Path(temp.name).resolve()
        self.manifest = self.directory / "manifest.json"
        blob = compute_module()
        digest = hashlib.sha256(blob).hexdigest()
        self.records = []
        for shader in variants():
            filename = f"{shader.name}-{digest}.spv"
            (self.directory / filename).write_bytes(blob)
            self.records.append({
                **asdict(shader), "file": filename, "sha256": digest,
                "entry_point": "CS", "workgroup_size": [8, 8, 1], "descriptors": [],
            })

    def save(self, **changes):
        contents = {**BUNDLE_PROFILE, "shaders": self.records, **changes}
        self.manifest.write_text(json.dumps(contents), encoding="utf-8")

    def test_generation_is_order_independent_and_preserves_unchanged_output(self):
        self.save()
        first = generate_source(load_bundle(self.manifest))
        self.save(shaders=list(reversed(self.records)))
        second = generate_source(load_bundle(self.manifest))
        self.assertEqual(first, second)
        self.assertIn(b"\n// Copyright (C) 2026 Advanced Micro Devices, Inc.", first)
        self.assertIn(b"fsr3UpscalerGetPermutationBlobByIndex", first)
        self.assertIn(b"? accumulate_sharpen_hdr_blob : accumulate_sharpen_blob", first)
        output = self.directory / "generated" / "host.cpp"
        write_source(output, first)
        before = output.stat().st_mtime_ns
        write_source(output, second)
        self.assertEqual(output.stat().st_mtime_ns, before)

    def test_rejects_changed_bytecode(self):
        self.save()
        module = self.directory / self.records[0]["file"]
        module.write_bytes(module.read_bytes() + b"\0")
        with self.assertRaisesRegex(ValueError, "SHA-256 mismatch"):
            load_bundle(self.manifest)

    def test_rejects_untrusted_filename_and_wrong_profile(self):
        self.save(profile="different-profile")
        with self.assertRaisesRegex(ValueError, "pinned FSR"):
            load_bundle(self.manifest)
        self.records[0]["file"] = "../outside.spv"
        self.save()
        with self.assertRaisesRegex(ValueError, "content-addressed module name"):
            load_bundle(self.manifest)

    def test_rejects_changed_reflection_and_duplicate_shader(self):
        first = self.records[0]
        self.records[0] = {**first, "workgroup_size": [7, 8, 1]}
        self.save()
        with self.assertRaisesRegex(ValueError, "reflection does not match"):
            load_bundle(self.manifest)
        self.records[0] = first
        self.records[1] = first
        self.save()
        with self.assertRaisesRegex(ValueError, "duplicate"):
            load_bundle(self.manifest)


if __name__ == "__main__":
    unittest.main()
