"""Read-only compatibility checks for local Fallout 4 executables. No processes are launched."""
from pathlib import Path
import json
import re
import struct
import sys

import pefile


def require(ok, message):
    if not ok:
        raise ValueError(message)


def signatures():
    text = (Path(__file__).resolve().parents[1] / "src/AeHookBytes.h").read_text(encoding="utf8")
    checks = {}
    for block in text.split("// ID ")[1:]:
        ident = int(block.split(",")[0])
        arrays = re.findall(r"array<std::uint8_t, (\d+)> k(\w+)(Bytes|Mask)\{([^}]*)\}", block)
        require(len(arrays) == 2, f"Incomplete signature {ident}")
        parts = {}
        for length, name, kind, values in arrays:
            parts[kind] = bytes(int(x.strip(), 16) for x in values.split(","))
            require(len(parts[kind]) == int(length), f"Wrong length {name}")
        require(arrays[0][:2] == arrays[1][:2] and any(parts["Mask"]), f"Invalid pair {ident}")
        checks[ident] = (name, parts["Bytes"], parts["Mask"])
    require(len(checks) == text.count("HookUtil::ExpectedCode") >= 19, "Signature coverage changed")
    return checks


def verify(version, path, library, checks):
    with pefile.PE(path, fast_load=True) as pe:
        pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_RESOURCE"]])
        info = pe.VS_FIXEDFILEINFO[0]
        version_tuple = (info.FileVersionMS >> 16, info.FileVersionMS & 65535,
                         info.FileVersionLS >> 16, info.FileVersionLS & 65535)
        require(version == "-".join(map(str, version_tuple)), f"Wrong executable for {version}")
        data = library.read_bytes()
        count = struct.unpack_from("<Q", data)[0]
        require(len(data) == 8 + count * 16, f"Invalid Address Library for {version}")
        wanted = set(checks) | {75173}
        offsets = {}
        for key, value in struct.iter_unpack("<QQ", memoryview(data)[8:]):
            if key in wanted:
                require(key not in offsets, f"Duplicate ID {key}")
                offsets[key] = value
        require(set(offsets) == wanted, f"Missing IDs {wanted - offsets.keys()}")
        for key, (name, expected, mask) in checks.items():
            actual = pe.get_data(offsets[key], len(expected))
            require(all((a ^ b) & m == 0 for a, b, m in zip(actual, expected, mask, strict=True)),
                    f"Unexpected {name} on {version}")
        table = pe.get_data(offsets[75173], 819 * 80)
        require(len(table) == 819 * 80, "Incomplete script table")
        functions = 0
        for index in range(819):
            code = struct.unpack_from("<I", table, index * 80 + 16)[0]
            require(code == 4096 + index, f"Invalid script slot {index} on {version}")
            functions += struct.unpack_from("<Q", table, index * 80 + 64)[0] != 0
        require(functions == 479, f"Unexpected condition count {functions}")
        return {"signature_checks": len(checks), "script_slots": 819, "condition_functions": functions}


if __name__ == "__main__":
    fixtures = json.loads(Path(sys.argv[1]).read_text(encoding="utf8"))
    versions = fixtures["versions"]
    require(set(versions) == {"1-10-163-0", "1-11-191-0", "1-11-221-0", "1-11-240-0"}, "Missing runtime")
    checks = signatures()
    results = {v: verify(v, path, Path(fixtures["library"]) / f"version-{v}.bin",
                         checks if v.startswith("1-11-") else {}) for v, path in versions.items()}
    print(json.dumps(results, indent=2))
