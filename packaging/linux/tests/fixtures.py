"""Small executable inputs following src/rpx.rs, src/iosu.rs and tests/setup_test.py."""

from struct import pack


def elf(machine, entry, phnum=0, shoff=0, shnum=0):
    return pack(
        ">16sHH5I6H",
        b"\x7fELF\x01\x02\x01",
        2,
        machine,
        1,
        entry,
        52 if phnum else 0,
        shoff,
        0,
        52,
        32,
        phnum,
        40,
        shnum,
        shnum and 2,
    )


def rpx():
    entry = 0x02000000
    text = pack(">II", 0x38600000, 0x4E800020)  # li r3,0 / blr
    names = b"\0.text\0.shstrtab\0"
    data = text + names + bytes(96)
    return (
        elf(20, entry, shoff=52 + len(data), shnum=4)
        + data
        + bytes(40)
        + pack(">10I", 1, 1, 6, entry, 52, len(text), 0, 0, 4, 0)
        + pack(">10I", 7, 3, 0, 0, 52 + len(text), len(names), 0, 0, 1, 0)
        + pack(">10I", 0, 0x80000004, 0, 0, 52 + len(text) + len(names), 96, 0, 0, 4, 0)
    )


def firmware():
    entry = 0x05000000
    note = bytes(12) + pack(">4I", 11, 1, 9, entry)  # MCP launch
    return (
        bytes(0x604)
        + elf(40, entry, phnum=2)
        + pack(">8I", 4, 116, 0, 0, len(note), len(note), 0, 4)
        + pack(">8I", 1, 116 + len(note), entry, entry, 4, 4, 0x100005, 4)
        + note
        + pack(">I", 0xE12FFF1E)
    )  # bx lr


def populate(base):
    for name in ("dump/system/title/00050010/1000400a/code/root.rpx", "Game Folder/code/game.rpx"):
        path = base / name
        path.parent.mkdir(parents=True)
        path.write_bytes(rpx())
    (base / "fw body.bin").write_bytes(firmware())
    (base / "dump/storage_mlc01/sys/title").mkdir(parents=True)
    (base / "Game Folder/code/app.xml").write_text("<app><title_id>0005000012345678</title_id></app>")
