"""Offline contract tests for the FSR shader reflector."""

import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from fsr3_spirv import SpirvDescriptor, inspect_portable_spirv


def instruction(opcode: int, *operands: int) -> tuple[int, ...]:
    return (((len(operands) + 1) << 16) | opcode, *operands)


def text(value: str) -> tuple[int, ...]:
    data = value.encode("utf-8") + b"\0"
    padded = data.ljust((len(data) + 3) & ~3, b"\0")
    return struct.unpack(f"<{len(padded) // 4}I", padded)


def sample_module(*, storage_format=33, name="rw_spd_global_atomic", binding=128,
                  capability=1, extension=None, local_size=(256, 1, 1),
                  atomic=True, atomic_signed=False, float_storage=False) -> bytes:
    """Small declared compute module with separate sampled, storage and sampler slots."""
    words = [0x07230203, 0x00010300, 0, 32, 0]
    words.extend(instruction(17, capability))
    if extension:
        words.extend(instruction(10, *text(extension)))
    for entry in (
        instruction(14, 0, 1),                                      # Logical GLSL450
        instruction(15, 5, 16, *text("CS")),                        # GLCompute
        instruction(16, 16, 17, *local_size),                       # LocalSize
        instruction(5, 9, *text(name)),
        instruction(5, 10, *text("r_luma")),
        instruction(5, 11, *text("s_LinearClamp")),
        instruction(71, 9, 34, 0),                                  # DescriptorSet
        instruction(71, 9, 33, binding),                            # Binding
        instruction(71, 10, 34, 0),
        instruction(71, 10, 33, 2),
        instruction(71, 11, 34, 0),
        instruction(71, 11, 33, 321),
        instruction(19, 1),                                        # void
        instruction(33, 2, 1),                                      # void()
        instruction(21, 3, 32, int(atomic_signed)),                   # uint32
        instruction(22, 4, 32),                                     # float32
        instruction(25, 5, 4 if float_storage else 3, 1, 0, 0, 0, 2, storage_format),         # storage image
        instruction(25, 6, 4, 1, 0, 0, 0, 1, 0),                      # sampled image
        instruction(43, 3, 23, 3),
        instruction(28, 24, 6, 23),                                  # sampled image array
        instruction(26, 7),                                        # sampler
        instruction(32, 8, 0, 5),                                   # UniformConstant ptr
        instruction(32, 12, 0, 24),
        instruction(32, 13, 0, 7),
        instruction(32, 14, 11, 3),                                 # Image ptr to texel
        instruction(23, 15, 3, 2),
        instruction(43, 3, 19, 0),
        instruction(43, 3, 25, 1),
        instruction(44, 15, 20, 19, 19),                            # coordinate {0,0}
        instruction(59, 8, 9, 0),
        instruction(59, 12, 10, 0),
        instruction(59, 13, 11, 0),
        instruction(54, 1, 16, 0, 2),                               # function CS
        instruction(248, 17),                                      # OpLabel
    ):
        words.extend(entry)
    if atomic:
        words.extend(instruction(60, 14, 21, 9, 20, 19))             # OpImageTexelPointer
        words.extend(instruction(237, 3, 22, 21, 25, 19, 19))        # OpAtomicUMin
    words.extend(instruction(253))                                  # OpReturn
    words.extend(instruction(56))                                   # OpFunctionEnd
    return struct.pack(f"<{len(words)}I", *words)


class SpirvContractTest(unittest.TestCase):
    def test_reflects_compute_groups_and_sorted_descriptors(self):
        info = inspect_portable_spirv(sample_module())
        self.assertEqual(info.entry_point, "CS")
        self.assertEqual(info.workgroup_size, (256, 1, 1))
        self.assertEqual(info.capabilities, ("Shader",))
        self.assertEqual(info.descriptors, (
            SpirvDescriptor("r_luma", "sampled_image", 0, 2, 3),
            SpirvDescriptor("rw_spd_global_atomic", "storage_image", 0, 128, 1),
            SpirvDescriptor("s_LinearClamp", "sampler", 0, 321, 1),
        ))

    def test_formatless_nonatomic_storage_is_allowed(self):
        self.assertEqual(inspect_portable_spirv(sample_module(storage_format=0, atomic=False)).entry_point, "CS")

    def test_requires_float_samples_for_read_write_r32f_images(self):
        self.assertEqual(inspect_portable_spirv(
            sample_module(storage_format=3, atomic=False, float_storage=True)).entry_point, "CS")
        with self.assertRaisesRegex(ValueError, "must use 32-bit float"):
            inspect_portable_spirv(sample_module(storage_format=3, atomic=False))
        with self.assertRaisesRegex(ValueError, "unsigned 32-bit"):
            inspect_portable_spirv(sample_module(storage_format=3, float_storage=True))

    def test_rejects_formatless_texel_atomics(self):
        with self.assertRaisesRegex(ValueError, "atomics require an R32ui"):
            inspect_portable_spirv(sample_module(storage_format=0))

    def test_extended_storage_profile_allows_only_float_rg32f(self):
        rg32f = sample_module(storage_format=6, capability=49, atomic=False, float_storage=True)
        with self.assertRaisesRegex(ValueError, "capability 49"):
            inspect_portable_spirv(rg32f)
        info = inspect_portable_spirv(rg32f, extended_storage_formats=True)
        self.assertEqual(info.capabilities, ("StorageImageExtendedFormats",))
        with self.assertRaisesRegex(ValueError, "must use 32-bit float"):
            inspect_portable_spirv(sample_module(storage_format=6, capability=49, atomic=False),
                                   extended_storage_formats=True)
        with self.assertRaisesRegex(ValueError, "Nonportable FSR storage image format"):
            inspect_portable_spirv(sample_module(storage_format=1, capability=49, atomic=False),
                                   extended_storage_formats=True)
        with self.assertRaisesRegex(ValueError, "unsigned 32-bit"):
            inspect_portable_spirv(sample_module(storage_format=6, capability=49, float_storage=True),
                                   extended_storage_formats=True)

    def test_rejects_unexpected_typed_storage_formats_and_signed_atomics(self):
        with self.assertRaisesRegex(ValueError, "Nonportable FSR storage image format"):
            inspect_portable_spirv(sample_module(storage_format=1, atomic=False))
        with self.assertRaisesRegex(ValueError, "unsigned 32-bit"):
            inspect_portable_spirv(sample_module(atomic_signed=True))

    def test_subgroup_arithmetic_requires_explicit_profile(self):
        for capability in (61, 63):
            with self.assertRaisesRegex(ValueError, f"capability {capability}"):
                inspect_portable_spirv(sample_module(capability=capability))
            self.assertEqual(len(inspect_portable_spirv(
                sample_module(capability=capability), subgroup_arithmetic=True).capabilities), 1)
        with self.assertRaisesRegex(ValueError, "capability 62"):
            inspect_portable_spirv(sample_module(capability=62), subgroup_arithmetic=True)

    def test_rejects_optional_capabilities_and_extensions(self):
        with self.assertRaisesRegex(ValueError, "Nonportable FSR SPIR-V capability 9"):
            inspect_portable_spirv(sample_module(capability=9))
        with self.assertRaisesRegex(ValueError, "compute_shader_derivatives"):
            inspect_portable_spirv(sample_module(extension="SPV_KHR_compute_shader_derivatives"))

    def test_rejects_missing_names_duplicate_bindings_and_zero_group_dimensions(self):
        with self.assertRaisesRegex(ValueError, "no name"):
            inspect_portable_spirv(sample_module(name=""))
        with self.assertRaisesRegex(ValueError, "Duplicate SPIR-V descriptor"):
            inspect_portable_spirv(sample_module(binding=2))
        with self.assertRaisesRegex(ValueError, "workgroup size"):
            inspect_portable_spirv(sample_module(local_size=(256, 0, 1)))

    def test_rejects_malformed_binary(self):
        with self.assertRaisesRegex(ValueError, "Invalid SPIR-V module size"):
            inspect_portable_spirv(sample_module()[:-1])
        with self.assertRaisesRegex(ValueError, "SPIR-V header"):
            inspect_portable_spirv(b"\0\0\0\0" + sample_module()[4:])
        with self.assertRaisesRegex(ValueError, "instruction length"):
            inspect_portable_spirv(sample_module() + b"\x11\0\x02\0")


if __name__ == "__main__":
    unittest.main()
