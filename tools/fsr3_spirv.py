"""Inspect the SPIR-V contract for the source-built FSR 3.1.6 upscaler.

This checks the portable shader subset and reflects descriptor bindings.
The shader build also runs Khronos spirv-val for Vulkan 1.3 structural validation.
"""

import struct
from dataclasses import dataclass
from enum import IntEnum


class Op(IntEnum):
    NAME = 5
    EXTENSION = 10
    ENTRY_POINT = 15
    EXECUTION_MODE = 16
    CAPABILITY = 17
    TYPE_INT = 21
    TYPE_FLOAT = 22
    TYPE_IMAGE = 25
    TYPE_SAMPLER = 26
    TYPE_SAMPLED_IMAGE = 27
    TYPE_ARRAY = 28
    TYPE_RUNTIME_ARRAY = 29
    TYPE_STRUCT = 30
    TYPE_POINTER = 32
    CONSTANT = 43
    VARIABLE = 59
    IMAGE_TEXEL_POINTER = 60
    DECORATE = 71
    EXECUTION_MODE_ID = 331


class Decoration(IntEnum):
    BLOCK = 2
    BUFFER_BLOCK = 3
    BINDING = 33
    DESCRIPTOR_SET = 34


class StorageClass(IntEnum):
    UNIFORM_CONSTANT = 0
    UNIFORM = 2
    STORAGE_BUFFER = 12


# Portable Vulkan 1.3 FSR passes need these core SPIR-V capabilities only.
PORTABLE_CAPABILITIES = {
    1: "Shader",
    50: "ImageQuery",
    55: "StorageImageReadWithoutFormat",
    56: "StorageImageWriteWithoutFormat",
}
SUBGROUP_ARITHMETIC_CAPABILITIES = {61: "GroupNonUniform", 63: "GroupNonUniformArithmetic"}
EXTENDED_STORAGE_FORMAT_CAPABILITY = {49: "StorageImageExtendedFormats"}
DESCRIPTOR_DECORATIONS = set(Decoration)
DESCRIPTOR_STORAGE_CLASSES = set(StorageClass)
TYPE_OPERATIONS = {
    Op.TYPE_INT, Op.TYPE_FLOAT, Op.TYPE_IMAGE, Op.TYPE_SAMPLER,
    Op.TYPE_SAMPLED_IMAGE, Op.TYPE_ARRAY, Op.TYPE_RUNTIME_ARRAY,
    Op.TYPE_STRUCT, Op.TYPE_POINTER,
}
IMAGE_FORMAT_UNKNOWN = 0
IMAGE_FORMAT_R32F = 3
IMAGE_FORMAT_RG32F = 6
IMAGE_FORMAT_R32UI = 33
EXECUTION_MODEL_COMPUTE = 5
MODE_LOCAL_SIZE = 17
MODE_LOCAL_SIZE_ID = 38


@dataclass(frozen=True)
class SpirvDescriptor:
    name: str
    kind: str
    set: int
    binding: int
    count: int


@dataclass(frozen=True)
class SpirvInfo:
    entry_point: str
    workgroup_size: tuple[int, int, int]
    descriptors: tuple[SpirvDescriptor, ...]
    capabilities: tuple[str, ...]


def _instructions(blob: bytes):
    if len(blob) < 20 or len(blob) % 4:
        raise ValueError("Invalid SPIR-V module size")
    words = struct.unpack(f"<{len(blob) // 4}I", blob)
    magic, version, _, bound, schema = words[:5]
    if magic != 0x07230203 or schema or not bound:
        raise ValueError("Invalid little-endian SPIR-V header")
    if not 0x00010000 <= version <= 0x00010600 or version & 0xff:
        raise ValueError("Expected SPIR-V version 1.0 through 1.6 for Vulkan 1.3")

    index = 5
    while index < len(words):
        opcode = words[index] & 0xffff
        size = words[index] >> 16
        if size < 1 or index + size > len(words):
            raise ValueError(f"Invalid SPIR-V instruction length at word {index}")
        yield opcode, words[index + 1:index + size]
        index += size


def _literal_string(words: tuple[int, ...]) -> str:
    text, separator, _ = struct.pack(f"<{len(words)}I", *words).partition(b"\0")
    if not separator:
        raise ValueError("Unterminated SPIR-V string")
    return text.decode("utf-8")


class _Declarations:
    def __init__(self, subgroup_arithmetic, extended_storage_formats):
        self.allowed_capabilities = PORTABLE_CAPABILITIES | (SUBGROUP_ARITHMETIC_CAPABILITIES if subgroup_arithmetic else {})
        self.storage_formats = {IMAGE_FORMAT_UNKNOWN, IMAGE_FORMAT_R32F, IMAGE_FORMAT_R32UI}
        if extended_storage_formats:
            self.allowed_capabilities.update(EXTENDED_STORAGE_FORMAT_CAPABILITY)
            self.storage_formats.add(IMAGE_FORMAT_RG32F)
        self.types = {}
        self.constants = {}
        self.names = {}
        self.decorations = {}
        self.variables = {}
        self.entry_points = []
        self.local_sizes = []
        self.atomic_images = set()
        self.capabilities = set()

    def read(self, opcode: int, operands: tuple[int, ...]) -> None:
        if opcode in TYPE_OPERATIONS:
            self.types[operands[0]] = (opcode, operands[1:])
            if opcode == Op.TYPE_FLOAT and operands[1] != 32:
                raise ValueError("Portable FSR SPIR-V requires 32-bit floats")
        elif opcode == Op.CONSTANT and len(operands) == 3:
            type_id, value_id, literal = operands
            if self.types.get(type_id) in ((Op.TYPE_INT, (32, 0)), (Op.TYPE_INT, (32, 1))):
                self.constants[value_id] = literal
        elif opcode == Op.NAME:
            self.names[operands[0]] = _literal_string(operands[1:])
        elif opcode == Op.DECORATE:
            target, decoration, *literals = operands
            if decoration in DESCRIPTOR_DECORATIONS:
                values = self.decorations.setdefault(target, {})
                if decoration in values:
                    raise ValueError(f"Duplicate SPIR-V decoration {decoration} for %{target}")
                values[decoration] = tuple(literals)
        elif opcode == Op.VARIABLE:
            type_id, variable_id, storage_class, *_ = operands
            self.variables[variable_id] = (type_id, storage_class)
        elif opcode == Op.ENTRY_POINT:
            model, entry, *name = operands
            if model != EXECUTION_MODEL_COMPUTE:
                raise ValueError("Expected a SPIR-V compute entry point")
            self.entry_points.append((entry, _literal_string(tuple(name))))
        elif opcode == Op.EXECUTION_MODE and operands[1] == MODE_LOCAL_SIZE:
            self.local_sizes.append((operands[0], operands[2:]))
        elif opcode == Op.EXECUTION_MODE_ID and operands[1] == MODE_LOCAL_SIZE_ID:
            raise ValueError("Expected a literal SPIR-V compute workgroup size")
        elif opcode == Op.IMAGE_TEXEL_POINTER:
            self.atomic_images.add(operands[2])
        elif opcode == Op.CAPABILITY:
            capability, = operands
            if capability not in self.allowed_capabilities:
                raise ValueError(f"Nonportable FSR SPIR-V capability {capability}")
            self.capabilities.add(capability)
        elif opcode == Op.EXTENSION:
            raise ValueError(f"Nonportable FSR SPIR-V extension {_literal_string(operands)}")

    def descriptor_kind(self, type_id: int, storage_class: int) -> tuple[str, int]:
        pointer, (pointer_class, element) = self.types[type_id]
        if pointer != Op.TYPE_POINTER or pointer_class != storage_class:
            raise ValueError("Inconsistent SPIR-V descriptor pointer")
        kind, arguments = self.types[element]
        count = 1
        if kind == Op.TYPE_ARRAY:
            element, length = arguments
            count = self.constants[length]
            if not 0 < count <= 0x7fffffff:
                raise ValueError("Invalid SPIR-V descriptor array length")
            kind, arguments = self.types[element]

        if storage_class == StorageClass.UNIFORM_CONSTANT:
            if kind == Op.TYPE_SAMPLER:
                return "sampler", count
            if kind == Op.TYPE_SAMPLED_IMAGE:
                return "combined_image_sampler", count
            if kind == Op.TYPE_IMAGE and arguments[5] in (1, 2):
                return ("sampled_image" if arguments[5] == 1 else "storage_image"), count
        if kind == Op.TYPE_STRUCT:
            decorations = self.decorations.get(element, {})
            if storage_class == StorageClass.UNIFORM:
                if Decoration.BLOCK in decorations:
                    return "uniform_buffer", count
                if Decoration.BUFFER_BLOCK in decorations:
                    return "storage_buffer", count
            if storage_class == StorageClass.STORAGE_BUFFER and Decoration.BLOCK in decorations:
                return "storage_buffer", count
        raise ValueError(f"Unsupported SPIR-V descriptor kind (type %{type_id})")

    def descriptors(self) -> tuple[SpirvDescriptor, ...]:
        reflected = []
        locations = set()
        for variable_id, (type_id, storage_class) in self.variables.items():
            if storage_class not in DESCRIPTOR_STORAGE_CLASSES:
                continue
            decorations = self.decorations.get(variable_id, {})
            if Decoration.DESCRIPTOR_SET not in decorations or Decoration.BINDING not in decorations:
                raise ValueError(f"SPIR-V descriptor %{variable_id} has no explicit set and binding")
            set_index, = decorations[Decoration.DESCRIPTOR_SET]
            binding, = decorations[Decoration.BINDING]
            if (set_index, binding) in locations:
                raise ValueError(f"Duplicate SPIR-V descriptor set {set_index}, binding {binding}")
            locations.add((set_index, binding))
            name = self.names.get(variable_id)
            if not name:
                raise ValueError(f"SPIR-V descriptor %{variable_id} has no name")
            kind, count = self.descriptor_kind(type_id, storage_class)
            reflected.append(SpirvDescriptor(name, kind, set_index, binding, count))
        return tuple(sorted(reflected, key=lambda descriptor: (descriptor.set, descriptor.binding)))

    def check_storage_images(self) -> None:
        for type_id, (kind, arguments) in self.types.items():
            if kind == Op.TYPE_IMAGE and arguments[5] == 2:
                image_format = arguments[6]
                if image_format not in self.storage_formats:
                    raise ValueError(f"Nonportable FSR storage image format {image_format} (type %{type_id})")
                if image_format == IMAGE_FORMAT_R32UI and self.types[arguments[0]] != (Op.TYPE_INT, (32, 0)):
                    raise ValueError("R32ui FSR storage images must use unsigned 32-bit samples")
                if image_format == IMAGE_FORMAT_R32F and self.types[arguments[0]] != (Op.TYPE_FLOAT, (32,)):
                    raise ValueError("R32f FSR storage images must use 32-bit float samples")
                if image_format == IMAGE_FORMAT_RG32F and self.types[arguments[0]] != (Op.TYPE_FLOAT, (32,)):
                    raise ValueError("Rg32f FSR storage images must use 32-bit float samples")

        for image in self.atomic_images:
            _, arguments = self.types[self.atomic_image_type(image)]
            if arguments[6] != IMAGE_FORMAT_R32UI:
                raise ValueError("FSR texel atomics require an R32ui storage image")

    def atomic_image_type(self, image: int) -> int:
        if image not in self.variables:
            raise ValueError("Expected a direct SPIR-V image variable for FSR texel atomics")
        pointer, storage = self.variables[image]
        pointer_kind, (pointer_storage, image_type) = self.types[pointer]
        image_kind, arguments = self.types[image_type]
        if (pointer_kind != Op.TYPE_POINTER or storage != StorageClass.UNIFORM_CONSTANT or
                storage != pointer_storage or image_kind != Op.TYPE_IMAGE or arguments[5] != 2 or
                self.types[arguments[0]] != (Op.TYPE_INT, (32, 0))):
            raise ValueError("Expected an unsigned 32-bit SPIR-V storage image for FSR texel atomics")
        return image_type

    def info(self) -> SpirvInfo:
        if len(self.entry_points) != 1:
            raise ValueError("Expected exactly one SPIR-V compute entry point")
        entry, name = self.entry_points[0]
        sizes = [size for entry_id, size in self.local_sizes if entry_id == entry]
        if len(sizes) != 1:
            raise ValueError("Expected exactly one SPIR-V compute workgroup size")
        size = sizes[0]
        if len(size) != 3 or any(axis == 0 for axis in size):
            raise ValueError("Invalid SPIR-V compute workgroup size")

        self.check_storage_images()
        capabilities = tuple(self.allowed_capabilities[capability] for capability in sorted(self.capabilities))
        return SpirvInfo(name, size, self.descriptors(), capabilities)


def inspect_portable_spirv(blob: bytes, *, subgroup_arithmetic=False, extended_storage_formats=False) -> SpirvInfo:
    """Check AMD's portable compute path and return metadata for a Vulkan host."""
    declarations = _Declarations(subgroup_arithmetic, extended_storage_formats)
    try:
        for opcode, operands in _instructions(blob):
            declarations.read(opcode, operands)
        return declarations.info()
    except (IndexError, KeyError, TypeError) as error:
        raise ValueError("Malformed declarations in FSR SPIR-V module") from error
