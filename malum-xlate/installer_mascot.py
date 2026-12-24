"""Malum's mascot in the terminal: the logo's own pixels, as half blocks. It blinks, looks around and carries blocks.

Everything here is a picture for a moment in time. installer_ui.py decides when one is shown.
"""
from __future__ import annotations

# The logo, 18x24: leaf, red body, dark screen with a face, yellow button and feet.
LOGO = """
.........gggg.....
........ggggg.....
........gggg......
........gg........
....rrr....rrr....
..rrrrrrrrrrrrrr..
.rrrrrrrrrrrrrrrr.
rrrrrrrrrrrrrrrrrr
rrrddddddddddddrrr
rrddddddddddddddrr
rrddddddddddddddrr
rrdddwddddddwdddrr
rrdddwddddddwdddrr
rrddddddddddddddrr
rrddddwddddwddddrr
rrdddddwwwwdddddrr
rrddddddddddddddrr
.rrddddddddddddrr.
.rrrrrrrrrrrrrrrr.
..rrrrrrrrrryyrr..
...rrrrrrrrrrrr...
....rrrr..rrrr....
....y.y...y.y.....
....y.y...y.y.....
""".split()
INK = {"g": (63, 155, 79), "r": (211, 39, 62), "d": (74, 20, 32), "w": (255, 241, 208), "y": (229, 168, 35)}
# Both have a contrast of about 4.5 on white and on black.
GREEN, RED = (0, 136, 62), (222, 48, 60)
GREY = (128, 128, 128)
# For terminals with 256 colours, picked by eye.
NEAREST = {INK["g"]: 71, INK["r"]: 160, INK["d"]: 52, INK["w"]: 230, INK["y"]: 178, GREY: 244, GREEN: 28, RED: 160}

# The face, as (column, row) from the left eye, the right eye and the mouth's left end.
EYES = {"open": ((0, 0), (0, 1)), "closed": ((-1, 1), (0, 1), (1, 1)), "happy": ((0, 0), (-1, 1), (1, 1))}
SMILE = ((0, 0), (5, 0), (1, 1), (2, 1), (3, 1), (4, 1))
MOUTH = {"smile": SMILE, "laugh": SMILE + ((1, 0), (2, 0), (3, 0), (4, 0)),
         "worried": ((1, 0), (2, 0), (3, 0), (4, 0), (0, 1), (5, 1))}
BROWS = ((4, 9), (5, 9), (6, 8), (13, 9), (12, 9), (11, 8))

WIDE, TALL = len(LOGO[0]), len(LOGO)
STAGE = 23  # while it works: the mascot, a gap of one, and a pile of blocks two wide
PILE_AT, PILE = 19, 16  # its first column; this many blocks of 2x2 are a whole step
HEAD = (13, 2)  # where a block sits while it is carried
HOP = 0.9  # seconds from the head to the pile
BLINKS = (2.0, 6.4, 9.2, 9.6, 14.1)  # in a round of 17 seconds, so it doesn't look like a clock
BUILD = 2.0  # seconds to draw itself


def figure(look: tuple = (0, 0), eyes: str = "open", mouth: str = "smile", leaf: int = 0, foot: int = 0,
           worried: bool = False, wide: int = WIDE) -> list:
    """The logo as rows of letters, with this face. look moves the face, foot lifts the left (1) or right (2) one."""
    grid = [list(row.replace("w", "d").ljust(wide, ".")) for row in LOGO]
    dx, dy = look
    for x in (5, 12):
        for px, py in EYES[eyes]:
            grid[11 + dy + py][x + dx + px] = "w"
    for px, py in MOUTH[mouth]:
        grid[14 + dy + py][6 + dx + px] = "w"
    if worried:
        for x, y in BROWS:
            grid[y + dy][x + dx] = "w"
    if leaf:
        for row in grid[:2]:
            row[7:14] = "." * 7
        for y in range(2):
            for x, c in enumerate(LOGO[y]):
                if c == "g":
                    grid[y][x + leaf] = "g"
    for side, x in ((1, 4), (2, 10)):
        if foot == side:
            grid[23][x] = grid[23][x + 2] = "."
    return grid


def blinking(now: float) -> bool:
    return any(0 <= now % 17 - at < 0.2 for at in BLINKS)


def drawing(part: float) -> list:
    """The mascot while it draws itself block by block from the feet, 0 to 1. The eyes open last."""
    order = sorted(((TALL - y) * 4 + (x * 7 + y * 5) % 11, x, y)
                   for y in range(TALL) for x in range(WIDE) if LOGO[y][x] != ".")
    shown = {(x, y) for _, x, y in order[:round(len(order) * min(part / 0.85, 1))]}
    grid = figure(eyes="closed" if part < 1 else "open")
    return [[c if (x, y) in shown else "." for x, c in enumerate(row)] for y, row in enumerate(grid)]


def happy(now: float) -> list:
    """Two small hops, then it stands and smiles. Two rows of air above it."""
    air, blank = [["."] * WIDE for _ in range(2)], "." * WIDE
    up = {1: 1, 2: 2, 3: 1}.get(int(now / 0.125) % 7, 0) if now < 14 * 0.125 else 0
    leaf = (0, 1, 0, -1)[int(now / 0.25) % 4] if now < 2 else 0
    grid = air + figure(eyes="happy", mouth="laugh", leaf=leaf)
    return grid[up:] + [list(blank) for _ in range(up)]


def worry(now: float) -> list:
    """It shakes its head once, then it looks down at what is written there."""
    dx = (0, -1, -1, 0, 1, 1, 0, -1, -1, 0)[min(int(now / 0.125), 9)] if now < 1.25 else 0
    return figure((dx, 0), "closed" if 1.4 <= now < 1.6 else "open", "worried", worried=True)


class Worker:
    """The mascot during a step. It is told how far the step is, and moves one block for every sixteenth of it."""

    def __init__(self) -> None:
        self.key, self.count, self.since = None, 0, -10.0

    def grid(self, now: float, key: str | None, part: float | None, row: int, carry: bool = False,
             check: bool = False, moves: bool = True) -> list:
        """part is how much of step key is done, or None if nobody knows; row is the line (0 to 11) its name is on.
        carry: blocks go over its head to the pile. check: the pile is full and is looked through. Without moves only
        the pile grows."""
        if key != self.key:
            self.key, self.count, self.since = key, int(PILE * (part or 0)), -10.0
        count = min(PILE, int(PILE * (part or 0) + 1e-9))
        if count != self.count:
            self.count, self.since = count, now if moves and count > self.count else -10.0
        moving, flight = now - self.since < HOP, (now - self.since) / HOP
        up = -1 if row < 4 else 1 if row > 7 else 0
        look = (0, 0) if moves and now % 9 < 1.6 else (2, up)
        foot = 0
        if carry and moves:
            foot = 1 + int(now / 0.5) % 2
        if moving and part is not None and not check:
            look = (2, -1 if flight < 0.5 else 1 if self.count < 6 else 0)
        elif check and part is not None:
            look = (2, -1 if part < 0.33 else 0 if part < 0.67 else 1)
        eyes = "closed" if moves and blinking(now) and not moving else "open"
        grid = figure(look, eyes, foot=foot, wide=STAGE)
        if part is None:
            return grid
        if check:
            for i in range(PILE):
                self.block(grid, *self.place(i), i)
            return grid
        for i in range(self.count - moving):
            self.block(grid, *self.place(i), i)
        if moving:
            self.block(grid, *self.path(flight, carry), self.count - 1)
        if carry and self.count < PILE and now - self.since > HOP + 0.4:
            fall = min(0, int((now - self.since - HOP - 0.4) / 0.125) - 4)
            self.block(grid, HEAD[0], HEAD[1] + min(0, fall), self.count)
        return grid

    @staticmethod
    def place(i: int) -> tuple:
        return PILE_AT + 2 * (i % 2), TALL - 2 - 2 * (i // 2)

    def path(self, flight: float, carry: bool) -> tuple:
        """Where the block is on its way to the pile."""
        x, y = self.place(self.count - 1)
        if carry and flight < 0.4:
            part = flight / 0.4
            return round(HEAD[0] + (x - HEAD[0]) * part), HEAD[1] - (1 if 0.2 < part < 0.8 else 0)
        part = (flight - 0.4) / 0.6 if carry else flight
        return x, round((y + 2) * part * part) - 2 if not carry else round(HEAD[1] + (y - HEAD[1]) * part * part)

    @staticmethod
    def block(grid: list, x: int, y: int, i: int) -> None:
        for py in (y, y + 1):
            for px in (x, x + 1):
                if 0 <= py < len(grid) and 0 <= px < len(grid[0]):
                    grid[py][px] = "yygr"[(i + i // 2) % 4] if i >= 0 else "y"


class Paint:
    def __init__(self, truecolor: bool) -> None:
        self.truecolor = truecolor

    def ink(self, rgb: tuple, layer: int = 38) -> str:
        return f"{layer};2;{rgb[0]};{rgb[1]};{rgb[2]}" if self.truecolor else f"{layer};5;{NEAREST[rgb]}"

    def bold(self, text: str) -> str:
        return f"\x1b[1m{text}\x1b[0m"

    def colour(self, text: str, rgb: tuple) -> str:
        return f"\x1b[1;{self.ink(rgb)}m{text}\x1b[0m"

    def cells(self, grid: list) -> list:
        """Two rows of letters become one line of (colour, half block)."""
        found = []
        for upper, lower in zip(grid[::2], grid[1::2]):
            line = []
            for a, b in zip(upper, lower):
                if a == b == ".":
                    line.append(("0", " "))
                elif b == "." or a == b:
                    line.append((f"0;{self.ink(INK[a])}", "\u2580" if b == "." else "\u2588"))
                elif a == ".":
                    line.append((f"0;{self.ink(INK[b])}", "\u2584"))
                else:
                    line.append((f"0;{self.ink(INK[a])};{self.ink(INK[b], 48)}", "\u2580"))
            found.append(line)
        return found

    def line(self, cells: list) -> str:
        text, now = "", ""
        for code, char in cells:
            text += ("" if code == now else f"\x1b[{code}m") + char
            now = code
        return text + "\x1b[0m"

    def picture(self, grid: list) -> list:
        return [self.line(cells) for cells in self.cells(grid)]

    def bar(self, part: float, columns: int) -> str:
        """The ground it stands on: how much of the whole installation is done."""
        done = round(columns * part)
        return f"\x1b[{self.ink(INK['g'])}m" + "\u2580" * done + f"\x1b[0;{self.ink(GREY)}m" + \
            "\u2594" * (columns - done) + "\x1b[0m"


def changes(paint: Paint, old: list, new: list) -> str:
    """What to write at the start of a line to turn the old cells into the new ones: only the part that differs."""
    differ = [i for i, (a, b) in enumerate(zip(old, new)) if a != b]
    if not differ:
        return ""
    first, last = differ[0], differ[-1]
    return (f"\x1b[{first}C" if first else "") + paint.line(new[first:last + 1])
