"""Gives the scripts of Bully (SLUS-21269) their speed back above 30 pictures per second.

Nearly everything in the scripts goes by the clock of the game, but a few loops add a fixed amount in every turn and take one turn
per picture (`Wait(0)`): at 60 pictures they run twice as fast as they were made for. Edna gets angry in half the time in 2_S05,
the health comes back twice as fast in boxing, Jimmy spins in the clothes shops... These loops get a longer wait, `Wait(32)`: one
picture at 30 per second, two at 60, four at 120 and six at 180, so that they are right at all of them. Where a loop also looks for
the press of a button, which only lasts one picture, the amount is made smaller instead, for the pictures per second given.

The disc is not touched: this writes a copy of SCRIPTS.IMG with the changes, to be used in the place of the original one.

usage: python -I bully_60fps_scripts.py <folder with SCRIPTS.DIR and SCRIPTS.IMG> <folder for the corrections> [pictures per second, 60]
Then run the game with PS2X_DISC_FIXES=<folder for the corrections>.
"""
import os
import struct
import sys

SECTOR = 2048
WAIT = 32.0

# script: [(function, in the order of the file; what to change; where)]
CHANGES = {
    "1_06_01.lur": [(27, "wait", (280,))],         # the tramp flies away
    "2_S02.lur": [(46, "wait", (5,))],             # a car speeds up
    "2_S05.lur": [(32, "wait", (35,))],            # how angry Edna is
    "4_04.lur": [(39, "wait", (242,))],            # the camera moves along the funhouse
    "5_04.lur": [(47, "wait", (53,))],             # the fire of the gym appears and goes out
    "Boxing_util.lur": [(18, "wait", (508,))],     # the health that comes back while the other one is stunned
    "LibTagging.lur": [(10, "wait", (167,))],      # how long a cleaned tag takes to go
    "MGArcade.lur": [(3, "wait", (274,))],         # the background of the arcade machines turns
    "SchoolHallways.lur": [(9, "wait", (539, 568))],  # Jimmy turns in front of the mirror
    "LibClothing.lur": [(2, "less", (181,))],      # the same in the shops
    "StyleStores.lur": [(4, "less", (292,))],
    "Tattoos.lur": [(3, "less", (136,))],
    "MGSumo.lur": [(12, "less", (300, 306, 810))],  # letters that appear and go
}

OPCODES = ("MOVE LOADK LOADBOOL LOADNIL GETUPVAL GETGLOBAL GETTABLE SETGLOBAL SETUPVAL SETTABLE NEWTABLE SELF ADD SUB MUL DIV POW "
           "UNM NOT CONCAT JMP EQ LT LE TEST CALL TAILCALL RETURN FORLOOP TFORLOOP TFORPREP SETLIST SETLISTO CLOSE CLOSURE").split()
FIRST_CONSTANT = 250  # an operand of nine bits from here on is a constant


class Chunk:
    """A compiled Lua 5.0 script with numbers of four bytes: where the constants and the instructions of every function are."""

    def __init__(self, data):
        assert data[:4] == b"\x1bLua" and data[4] == 0x50, "not a Lua 5.0 script"
        self.data = data
        self.at = 6
        sizes = data[6:14]
        self.at = 14 + sizes[-1]
        assert sizes[-1] == 4, "numbers of another size"
        self.functions = []
        self.function()
        self.end = self.at

    def byte(self):
        self.at += 1
        return self.data[self.at - 1]

    def word(self):
        self.at += 4
        return struct.unpack_from("<i", self.data, self.at - 4)[0]

    def string(self):
        size = self.word()
        self.at += size
        return self.data[self.at - size:self.at - 1].decode("latin1") if size else None

    def function(self):
        me = {}
        self.functions.append(me)
        self.string()
        self.at += 8  # first line, upvalues, parameters, varargs, stack
        lines = self.word()
        self.at += 4 * lines
        for _ in range(self.word()):
            self.string()
            self.at += 8
        for _ in range(self.word()):
            self.string()
        me["count_at"] = self.at
        me["constants"] = []
        for _ in range(self.word()):
            kind = self.byte()
            if kind == 4:
                me["constants"].append(self.string())
            elif kind == 3:
                self.at += 4
                me["constants"].append(struct.unpack_from("<f", self.data, self.at - 4)[0])
            else:
                me["constants"].append(None)
        me["constants_end"] = self.at
        for _ in range(self.word()):
            self.function()
        size = self.word()
        me["code_at"] = self.at
        me["code"] = list(struct.unpack_from("<%dI" % size, self.data, self.at))
        self.at += 4 * size


def change(name, data, index, what, places, pictures):
    """The script with a new constant in one of its functions, used at `places`."""
    chunk = Chunk(data)
    function = chunk.functions[index]
    constants, code = function["constants"], list(function["code"])
    new = len(constants)
    value = None
    for at in places:
        word = code[at]
        operation = OPCODES[word & 63]
        if what == "wait":
            before = code[at - 1]
            assert operation == "LOADK" and OPCODES[before & 63] == "GETGLOBAL" and constants[before >> 6 & 0x3FFFF] == "Wait", (name, at)
            assert 0.0 <= constants[word >> 6 & 0x3FFFF] < WAIT, (name, at)
            value = WAIT
            code[at] = word & ~(0x3FFFF << 6) | new << 6
            continue
        assert operation in ("ADD", "SUB", "MUL") and FIRST_CONSTANT + new < 512, (name, at)
        shift = 15 if (word >> 15 & 511) >= FIRST_CONSTANT else 6
        less = constants[(word >> shift & 511) - FIRST_CONSTANT] * 30.0 / pictures
        assert value in (None, less), (name, at)
        value = less
        code[at] = word & ~(511 << shift) | (FIRST_CONSTANT + new) << shift
    result = bytearray(data)
    struct.pack_into("<%dI" % len(code), result, function["code_at"], *code)
    result[function["constants_end"]:function["constants_end"]] = struct.pack("<Bf", 3, value)
    struct.pack_into("<i", result, function["count_at"], new + 1)
    changed = Chunk(bytes(result))
    assert changed.end == chunk.end + 5 and changed.functions[index]["constants"][:-1] == constants
    return bytes(result[:changed.end])


def main():
    source, target = sys.argv[1:3]
    pictures = float(sys.argv[3]) if len(sys.argv) > 3 else 60.0
    directory = open(os.path.join(source, "SCRIPTS.DIR"), "rb").read()
    image = bytearray(open(os.path.join(source, "SCRIPTS.IMG"), "rb").read())
    pending = dict(CHANGES)
    for entry in range(0, len(directory), 32):
        sector, sectors = struct.unpack_from("<II", directory, entry)
        name = directory[entry + 8:entry + 32].split(b"\0")[0].decode("latin1")
        if name not in pending:
            continue
        begin, room = sector * SECTOR, sectors * SECTOR
        data = bytes(image[begin:begin + room])
        for index, what, places in pending.pop(name):
            data = change(name, data[:Chunk(data).end], index, what, places, pictures)
        assert len(data) <= room, name + " does not fit"
        image[begin:begin + room] = data.ljust(room, b"\0")
        print("%-20s %d bytes free" % (name, room - len(data)))
    assert not pending, "not found: %s" % ", ".join(pending)
    os.makedirs(os.path.join(target, "SCRIPTS"), exist_ok=True)
    with open(os.path.join(target, "SCRIPTS", "SCRIPTS.IMG"), "wb") as file:
        file.write(image)


if __name__ == "__main__":
    main()
