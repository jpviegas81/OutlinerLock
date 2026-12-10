# Outliner Lock

An Unreal Engine 5 editor plugin that adds a padlock column to the level Outliner, next to the eye icons.

- **Click a padlock** and that actor ignores viewport clicks and box selects (a background sky sphere, a big floor, a volume...). You can still pick it in the Outliner.
- **Drag down the column** to lock or unlock every row you pass, like the eye column.
- **Click the padlock on a selected row** and all selected rows change.
- **A folder's padlock** locks or unlocks everything inside it, sub-folders too.
- The lock is **saved with the level** (an `OutlinerNoPick` actor tag) and **Ctrl+Z** undoes it.
- Bonus: when you scroll inside an open folder, the Outliner pins the folder at the top. **Click that pinned folder to collapse it.**

Editor-only: nothing ends up in packaged games.

## Install

**Prebuilt (UE 5.8, Windows, no Visual Studio needed):** download the zip from [Releases](../../releases), close Unreal, and unzip it into your project's `Plugins` folder so you get `Plugins/OutlinerLock/OutlinerLock.uplugin`. Open the project and check it's enabled under *Edit > Plugins*.

**From source (any recent UE 5 version):** clone this repository into `<YourProject>/Plugins/OutlinerLock` and open the project; Unreal offers to build it (needs Visual Studio with the C++ game development workload).

## How it works

A locked actor's primitive components are set to not selectable, so they make no hit proxy and viewport clicks go through them. Box selects are filtered: locked actors are deselected when the selection comes from a viewport, so Outliner picks still work.

## License

MIT, see [LICENSE](LICENSE).
