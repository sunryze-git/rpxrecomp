# Getting started

What to copy from your Wii U, where Cafe expects it, and how to get to a first game. Cafe comes with no
console files, so everything here comes from your own console.

| You bring | Section |
|---|---|
| A dump of the console's system files | [System files](#system-files) |
| The decrypted body of the console's `fw.img` | [Firmware](#firmware) |
| A decrypted dump of a game you own, whose ticket is in the system dump | [Games](#games) |

Nobody has checked the tools named below against Cafe from start to finish. The folders and checks come from
Cafe's own code, and what each tool does from its documentation and source.

> [!NOTE]
> Cafe is experimental. It was tried only with the files of an American console on system version 5.5.6, and
> [some games](titles.md) do not run yet.

## System files

You need a console that runs homebrew, such as [Aroma](https://aroma.foryour.cafe/). The
[Wii U Hacks Guide](https://wiiu.hacks.guide/) covers installing it.

Make a folder on your PC and copy these folders from the console into it, with everything inside them:

| Folder in the dump | On the console | In FTPiiU | Holds |
|---|---|---|---|
| `storage_mlc01/sys/title/00050010` | `/vol/storage_mlc01/sys/title/00050010` | `storage_mlc/sys/title/00050010` | The Wii U Menu and the system apps |
| `storage_mlc01/sys/title/00050030` | `/vol/storage_mlc01/sys/title/00050030` | `storage_mlc/sys/title/00050030` | The HOME Menu and other apps that open over a game |
| `storage_mlc01/sys/title/0005001b` | `/vol/storage_mlc01/sys/title/0005001b` | `storage_mlc/sys/title/0005001b` | Shared data, such as the system font |
| `system/title/00050010/1000400a` | `/vol/system/title/00050010/1000400a` | `storage_slc/title/00050010/1000400a` | The system libraries and `root.rpx`. No game can be compiled without them |
| `system/config` | `/vol/system/config` | `storage_slc/config` | The console's settings. Required |
| `system/rights` | `/vol/system_slc/rights` | `storage_slc/rights` | The tickets of your games. No game can be added without them |
| `system/proc/prefs` | `/vol/system/proc/prefs` | `storage_slc/proc/prefs` | Language, country and other preferences. Without it they start at their defaults |

**With `otp.bin` you need only the last three.** They come only from your console, and Cafe
[downloads](#download-with-your-consoles-keys) the rest and the firmware.

The folder you choose in Cafe is the one that holds `storage_mlc01` and `system`. If something is missing,
Cafe names it.

[FTPiiU](https://github.com/wiiu-env/ftpiiu_plugin) is a plugin that lets an FTP program on your PC read
these folders:

1. Install it as its page describes.
2. Open the plugin menu on the GamePad (L, down on the +Control Pad and -). Turn on **Allow access to system
   files**, which is off by default. The menu also shows the console's address and port.
3. Connect with an FTP program, without a name or password, and copy the folders in the table.
4. Turn the option off again.

> [!WARNING]
> Only copy from the console. Changing or deleting its system files can leave it unable to start.

The dump holds data that belongs to your console and your accounts. Do not share it.

## Firmware

`fw.img` is the software of the console's ARM processor. It is in the dump, in
`system/title/00050010/1000400a/code`, but [encrypted](https://wiiubrew.org/wiki/Boot_image), and Cafe cannot
use it like that. Cafe needs its **decrypted body**: the decrypted contents without the 0x200-byte header at
the start.

The [download](#download-with-your-consoles-keys) makes that file with the keys of your console. The project provides
no key.

Cafe checks the file you choose and says if it is still encrypted, still has its header or is something else.
It was tested only with the firmware of system version 5.5.6. With another one it warns you, and games may not
start.

## Download with your console's keys

Nintendo's update server still has the newest system titles, encrypted. With the keys of your console,
Cafe downloads and decrypts them, and the firmware body with them, when you [set it up](#set-up-cafe).

You need `otp.bin`, a 1024-byte copy of the console's OTP memory. The `nanddumper` step of the
[Wii U Hacks Guide](https://wiiu.hacks.guide/aroma/nand-backup.html) writes one to the SD card.

`rpxrecomp nus` does the same in a terminal:

```sh
rpxrecomp nus system --otp otp.bin --to my-dump --region usa
```

- **Result:** `my-dump` gets the first four folders of the [table above](#system-files), and `my-dump/fw-body.bin`.
  Choose both in Cafe.
- **Still needed from your console:** `system/config`, `system/rights` and `system/proc/prefs`. `--settings <folder>`
  copies them from a folder that has them.
- **An existing dump:** name it with `--to`. Titles that are complete and current stay. Others are replaced whole,
  including any that homebrew changed, so keep a copy if you need those. The region is then that of its Wii U Menu.
- **Region:** `jpn`, `usa` or `eur`. Choose that of your console.

`rpxrecomp nus title <title-id> --otp otp.bin --to updates` downloads one title, such as the newest update of a game
(`0005000e` and the last eight digits of the game's ID). Add the folder like a dumped one. It needs
[its ticket](#games) in the console storage too. Games and DLC that were sold cannot be downloaded. Dump those.

> [!WARNING]
> `otp.bin` holds the secrets of your console. Do not share it. `rpxrecomp` only reads it, prints none of it and
> sends it nowhere.

> [!NOTE]
> This was tested with the keys of one American console. The Japanese and European system titles were not tried.

## Games

Cafe adds games, updates and DLC as decrypted folders with `code`, `content` and `meta` inside.
[Dumpling](https://github.com/dumpling-app/dumpling) runs on the console and writes such folders to an SD card
or USB drive, for installed games and for discs. It puts them under `Games`, `Updates` and `DLCs`. Choose the
folder of one game, not `Games` itself. Images (`.wud`, `.wux`) and encrypted `.app` files do not work.

**Each game needs its ticket**, the console's record that you may play it. Cafe looks for it only in
`system/rights` of the system dump:

- Make the system dump after the game was installed on the console. For a game installed later, copy
  `system/rights` again and choose it under **Storage**, **Console files…**, **Game tickets**. Games, saves and
  settings stay.
- A `title.tik` in the game's folder is not used.
- Updates and DLC need tickets of their own.
- For a game you only have on disc, the console may not keep a ticket there. This has not been checked. If
  Cafe says that the storage has no ticket for the game, it cannot be added.

**Another version** of an installed game, update or DLC replaces the one you have, and your saves stay. Except
for DLC, Cafe then compiles the game again.

[Title compatibility](titles.md) lists the games that were tried.

## Set up Cafe

[Get Cafe](../README.md#quick-start) and open it. The empty library asks for what it needs:

1. **Console keys:** choose `otp.bin`.
2. **Settings and tickets:** choose the folder that contains `system/config` and `system/rights`.
3. **Download and create storage:** check the region and start. Cafe downloads about 700 MB, and creates the folder for
   your games, saves and settings. If you cancel or the connection breaks, the next try goes on from there.
4. **Add game…:** choose the game's folder. Cafe copies it and compiles it, which takes a while the
   first time. If you cancel the compile, the game stays in the library, and Play compiles it from the
   beginning.

If you have a full dump and a decrypted firmware file, choose **Use a full dump, without downloading** in place of
the first three.

The file dialogs open in your home folder. The AppImage uses your desktop's own where there is one.

**Stop game**, **Quit** and the window's close button ask before they end a running game, because progress
that is not saved is lost. Quitting also asks while Cafe copies or compiles.

After an update, Cafe can compile games and installed system apps again from the console storage.
Keep a backup of the dump if you want to reset the storage or restore missing files.

Games also read the firmware when they start. Cafe keeps its own copy, `firmware/fw-body.bin` in the console
storage, and uses it when your file is gone. It makes the copy once the firmware is known to work: it is the
tested one, or Cafe has compiled it. If you choose another firmware later, the copy stays until you press
**Replace copy** under **Console files…** on the Storage page. Cafe sends it nowhere and leaves it out of save
backups. Like the dump, do not share it, or a console storage that has it.

[Building and running](usage.md#first-time-setup) has the details of each step.
