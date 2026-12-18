import lzma, re, sys, os

d = sys.argv[1]
roots = sys.argv[2:]
order = ["bookworm", "bookworm-updates", "bookworm-security"]
index = {}
for name in order:
    p = os.path.join(d, f"Packages.{name}.xz")
    if not os.path.exists(p):
        continue
    text = lzma.open(p, "rt", encoding="utf-8", errors="replace").read()
    for block in text.split("\n\n"):
        if not block.strip():
            continue
        fields = {}
        key = None
        for line in block.splitlines():
            if line[:1] in (" ", "\t") and key:
                fields[key] += " " + line.strip()
                continue
            if ":" in line:
                key, val = line.split(":", 1)
                fields[key] = val.strip()
        if "Package" not in fields:
            continue
        index[fields["Package"]] = {
            "version": fields.get("Version", ""),
            "filename": fields.get("Filename", ""),
            "depends": (fields.get("Pre-Depends", "") + ", " + fields.get("Depends", "")).strip(", "),
        }

SKIP = {
    "kmod", "udev", "lsb-base", "default-dbus-system-bus", "dbus-system-bus",
    "init-system-helpers", "sysvinit-utils", "adduser", "dpkg", "debconf",
    "libc-bin", "libc-l10n", "locales", "kmod", "udev", "libkmod2",
}

def alts(dep):
    out = []
    for part in dep.split(","):
        part = part.strip()
        if not part:
            continue
        for alt in part.split("|"):
            alt = alt.strip()
            if not alt:
                continue
            m = re.match(r"([A-Za-z0-9.+_-]+)", alt)
            if m:
                out.append(m.group(1))
    return out

def dep_groups(dep):
    groups = []
    for part in dep.split(","):
        part = part.strip()
        if not part:
            continue
        names = []
        for alt in part.split("|"):
            m = re.match(r"([A-Za-z0-9.+_-]+)", alt.strip())
            if m:
                names.append(m.group(1))
        if names:
            groups.append(names)
    return groups

seen = set()
queue = list(roots)
resolved = {}
missing = []
while queue:
    name = queue.pop(0)
    if name in seen or name in SKIP:
        continue
    seen.add(name)
    if name not in index:
        missing.append(name)
        continue
    resolved[name] = index[name]
    for grp in dep_groups(index[name]["depends"]):
        pick = None
        for cand in grp:
            if cand in SKIP:
                pick = None
                break
            if cand in index:
                pick = cand
                break
        if pick and pick not in seen:
            queue.append(pick)

for n in sorted(resolved):
    print(n, resolved[n]["version"], resolved[n]["filename"])
if missing:
    print("MISSING:", missing, file=sys.stderr)
