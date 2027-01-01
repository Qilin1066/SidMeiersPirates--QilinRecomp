"""Assemble small x86 PE32 executables and DLLs from original code for the diagnostic tests."""

from struct import pack, pack_into

TEXT_RVA, RDATA_RVA, DATA_RVA, RELOC_RVA, IMAGE_SIZE = 0x1000, 0x5000, 0x7000, 0x9000, 0xB000
FILE_ALIGNMENT = 0x200


class Builder:
    """Labels name code and data. Absolute references get base relocations."""

    def __init__(self, base, dll=False):
        self.base, self.dll = base, dll
        self.code, self.data = bytearray(), bytearray()
        self.labels, self.fixups, self.imports, self.exports = {}, [], {}, []

    def label(self, name):
        self.labels[name] = TEXT_RVA + len(self.code)

    def variable(self, name, contents):
        while len(self.data) % 4:
            self.data.append(0)
        self.labels[name] = DATA_RVA + len(self.data)
        self.data.extend(contents)

    def emit(self, *parts):
        """Hex text is code, an integer a 32-bit word, and a tuple a reference: ("abs" | "rel", label)."""
        for part in parts:
            if isinstance(part, str):
                self.code.extend(bytes.fromhex(part))
            elif isinstance(part, int):
                self.code.extend(pack("<I", part & 0xFFFFFFFF))
            else:
                self.fixups.append((len(self.code), *part))
                self.code.extend(bytes(4))

    def push(self, *values):
        """Push arguments from first to last, so the first is on top. A label name pushes its address."""
        for value in reversed(values):
            self.emit("68", ("abs", value) if isinstance(value, str) else value)

    def call(self, module, symbol):
        self.emit("ff15", ("abs", self.slot(module, symbol)))

    def slot(self, module, symbol):
        symbols = self.imports.setdefault(module, [])
        if symbol not in symbols:
            symbols.append(symbol)
        return f"{module}!{symbol}"

    def expect(self, value):
        """Execute UD2 unless EAX holds the value or the label's address."""
        self.emit("3d", ("abs", value) if isinstance(value, str) else value, "74020f0b")

    def export(self, name, ordinal, label):
        """A label with a dot is a forwarder."""
        self.exports.append((name, ordinal, label))

    def build(self, entry="entry"):
        rdata = bytearray()

        def put(contents, alignment=4):
            while len(rdata) % alignment:
                rdata.append(0)
            offset = len(rdata)
            rdata.extend(contents)
            return RDATA_RVA + offset

        # The loader writes the import slots, so it must bind them before protecting this section.
        descriptors = put(bytes(20 * (len(self.imports) + 1)))
        for index, (module, symbols) in enumerate(self.imports.items()):
            values = [0x80000000 | symbol if isinstance(symbol, int) else put(b"\0\0" + symbol.encode() + b"\0", 2)
                      for symbol in symbols]
            table = pack(f"<{len(values) + 1}I", *values, 0)
            lookup, slots = put(table), put(table)
            name = put(module.encode() + b"\0")
            pack_into("<5I", rdata, descriptors - RDATA_RVA + 20 * index, lookup, 0, 0, name, slots)
            for position, symbol in enumerate(symbols):
                self.labels[f"{module}!{symbol}"] = slots + 4 * position
        export_directory = (0, 0)
        if self.exports:
            start = put(bytes(40))
            first = min(ordinal for _, ordinal, _ in self.exports)
            count = max(ordinal for _, ordinal, _ in self.exports) - first + 1
            addresses = [0] * count
            for _, ordinal, target in self.exports:
                addresses[ordinal - first] = put(target.encode() + b"\0") if "." in target else self.labels[target]
            named = sorted((name, ordinal) for name, ordinal, _ in self.exports if name)
            names = [put(name.encode() + b"\0") for name, _ in named]
            tables = (put(pack(f"<{count}I", *addresses)), put(pack(f"<{len(names)}I", *names)),
                      put(pack(f"<{len(names)}H", *(ordinal - first for _, ordinal in named))))
            pack_into("<10I", rdata, start - RDATA_RVA, 0, 0, 0, put(b"fixture\0"), first, count, len(names), *tables)
            export_directory = (start, RDATA_RVA + len(rdata) - start)

        pages = {}
        for offset, kind, name in self.fixups:
            target = self.labels[name]
            if kind == "abs":
                pack_into("<I", self.code, offset, self.base + target)
                pages.setdefault((TEXT_RVA + offset) & ~0xFFF, []).append(0x3000 | ((TEXT_RVA + offset) & 0xFFF))
            else:
                pack_into("<i", self.code, offset, target - (TEXT_RVA + offset + 4))
        relocations = bytearray()
        for page, entries in sorted(pages.items()):
            entries += [0] * (len(entries) % 2)
            relocations += pack(f"<II{len(entries)}H", page, 8 + 2 * len(entries), *entries)

        headers = bytearray(0x400)
        headers[:2] = b"MZ"
        pack_into("<I", headers, 0x3C, 0x80)
        pack_into("<4sHHIIIHH", headers, 0x80, b"PE\0\0", 0x14C, 4, 0, 0, 0, 224, 0x2102 if self.dll else 0x0102)
        optional = 0x98
        pack_into("<H", headers, optional, 0x10B)
        pack_into("<IIIIII", headers, optional + 16, self.labels[entry] if entry else 0, TEXT_RVA, RDATA_RVA, self.base,
                  0x1000, FILE_ALIGNMENT)
        pack_into("<II", headers, optional + 56, IMAGE_SIZE, len(headers))
        pack_into("<H", headers, optional + 68, 3)
        pack_into("<I", headers, optional + 92, 16)
        pack_into("<II", headers, optional + 96, *export_directory)
        pack_into("<II", headers, optional + 104, descriptors if self.imports else 0, 20 * (len(self.imports) + 1))
        pack_into("<II", headers, optional + 136, RELOC_RVA if relocations else 0, len(relocations))
        if not self.imports:
            pack_into("<II", headers, optional + 104, 0, 0)
        image = headers  # Later section headers still land at the front.
        for index, (name, rva, limit, contents, flags) in enumerate((
            (b".text", TEXT_RVA, RDATA_RVA, self.code, 0x60000020),
            (b".rdata", RDATA_RVA, DATA_RVA, rdata, 0x40000040),
            (b".data", DATA_RVA, RELOC_RVA, self.data or bytes(4), 0xC0000040),
            (b".reloc", RELOC_RVA, IMAGE_SIZE, relocations or bytes(4), 0x42000040))):
            assert len(contents) <= limit - rva, name
            raw = bytes(contents) + bytes(-len(contents) % FILE_ALIGNMENT)
            pack_into("<8sIIIIIIHHI", headers, optional + 224 + 40 * index, name, len(contents), rva, len(raw), len(image),
                      0, 0, 0, 0, flags)
            image += raw
        return bytes(image)
