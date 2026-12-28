"""A theme to start from: every colour in place, simple pictures in the right sizes, and a preview.

    python3 -m nbte.theme new FOLDER --name "Night drive" [--accent "#4FA8FF"] [--second "#38E1FF"]

FOLDER gets theme.json, background-sky.png, background-floor.png, card.png, preview.png and pictures.txt, the list of
every picture a theme can replace. The theme can be installed as it is; change the colours, put own pictures in place
and check it with `nbte theme check FOLDER`.

draw_preview() draws the 480x280 picture the Themes app and nbte.online show for a theme that brings none: the
background and the cards of the theme, without anything of the car maker.
"""
import json
import os

from nbte import png, theme, theme_package

ACCENT, SECOND = "#4FA8FF", "#38E1FF"
ACCENT_COLOURS = ("Highlighted_Active", "Status_Time_Active/1", "COLOR_YELLOW_ENTERTAINMENT_TILE",
                  "COLOR_BLUE_COMMUNICATION_TILE", "COLOR_GREEN_NAVIGATION_TILE", "COLOR_CONNECTEDDRIVE_TILE")
LIGHT_COLOURS = ("Headline_Active", "Headline_Inactive", "Info_Active", "Comfort_Active", "Overlay_Active",
                 "PTT_Active", "Progressbar_Time_Active")
ACCENT_PICTURES = ("icon.communication", "icon.navigation", "icon.connecteddrive", "icon.myvehicle", "icon.fuel",
                   "icon.media", "icon.notifications", "icon.speed", "button.home", "button.overview")
SKY, FLOOR, CARD, PREVIEW = "background-sky.png", "background-floor.png", "card.png", "preview.png"
ARROW = "arrow.png"
_ORDER = (0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5)            # 4x4 dither: a dark gradient has bands
_CARD_LEFT = 67                                                           # of tile.card, the rest is its shadow
_CARDS = (("picture.cover", 27, 8), ("picture.connecteddrive", 0, 0), ("picture.notifications", 72, 60))


def _rgb(text):
    """"#RRGGBB" as three numbers."""
    value = theme.parse_colour(text)
    return tuple(value >> shift & 255 for shift in (24, 16, 8))


def mixed(first, second, share):
    """The colour between two "#RRGGBB", SHARE percent of the second."""
    return "#%02X%02X%02X" % tuple((a * (100 - share) + b * share) // 100 for a, b in zip(_rgb(first), _rgb(second)))


def palette(accent=ACCENT, second=SECOND):
    """Every colour a theme usually changes, from two."""
    colours = dict.fromkeys(ACCENT_COLOURS, accent)
    colours["Status_Time_Active/2"] = second
    colours["Focusable_Active"] = mixed(accent, "#FFFFFF", 92)
    colours["Focusable_Inactive"] = mixed(accent, "#989DA2", 88)
    colours.update(dict.fromkeys(LIGHT_COLOURS, mixed(accent, "#FFFFFF", 45)))
    return colours


def _gradient(width, height, top, bottom):
    """A vertical gradient as an RGB PNG."""
    first, last, out = _rgb(top), _rgb(bottom), bytearray()
    for row in range(height):
        exact = [(a * (height - 1 - row) + b * row) * 16 // (height - 1) for a, b in zip(first, last)]
        cells = [bytes(min(255, (value + _ORDER[row % 4 * 4 + column]) >> 4) for value in exact) for column in range(4)]
        out += (b"".join(cells) * (width // 4 + 1))[:width * 3]
    return png.encode(width, height, bytes(out), "rgb")


def _card(accent):
    """The left half of a card: a dark body, a title bar and a thin edge; the head unit mirrors it."""
    width, height = theme_package.ROLES["tile.card"].size
    edge, clear = bytes(_rgb(mixed(accent, "#000000", 35))) + b"\xb0", b"\0\0\0\0"
    title = bytes(_rgb(mixed(accent, "#000000", 82))) + b"\xd8"
    body = bytes(_rgb(mixed(accent, "#000000", 94))) + b"\xc8"
    out = bytearray()
    for row in range(height):
        fill = title if 16 <= row < 88 else body if 95 <= row < 465 else None
        if fill is None:
            out += clear * width
            continue
        line = edge if row in (16, 87, 95, 464) else fill
        out += clear * _CARD_LEFT + edge + line * (width - _CARD_LEFT - 1)
    return png.encode(width, height, bytes(out), "rgba")


def _arrow(accent):
    """The arrow at the edge of the screen, pointing right; the car's own one is too dark to be painted."""
    width, height = theme_package.ROLES["button.arrow"].size
    ink, out = bytes(_rgb(accent)), bytearray()
    for row in range(height):
        away = abs(row - 69)
        for column in range(width):
            distance = abs(column - 40 + away * 0.7) * 0.82
            out += ink + bytes([int(max(0.0, min(1.0, 4.0 - distance)) * 255) if away < 30 else 0])
    return png.encode(width, height, bytes(out), "rgba")


def starter(name, accent=ACCENT, second=SECOND):
    """(theme.json as a dictionary, {file name: bytes}) of a theme that can be installed as it is."""
    package = {"name": name, "version": "1.0", "author": "", "about": "My own theme.", "preview": PREVIEW,
               "marker": accent, "colours": palette(accent, second),
               "pictures": dict(dict.fromkeys(ACCENT_PICTURES, accent), **{
                   "background.sky": SKY, "background.floor": FLOOR, "tile.card": CARD,
                   "button.arrow": ARROW, "button.arrow.pressed": ARROW})}
    roles = theme_package.ROLES
    horizon = mixed(accent, "#000000", 62)
    pictures = {SKY: _gradient(*roles["background.sky"].size, "#05070B", horizon),
                FLOOR: _gradient(*roles["background.floor"].size, mixed(horizon, "#000000", 40), "#040507"),
                CARD: _card(accent), ARROW: _arrow(accent)}
    return package, pictures


def pictures_text():
    """The list of every picture a theme can replace, for the owner of a new theme."""
    lines = ["Every picture a theme can replace. In theme.json: \"pictures\": {\"role\": \"file.png\"}.",
             "A colour instead of a file (\"#4FA8FF\") paints the car's own picture in that colour.", ""]
    for name, role in theme_package.ROLES.items():
        lines.append("%-24s %4dx%-4d %s%s; at most %d KB" % (
            name, role.size[0], role.size[1], role.about, ", transparent" if role.alpha else "", role.limit // 1024))
    return "\n".join(lines) + "\n"


def write_starter(folder, name, accent=ACCENT, second=SECOND):
    """Writes a new theme into FOLDER, which must be empty or missing; returns the names of the files."""
    if os.path.isdir(folder) and os.listdir(folder):
        raise theme_package.ThemeError("%s is not empty" % folder)
    package, files = starter(name, accent, second)
    os.makedirs(folder, exist_ok=True)
    files[theme_package.THEME_FILE] = (json.dumps(package, indent=2, ensure_ascii=False) + "\n").encode("utf-8")
    files["pictures.txt"] = pictures_text().encode("utf-8")
    for file_name, data in files.items():
        with open(os.path.join(folder, file_name), "wb") as handle:
            handle.write(data)
    with open(os.path.join(folder, PREVIEW), "wb") as handle:
        handle.write(draw_preview(package, folder))
    return sorted(files) + [PREVIEW]


def _halved(data):
    """A PNG at half its size: (width, height, rows of RGBA bytes)."""
    width, height, mode, pixels = png.decode(data)
    step = {"gray": 1, "graya": 2, "rgb": 3, "rgba": 4}[mode]
    channels = {"gray": (0, 0, 0, None), "graya": (0, 0, 0, 1), "rgb": (0, 1, 2, None), "rgba": (0, 1, 2, 3)}[mode]
    rows = []
    for top in range(0, height - 1, 2):
        upper, lower = pixels[top * width * step:][:width * step], pixels[(top + 1) * width * step:][:width * step]
        row = bytearray(b"\xff" * (width // 2 * 4))
        for channel, source in enumerate(channels):
            if source is not None:
                row[channel::4] = bytes((a + b) >> 1 for a, b in zip(
                    upper[source::step * 2][:width // 2], lower[source + step::step * 2]))
        rows.append(bytes(row))
    return width // 2, len(rows), rows


def _lay(canvas, layer, left, top):
    """Draws a halved picture over the canvas (rows of RGB bytes)."""
    width, height, rows = layer
    for row in range(max(0, -top), min(height, len(canvas) - top)):
        line, source = canvas[top + row], rows[row]
        for column in range(max(0, -left), min(width, len(line) // 3 - left)):
            alpha = source[column * 4 + 3]
            if alpha:
                at = (left + column) * 3
                for channel in range(3):
                    line[at + channel] += (source[column * 4 + channel] - line[at + channel]) * alpha // 255


def _mirrored(layer):
    """The left half of a card and its mirror image."""
    width, height, rows = layer
    whole = [row + b"".join(row[at:at + 4] for at in range(len(row) - 4, -1, -4)) for row in rows]
    return width * 2, height, whole


def _block(width, height, colour):
    """A plain rectangle in place of a text or an icon."""
    return width, height, [(bytes(_rgb(colour)) + b"\xff") * width] * height


def draw_preview(package, folder, variant=None):
    """The preview of a checked theme: PNG bytes, 480x280."""
    colours, names = theme_package.resolve(package, variant)
    accent = colours.get("Highlighted_Active") or theme_package.marker(package, variant) or "#FF9D00"
    accent = "#%06X" % (theme.parse_colour(accent) >> 8)
    drawn = {SKY: starter("", accent)[1][SKY], FLOOR: starter("", accent)[1][FLOOR], CARD: _card("#8A8F96")}

    def picture(role, fallback=None):
        """The theme's own picture of a role, else the drawn one."""
        name = names.get(role)
        if name is None or theme_package.is_tint(name):
            return _halved(drawn[fallback]) if fallback else None
        with open(theme_package.picture_path(folder, name), "rb") as handle:
            return _halved(handle.read())

    sky, floor = picture("background.sky", SKY), picture("background.floor", FLOOR)
    rows = sky[2] + floor[2]
    canvas = [bytearray(480 * 3) for _ in range(280)]
    _lay(canvas, (sky[0], 280, rows + rows[-1:] * (280 - len(rows))), -30, 0)
    card, text = _mirrored(picture("tile.card", CARD)), mixed(accent, "#FFFFFF", 45)
    for index, (role, left, top) in enumerate(_CARDS):
        edge = (108 + 423 * index - 60) // 2
        _lay(canvas, card, edge - _CARD_LEFT // 2, 24)
        own = picture(role)
        if own:
            _lay(canvas, own, edge + left // 2, 72 + top // 2)
        _lay(canvas, _block(14, 12, accent), edge + 12, 44)
        _lay(canvas, _block(70 + index * 12, 6, text), edge + 36, 47)
    return png.encode(480, 280, b"".join(bytes(row) for row in canvas), "rgb")
