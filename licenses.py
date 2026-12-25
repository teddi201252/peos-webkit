#!/usr/bin/env python3
"""The licences of what is linked in PeOS's WebKit (build/webkit/webkit).

    licenses.py <WebKit's source> <PeOS's root> <out> < the link command

From the command itself: every library of an Atlas package gives the licence
its recipe installed (share/licenses), WebKit's own code the files in its
tree. A library whose licence is not known stops it: nothing goes in an
image without. In <out>, a folder for each part, and README, the list."""
import pathlib
import re
import shlex
import shutil
import sys

# PeOS's own sysroot: what each library there is (None: PeOS's code, or an
# empty library; GCC's, under its Runtime Library Exception, asks nothing)
SYSROOT = {
    "GL-peos": "mesa", "drm": "mesa", "z": "zlib",
    "m": None, "dl": None, "pthread": None, "intl": None, "c": None, "rt": None, "util": None, "atomic": None,
    "stdc++": None, "gcc": None, "gcc_eh": None, "supc++": None, "peos-compat": "musl",
}
NO_LICENCE = {"sqlite": "public domain"}   # nothing to carry
WORDS = re.compile(r"^(licen[cs]e|copying|notice|patents)", re.I)
# in WebKit's tree, and not in the program: its build tools and tests
NOT_LINKED = ("ThirdParty/gtest", "ThirdParty/unifdef", "ThirdParty/ANGLE/tools", "ThirdParty/ANGLE/util",
              "ThirdParty/ANGLE/third_party")


def main() -> int:
    src, root, out = (pathlib.Path(a) for a in sys.argv[1:4])
    packages = root / "build/packages/staged-root/packages"
    where, folders, found, bad = None, [], {"musl": None, "mesa": None}, []
    words = shlex.split(sys.stdin.read())
    folders = [pathlib.Path(w[2:]) for w in words if w.startswith("-L")]
    for w in words:
        if w.startswith("-l"):
            name = w[2:]
            where = next((d / f"lib{name}.a" for d in folders if (d / f"lib{name}.a").is_file()), None)
            if where is None:
                where = pathlib.Path(f"sysroot/lib{name}.a")
        elif w.endswith(".a"):
            where = pathlib.Path(w)
        else:
            continue
        m = re.search(r"/packages/([^/]+)/([0-9][^/]*)/", where.as_posix())
        name = where.name[3:-2]
        if m:
            found[m[1]] = m[2]
        elif not where.is_absolute() and where.parts[0] == "lib":
            pass   # WebKit's own: below
        elif name in SYSROOT:
            if SYSROOT[name]:
                found.setdefault(SYSROOT[name], None)
        else:
            bad.append(str(where))
    if len(found) < 20:
        sys.exit(f"licenses: only {len(found)} libraries in the link command: not WebKit's")

    tmp = out.with_name(out.name + ".new")
    shutil.rmtree(tmp, ignore_errors=True)
    tmp.mkdir(parents=True)
    lines = []
    lgpl = next(packages.glob("glib/*/share/licenses/glib/LGPL-2.1*"), None)
    for name in sorted(found):
        if name in NO_LICENCE:
            lines.append(f"{name} {found[name] or ''}: {NO_LICENCE[name]}")
            continue
        if name == "musl":   # libpeos-compat's C library
            files, version, spdx = [root / "userland/ports/musl-libm/upstream/COPYRIGHT"], "", "MIT"
        else:
            at = sorted(packages.glob(f"{name}/{found[name] or '*'}"))
            files = sorted(at[-1].glob("share/licenses/*/*")) if at else []
            version = at[-1].name if at else ""
            recipe = root / "packages/recipes" / name / "recipe.sh"
            m = re.search(r'^license="?([^"\n]+)', recipe.read_text(), re.M) if recipe.is_file() else None
            spdx = m[1] if m else "?"
        files = [f for f in files if f.is_file() and f.stat().st_size]
        if not files:
            bad.append(f"{name} {version}")
            continue
        (tmp / name).mkdir()
        for f in files:
            shutil.copyfile(f, tmp / name / f.name)
        # a notice that only names the LGPL (libnice): its text too
        if spdx.startswith("LGPL-2") and max(f.stat().st_size for f in files) < 20000:
            shutil.copyfile(lgpl, tmp / name / "LGPL-2.1.txt")
        lines.append(f"{name} {version}".strip() + f": {spdx}")

    own = 0
    for f in sorted((src / "Source").rglob("*")):
        rel = f.relative_to(src / "Source").as_posix()
        if not (WORDS.match(f.name) or rel == "ThirdParty/xdgmime/README") or not f.is_file() or any(rel.startswith(n + "/") for n in NOT_LINKED) or "/test" in rel.lower():
            continue
        if f.suffix.lower() not in ("", ".txt", ".md", ".lib") and not re.search(r"LICENSE[-_]", f.name):
            continue
        to = tmp / "webkit" / rel
        to.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(f, to)
        own += 1
    if not (tmp / "webkit/WebCore/LICENSE-LGPL-2.1").is_file():
        bad.append("WebKit's own (LICENSE-LGPL-2.1)")
    if bad:
        shutil.rmtree(tmp)
        sys.exit("licenses: no licence known for: " + ", ".join(bad))
    (tmp / "README").write_text(
        "The web engine of PeOS (/system/webkit/webview) is WPE WebKit, changed for\n"
        "PeOS, with the libraries below linked in. Each folder has the licence of its\n"
        "part; webkit/ those of WebKit's own code and of what it includes.\n\n"
        "The sources, the changes and how to build and link it again:\n"
        "  https://github.com/teddi201252/peos-webkit\n"
        "  https://github.com/teddi201252/peos-packages\n\n"
        f"{src.name}: LGPL-2.1-or-later AND BSD-2-Clause, and others\n" + "\n".join(lines) + "\n", newline="\n")
    shutil.rmtree(out, ignore_errors=True)
    tmp.rename(out)
    print(f"licenses: {out}: {len(lines)} libraries, {own} files of WebKit's tree")
    return 0


if __name__ == "__main__":
    sys.exit(main())
