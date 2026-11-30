#!/usr/bin/env python3
import pathlib, sys
ver_file = pathlib.Path(__file__).resolve().parent.parent / "VERSION"
cur = ver_file.read_text(encoding="utf-8").strip()
parts = [int(x) for x in cur.split(".")]
while len(parts) < 3: parts.append(0)
if len(sys.argv) > 1 and sys.argv[1] == "major":
    parts = [parts[0] + 1, 0, 0]
elif len(sys.argv) > 1 and sys.argv[1] == "minor":
    parts = [parts[0], parts[1] + 1, 0]
else:
    parts[2] += 1
    if parts[2] > 9:
        parts[2] = 0
        parts[1] += 1
new_ver = f"{parts[0]}.{parts[1]}.{parts[2]}"
ver_file.write_text(new_ver + "\n", encoding="utf-8")
print(f"Bumped version: {cur} -> {new_ver}")
