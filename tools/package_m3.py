"""Attach redistribution notices to a new M3 tarball without extracting it."""
# SPDX-License-Identifier: GPL-3.0-or-later
import argparse
import hashlib
import io
import re
import tarfile
from pathlib import Path, PurePosixPath

ROOT = Path(__file__).resolve().parents[1]
TOP = "er6-hellocar-m3"
NOTICES = ("LICENSE", "THIRD_PARTY_NOTICES.md", "licenses/HelloCar.txt",
           "licenses/Debian12.txt", "licenses/Debian-common.txt",
           "licenses/Debian9.txt", "licenses/LinuxPlay.txt",
           "licenses/LinuxPlay-runtime.txt")


def package(source, output, commit):
    if not re.fullmatch("[0-9a-f]{40}", commit):
        raise ValueError("Pass the full HelloCar source commit")
    if output.exists() or Path(str(output) + ".sha256").exists():
        raise FileExistsError("Use a new package name")
    docs = {name: (ROOT / name).read_bytes() for name in NOTICES}
    if not all(data.strip() for data in docs.values()):
        raise ValueError("Empty notice")
    docs["SOURCE.txt"] = (
        "HelloCar and er6-consumer source and build notes:\n"
        f"https://github.com/LF2023/er6car/tree/{commit}\n"
        f"https://github.com/LF2023/er6car/blob/{commit}/ER6-CHANGES.md\n"
        "See THIRD_PARTY_NOTICES.md for runtime components.\n"
    ).encode()
    buf = io.BytesIO()
    with tarfile.open(source, "r:gz") as src, tarfile.open(fileobj=buf, mode="w:gz") as dst:
        seen = set()
        required = {"install.sh", "files/hellocar", "files/hicar-consumer"}
        for entry in src:
            path = PurePosixPath(entry.name)
            if (not path.parts or path.parts[0] != TOP or ".." in path.parts
                    or "\\" in entry.name or path in seen
                    or path.parts[1:2] == ("notices",)):
                raise ValueError(f"Unexpected or duplicate archive member: {path}")
            seen.add(path)
            if entry.isfile():
                required.discard(path.relative_to(TOP).as_posix())
            dst.addfile(entry, src.extractfile(entry) if entry.isfile() else None)
        if required:
            raise ValueError(f"Missing M3 files: {sorted(required)}")
        for name, data in docs.items():
            entry = tarfile.TarInfo(f"{TOP}/notices/{name}")
            entry.size = len(data)
            dst.addfile(entry, io.BytesIO(data))
    digest = hashlib.sha256(buf.getbuffer()).hexdigest()
    with output.open("xb") as stream:
        stream.write(buf.getbuffer())
    with Path(str(output) + ".sha256").open("x", encoding="utf-8", newline="\n") as stream:
        stream.write(f"{digest} *{output.name}\n")


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("source", type=Path)
    cli.add_argument("output", type=Path)
    cli.add_argument("commit")
    args = cli.parse_args()
    package(args.source, args.output, args.commit)
