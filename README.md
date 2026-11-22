# REMOVABLE ATTACHMENTS

Take an attachment you bought off at a weapon stash, and put it back on.

In the normal game every attachment you buy for a gun is always on. With this mod, on a gun's upgrade
page at a weapon stash, a bought attachment gets an **UNEQUIP** button and a removed one an **EQUIP**
button (it stays bought, so it costs nothing). The toggle key (Delete) does the same for the selected
attachment. The choice is kept for that gun type everywhere the game gives it to you.

Single player only: in a networked session every bought attachment is on, as normal.

Game versions: Ubisoft Connect. On any other version it changes nothing (see its log).

## Install

In [SCC Mod Manager](https://github.com/sccmods/modmanager), press **+** and pick **REMOVABLE ATTACHMENTS**.

## Notes

- [bench-upgrades](https://github.com/sccmods/notes/blob/main/bench-upgrades.md)

## Build

Clone [sccmods/modmanager](https://github.com/sccmods/modmanager), run `clone.bat` (puts this repo in
`mods\Attachments\`), then `build.bat Attachments`. Needs Visual Studio 2022+ with the x86 C++ tools.
