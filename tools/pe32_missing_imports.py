"""List a PE32's imports that PiratesPe32Diagnostic does not implement, the likeliest first.

Every reference to an import's address-table slot counts as a use: calls, loads, and the callers of jump thunks.
A diagnostic trace with --trace-thunk-entry narrows this down. Uses on 4 KiB pages that the trace returned to rank
ahead of all others, because the guest already runs code beside them.
"""

import argparse
import json
from pathlib import Path
from struct import unpack_from
import subprocess

PAGE = 0x1000


class Image:
    def __init__(self, data):
        self.data = data
        header = unpack_from("<I", data, 0x3C)[0]
        signature = b"PE\0\0"
        if (data[:2] != b"MZ" or data[header:header + 4] != signature or
                unpack_from("<H", data, header + 24)[0] != 0x10B):
            raise ValueError("The target is not a PE32 image")
        self.base = unpack_from("<I", data, header + 24 + 28)[0]
        count, optional = unpack_from("<H", data, header + 6)[0], unpack_from("<H", data, header + 20)[0]
        self.sections = []
        for index in range(count):
            size, rva, raw_size, raw = unpack_from("<4I", data, header + 24 + optional + 40 * index + 8)
            flags = unpack_from("<I", data, header + 24 + optional + 40 * index + 36)[0]
            self.sections.append((rva, min(size or raw_size, raw_size), raw, flags))
        self.import_rva = unpack_from("<I", data, header + 24 + 104)[0]

    def offset(self, rva):
        for start, size, raw, _ in self.sections:
            if start <= rva < start + size:
                return rva - start + raw
        raise ValueError(f"RVA 0x{rva:x} is outside the file")

    def text(self, rva):
        begin = self.offset(rva)
        return self.data[begin:self.data.index(b"\0", begin)].decode("ascii")

    def imports(self):
        """Yield (module, symbol or ordinal, address-table slot)."""
        descriptor = self.offset(self.import_rva)
        while True:
            lookup, _, _, name, table = unpack_from("<5I", self.data, descriptor)
            if not name:
                return
            module = self.text(name).lower()
            entries = self.offset(lookup or table)
            for index in range(1 << 16):
                value = unpack_from("<I", self.data, entries + 4 * index)[0]
                if not value:
                    break
                symbol = value & 0xFFFF if value >> 31 else self.text(value + 2)
                yield module, symbol, self.base + table + 4 * index
            descriptor += 20

    def uses(self, slots):
        """Map each slot to the addresses of the instructions that use it."""
        found = {slot: set() for slot in slots}
        thunks = {}
        code = [(self.base + rva, self.data[raw:raw + size]) for rva, size, raw, flags in self.sections
                if flags & 0x20000000]
        for base, data in code:
            for slot in slots:
                needle = slot.to_bytes(4, "little")
                at = data.find(needle)
                while at >= 0:
                    if at >= 2 and data[at - 2:at] == b"\xff\x25":
                        thunks[base + at - 2] = slot
                    elif at >= 2 and (data[at - 2:at] == b"\xff\x15" or
                                      (data[at - 2] == 0x8B and data[at - 1] & 0xC7 == 0x05)):
                        found[slot].add(base + at - 2)
                    elif at >= 1 and data[at - 1] == 0xA1:
                        found[slot].add(base + at - 1)
                    at = data.find(needle, at + 1)
        for base, data in code:
            for opcode in (b"\xe8", b"\xe9"):
                at = data.find(opcode)
                while 0 <= at <= len(data) - 5:
                    target = (base + at + 5 + unpack_from("<i", data, at + 1)[0]) & 0xFFFFFFFF
                    if target in thunks:
                        found[thunks[target]].add(base + at)
                    at = data.find(opcode, at + 1)
        return found


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("diagnostic", type=Path)
    parser.add_argument("target", type=Path)
    parser.add_argument("--trace", type=Path, help="JSON lines from a run with --trace-thunk-entry")
    parser.add_argument("--json", action="store_true", help="print JSON lines instead of a table")
    args = parser.parse_args()

    # The first path is executed, so swapped arguments would start the game itself.
    if not args.diagnostic.name.startswith("PiratesPe32Diagnostic"):
        parser.error("the first argument must be PiratesPe32Diagnostic")
    listing = subprocess.run([str(args.diagnostic), "--list-imports"],
                             capture_output=True, text=True, check=True).stdout
    implemented = {(entry["module"].lower(), entry.get("symbol", entry.get("ordinal"))): entry["partial"]
                   for entry in json.loads(listing)}
    pages = set()
    if args.trace:
        with args.trace.open(encoding="utf-8", errors="replace") as lines:
            for line in lines:
                try:
                    event = json.loads(line)
                except json.JSONDecodeError:
                    continue
                if "guest_return" in event:
                    pages.add(int(event["guest_return"], 16) // PAGE)

    image = Image(args.target.read_bytes())
    imports = list(image.imports())
    missing = [entry for entry in imports if implemented.get(entry[:2], True)]
    uses = image.uses([slot for _, _, slot in missing])
    rows = []
    for module, symbol, slot in missing:
        sites = sorted(uses[slot])
        rows.append({"module": module, "symbol": symbol, "partial": (module, symbol) in implemented,
                     "near": sum(site // PAGE in pages for site in sites),
                     "sites": [f"0x{site:08x}" for site in sites]})
    rows.sort(key=lambda row: (-row["near"], -len(row["sites"]), row["module"], str(row["symbol"])))
    for row in rows:
        if args.json:
            print(json.dumps(row))
        else:
            note = " (partial)" if row["partial"] else ""
            print(f"{row['near']:4} {len(row['sites']):4}  {row['module']:14} {row['symbol']}{note} ",
                  *row["sites"][:4])
    if not args.json:
        print(f"{len(missing)} of {len(imports)} imports are missing or partial. "
              "Columns: uses near traced code, all uses.")


if __name__ == "__main__":
    main()
