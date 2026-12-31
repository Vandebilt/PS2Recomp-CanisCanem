#!/usr/bin/env python3
"""Puts together the folder that somebody with the disc of a game plays it from: the launcher, the recompiled game with the libraries that
it needs, and how to make the few files of the disc that have to be different (make_fixes.py). Nothing of the disc goes in it, which is
looked at when it is done; the program is the one of the game, translated.

    python package.py --game games/bully.txt --disc F:/ --launcher Launcher.exe --program ps2EntryRunner.exe --libraries <their folder>
                      [--fixes <PS2X_DISC_FIXES>] [--languages <PS2X_LANGUAGES>] [--icon <picture.ico>] --to <a new folder>

Only in Windows.
"""
import argparse
import ctypes
import hashlib
import pathlib
import random
import shutil
import struct
from ctypes import wintypes

import make_fixes

REDISTRIBUTABLE = "C:/Program Files/Microsoft Visual Studio/2022/*/VC/Redist/MSVC/*/x64/Microsoft.VC143.CRT"
ABOUT = """{title}
{line}

ESPAÑOL
1. Haz una copia ISO de tu disco de {title} para PlayStation 2 ({serial}).
2. Abre "{title}.exe", elige ese ISO (o arrástralo a la ventana) y pulsa Jugar.
La próxima vez se acuerda de él. En el juego, F4 enseña las teclas y F10 abre los ajustes.

Hace falta Windows 10 u 11 de 64 bits, un procesador con AVX2 y una tarjeta gráfica con Vulkan.
Las partidas y los ajustes se guardan aquí mismo, en la carpeta "player". Para una copia de seguridad, guarda esa carpeta;
si le pasas el juego a alguien, bórrala antes de tu copia.
Windows puede avisar la primera vez, porque el programa no está firmado.
El juego no viene en esta carpeta: hace falta tu propio disco.

ENGLISH
1. Make an ISO copy of your {title} disc for PlayStation 2 ({serial}).
2. Open "{title}.exe", choose that ISO (or drag it to the window) and press Play.
It remembers it from then on. In the game, F4 shows the keys and F10 opens the settings.

It needs Windows 10 or 11 (64 bits), a processor with AVX2 and a graphics card with Vulkan.
Saved games and settings are kept right here, in the folder "player". To back them up, keep a copy of it; before giving the
game to somebody else, take it out of your copy.
Windows may warn you the first time, because the program is not signed.
The game does not come in this folder: your own disc is needed.

PS2Recomp, https://github.com/ran-j/PS2Recomp (GPL-3.0)
"""


def libraries_of(path):
    """The names of the DLLs that a program or a library asks Windows for."""
    data = path.read_bytes()
    header = struct.unpack_from("<I", data, 60)[0]
    sections, optional = struct.unpack_from("<H", data, header + 6)[0], struct.unpack_from("<H", data, header + 20)[0]
    table = [struct.unpack_from("<8x4I", data, header + 24 + optional + 40 * i) for i in range(sections)]
    place = lambda address: next(address - first + start for size, first, length, start in table if first <= address < first + max(size, length))
    names = []
    for index, size, at in ((1, 20, 12), (13, 32, 4)): # those of always, and those that wait until they are used
        address = struct.unpack_from("<I", data, header + 24 + 112 + 8 * index)[0]
        entry = place(address) if address else 0
        while entry and struct.unpack_from("<I", data, entry + at)[0]:
            name = place(struct.unpack_from("<I", data, entry + at)[0])
            names.append(data[name:data.index(b"\0", name)].decode())
            entry += size
    return names


def set_icon(program, icon, name):
    """In the place of those that the program had with that name, which is a text or a number."""
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.LoadLibraryExW.restype = kernel.BeginUpdateResourceW.restype = wintypes.HANDLE
    kernel.LoadLibraryExW.argtypes = [wintypes.LPCWSTR, wintypes.HANDLE, wintypes.DWORD]
    kernel.FreeLibrary.argtypes = [wintypes.HANDLE]
    kernel.UpdateResourceW.argtypes = [wintypes.HANDLE, wintypes.LPVOID, wintypes.LPVOID, wintypes.WORD, wintypes.LPVOID, wintypes.DWORD]
    kernel.EndUpdateResourceW.argtypes = [wintypes.HANDLE, wintypes.BOOL]
    each = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HANDLE, wintypes.LPVOID, wintypes.LPVOID, wintypes.WORD, wintypes.LPVOID)
    kernel.EnumResourceLanguagesW.argtypes = [wintypes.HANDLE, wintypes.LPVOID, wintypes.LPVOID, each, wintypes.LPVOID]
    text = ctypes.create_unicode_buffer(name) if isinstance(name, str) else None
    name = ctypes.cast(text, ctypes.c_void_p) if text else name

    old, module = [], kernel.LoadLibraryExW(str(program), None, 2) # only to read it
    for kind, which in [(14, name)] + [(3, i) for i in range(1, 64)]:
        kernel.EnumResourceLanguagesW(module, kind, which, each(lambda _, kind, __, language, ___, which=which: old.append((kind, which, language)) or True), None)
    kernel.FreeLibrary(module)
    data = icon.read_bytes()
    update, group = kernel.BeginUpdateResourceW(str(program), False), data[:6]
    done = bool(update)
    for kind, which, language in old:
        done = done and kernel.UpdateResourceW(update, kind, which, language, None, 0)
    for i in range(struct.unpack_from("<H", data, 4)[0]):
        entry = data[6 + 16 * i:22 + 16 * i]
        size, at = struct.unpack_from("<2I", entry, 8)
        done = done and kernel.UpdateResourceW(update, 3, i + 1, 0, data[at:at + size], size)
        group += entry[:12] + struct.pack("<H", i + 1)
    done = done and kernel.UpdateResourceW(update, 14, name, 0, group, len(group))
    if not done or not kernel.EndUpdateResourceW(update, False):
        raise ctypes.WinError(ctypes.get_last_error())


def look_for_the_disc(folder, disc, elf):
    """Stops when a file of the disc is in the folder, or data of its program in ours."""
    digest = lambda path: hashlib.sha256(path.read_bytes()).digest()
    sizes = {}
    for path in disc.rglob("*"):
        if path.is_file():
            sizes.setdefault(path.stat().st_size, []).append(path)
    files = [path for path in folder.rglob("*") if path.is_file()]
    for path in files:
        for other in sizes.get(path.stat().st_size, []):
            assert digest(path) != digest(other), f"{path} is {other}"
    program, chance = elf.read_bytes(), random.Random(1)
    blocks = [program[at:at + 32] for at in (chance.randrange(0x1000, len(program) - 32) for _ in range(400))]
    blocks = [block for block in blocks if len(set(block)) > 12][:200]
    for path in files:
        if path.stat().st_size > 50_000_000:
            data = path.read_bytes()
            found = sum(block in data for block in blocks)
            assert found == 0, f"{path} has {found} of {len(blocks)} pieces of the program of the disc"
    print(f"  {len(files)} files, {sum(path.stat().st_size for path in files) / 1e6:.0f} MB: none is of the disc, nor has it pieces of its program ({len(blocks)} looked for)")


if __name__ == "__main__":
    words = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    for word in ("game", "disc", "launcher", "program", "libraries", "to"):
        words.add_argument("--" + word, required=True, type=pathlib.Path)
    for word in ("fixes", "languages"):
        words.add_argument("--" + word, type=pathlib.Path)
    words.add_argument("--icon", type=pathlib.Path, default=pathlib.Path(__file__).parents[1] / "src" / "launcher.ico")
    given = words.parse_args()
    game = dict((part.strip() for part in line.split("=", 1)) for line in given.game.read_text("utf-8").splitlines() if "=" in line and line[0] != "#")
    elf = given.disc / game["program"]
    assert hashlib.sha256(elf.read_bytes()).hexdigest() == game["sha256"], "that is not the disc of this game"
    if given.to.exists():
        raise SystemExit(f"{given.to} is there already: say another folder, or take it away")
    own = given.to / "game"
    own.mkdir(parents=True)

    shutil.copyfile(given.launcher, given.to / f"{game['title']}.exe")
    shutil.copyfile(given.game, own / "game.txt")
    program = given.to / game["run"]
    shutil.copyfile(given.program, program)
    waiting = [program]
    while waiting:
        for name in libraries_of(waiting.pop()):
            source = next((path for path in given.libraries.iterdir() if path.name.lower() == name.lower()), None)
            if source is None and name.lower().startswith(("msvcp140", "vcruntime140")):
                source = max(pathlib.Path("C:/").glob(f"{REDISTRIBUTABLE[3:]}/{name}"))
            if source is not None and not (own / source.name).exists():
                shutil.copyfile(source, own / source.name)
                waiting.append(own / source.name)
    set_icon(program, given.icon, "GLFW_ICON") # the name that the window of the game looks for
    set_icon(given.to / f"{game['title']}.exe", given.icon, 1)
    folders = {name: folder for name, folder in (("fixes", given.fixes), ("languages", given.languages)) if folder}
    (own / "fixes.bin").write_bytes(make_fixes.make(given.disc, folders))
    serial = game["program"].replace("_", "-").replace(".", "")
    (given.to / "LEEME - README.txt").write_text(ABOUT.format(title=game["title"], line="=" * len(game["title"]), serial=serial), "utf-8-sig")
    shutil.copyfile(pathlib.Path(__file__).parents[2] / "LICENSE", given.to / "LICENSE.txt")
    look_for_the_disc(given.to, given.disc, elf)
