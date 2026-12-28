"""One theme as a package of its own: made from a theme folder, installed next to the Themes app.

    python3 -m nbte.theme pack THEME_FOLDER --out DIR        DIR/Theme_<name>.nbtpkg

A theme needs no program: the package holds the flat files of the theme (`nbte theme flat`), nbtapp.ini and
version.txt. The Themes app finds every folder Theme_* next to its own and lists what is in it, so a theme is
installed, updated and removed like any app and never touches the files of the Themes app.

The same code runs on a developer's machine and on nbte.online, where a theme arrives as a zip from a stranger:
read_archive() unpacks such a zip, share_problems() says what else than `nbte theme check` keeps it from being
installed.
"""
import io
import os
import re
import zipfile

from nbte import png, theme_package

PACK_PREFIX = "Theme_"
PACK_EXTENSION = ".nbtpkg"
NEEDS = "app:Themes>=0.3.4"                 # the first Themes app that knows the line "layout"
PREVIEW_SIZE = (480, 280)
MAX_PREVIEW = 400 * 1024
MAX_FILES = 64
MAX_UNPACKED = 16 * 1024 * 1024
VERSION = re.compile(r"[0-9]{1,4}(\.[0-9]{1,4}){0,2}\Z")
_PACKED_DATE = (2020, 1, 1, 0, 0, 0)       # the same theme gives the same package
_MEMBER = re.compile(r"(?:[A-Za-z0-9_][A-Za-z0-9_. -]{0,63}/){0,3}[A-Za-z0-9_][A-Za-z0-9_. -]{0,63}\Z")


def pack_name(package):
    """The name of a theme's package, which is also its folder on the head unit."""
    return PACK_PREFIX + theme_package.slug(package["name"]).replace("-", "_")


def _preview_problems(folder, name):
    """What is wrong with a preview picture: the Themes app draws it as it is."""
    try:
        with open(theme_package.picture_path(folder, name), "rb") as handle:
            data = handle.read()
        if png.size(data) != PREVIEW_SIZE:
            return ["preview: %s is %dx%d, want %dx%d" % ((name,) + png.size(data) + PREVIEW_SIZE)]
        png.decode(data)
    except OSError:
        return ["preview: there is no file %s" % name]
    except ValueError as error:
        return ["preview: %s" % error]
    if len(data) > MAX_PREVIEW:
        return ["preview: %s is %d KB, the limit is %d KB" % (name, len(data) // 1024, MAX_PREVIEW // 1024)]
    return []


def share_problems(package, folder):
    """What keeps a theme without problems of its own from being a package: the names, the version, the previews."""
    problems = []
    if not VERSION.match(str(package.get("version", "1.0"))):
        problems.append("version: %r is not a number like 1.0" % package["version"])
    if len(theme_package.flat_name(package, "base.theme")) > theme_package.MAX_FLAT_NAME:
        problems.append("name: too long, at most %d Latin letters, digits and dashes"
                        % (theme_package.MAX_FLAT_NAME - len("--base.theme")))
    layers = [package] + list((package.get("variants") or {}).values())
    for name in (package.get("variants") or {}):
        flat = theme_package.flat_name(package, theme_package.slug(name) + ".theme")
        if len(flat) > theme_package.MAX_FLAT_NAME:
            problems.append("variant %s: the name is too long" % name)
    for layer in layers:
        if layer.get("preview"):
            problems += _preview_problems(folder, layer["preview"])
    return problems


def _info(package):
    """nbtapp.ini of the package."""
    def line(text):
        """One value: a line break would start another key."""
        return " ".join(str(text or "").split())
    return "title=%s\nsummary=%s\ntheme=%s\nheadless=yes\nrequires=%s\n" % (
        line(package["name"])[:60], line(package.get("about"))[:300], theme_package.slug(package["name"]), NEEDS)


def pack_files(package, folder):
    """{name: bytes} of the package of a checked theme."""
    problems = share_problems(package, folder)
    if problems:
        raise theme_package.ThemeError("; ".join(problems))
    files = theme_package.flat_files(package, folder)
    files["nbtapp.ini"] = _info(package).encode("utf-8")
    files["version.txt"] = ("%s\n" % package.get("version", "1.0")).encode("ascii")
    return files


def archive(name, files):
    """The bytes of the package NAME with these files, the same every time."""
    out = io.BytesIO()
    with zipfile.ZipFile(out, "w") as target:
        for file_name, data in sorted(files.items()):
            target.writestr(zipfile.ZipInfo("%s/%s" % (name, file_name), _PACKED_DATE), data, zipfile.ZIP_DEFLATED)
    return out.getvalue()


def pack(package, folder):
    """The package of a checked theme: (its name, its bytes)."""
    name = pack_name(package)
    return name, archive(name, pack_files(package, folder))


def _members(source):
    """{path inside the theme: member} of a zip: the files next to theme.json and below it."""
    members = [item for item in source.infolist() if not item.is_dir() and not item.filename.startswith("__MACOSX/")]
    roots = [item.filename[:-len(theme_package.THEME_FILE)] for item in members
             if os.path.basename(item.filename) == theme_package.THEME_FILE]
    if len(roots) != 1:
        raise theme_package.ThemeError("the zip must hold one theme.json, there are %d" % len(roots))
    inside = {item.filename[len(roots[0]):]: item for item in members if item.filename.startswith(roots[0])}
    return {name: item for name, item in inside.items()
            if name == theme_package.THEME_FILE or name.lower().endswith(".png")
            and not os.path.basename(name).startswith(".")}


def read_archive(data, folder):
    """Unpacks the zip of a theme into the empty FOLDER. Only theme.json and the PNG files beside it are taken; a zip
    that is damaged, too large or has a name leading elsewhere is a ThemeError and nothing of it is trusted."""
    try:
        with zipfile.ZipFile(io.BytesIO(data)) as source:
            members = _members(source)
            if len(members) > MAX_FILES:
                raise theme_package.ThemeError("more than %d files" % MAX_FILES)
            left = MAX_UNPACKED
            for name, item in sorted(members.items()):
                if not _MEMBER.match(name):
                    raise theme_package.ThemeError("a file in the zip has an unusable name: %r" % name[:80])
                with source.open(item) as handle:
                    body = handle.read(left + 1)            # the size in the header may lie
                left -= len(body)
                if left < 0:
                    raise theme_package.ThemeError("more than %d MB unpacked" % (MAX_UNPACKED >> 20))
                path = os.path.join(folder, *name.split("/"))
                os.makedirs(os.path.dirname(path), exist_ok=True)
                with open(path, "wb") as handle:
                    handle.write(body)
    except (zipfile.BadZipFile, zipfile.LargeZipFile, RuntimeError, NotImplementedError, EOFError, OSError,
            ValueError) as error:
        if isinstance(error, theme_package.ThemeError):
            raise
        raise theme_package.ThemeError("the zip cannot be read: %s" % error) from error
