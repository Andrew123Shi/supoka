# Supoka: Support Card Exporter for Umamusume

**Supoka** is a [Hachimi Edge](https://hachimi.noccu.art/docs/) plugin for the Global Steam version of **Umamusume: Pretty Derby** that saves all of your owned support cards to a `.json` file. It records each card's level, limit breaks, EXP, and rarity, so you can import your whole collection into [Umadex](https://github.com/Andrew123Shi/Umadex) or any other tool without entering cards one by one.

Supoka only reads your support card data. It never changes anything in the game and never sends anything over the network.

## Installation

You need [Hachimi Edge](https://hachimi.noccu.art/docs/hachimi/installing-windows) installed first.

1. Download `supoka.dll` from the [latest release](https://github.com/Andrew123Shi/Supoka/releases/latest).
2. Put `supoka.dll` in the `hachimi` folder inside your game folder. By default this is `C:\Program Files (x86)\Steam\steamapps\common\UmamusumePrettyDerby\hachimi`.
3. Open `config.json` in that same folder and add the plugin to `load_libraries`, keeping any plugins you already have:

```json
"load_libraries": [
  "hachimi\\supoka.dll"
]
```

4. Save the file and restart the game.

## Usage

Supoka writes `supoka.json` to the `hachimi` folder automatically when you log in, and updates it whenever your cards change, such as after a scout, a level up, or a limit break. You can also open the Hachimi menu (Right Arrow by default) and click **Dump support cards** to save it on demand.

To use it in Umadex, open **My Support Cards** and choose `supoka.json` under **Import**.

## File format

```json
{
  "source": "supoka",
  "dumped_at": "2026-12-29T22:19:30",
  "count": 1,
  "cards": [
    {"support_card_id": 10001, "level": 35, "limit_break_count": 4, "max_level": 40, "exp": 24110, "rarity": 1, "chara_name": "Special Week", "title": "[Tracen Academy]"}
  ]
}
```

`limit_break_count` goes from 0 to 4, and `rarity` is 1 for R, 2 for SR, and 3 for SSR. `dumped_at` is in your local time.

## Troubleshooting

Check `supoka.log` in the `hachimi` folder. A line like `supoka loaded (4/4 hooks)` means the plugin started. If the log does not exist, Hachimi did not load the plugin, so double check the path in `config.json`. If a game update breaks the export, please open an issue.

## Building from source

Install [LLVM-MinGW](https://github.com/mstorsjo/llvm-mingw) so that `clang` is on your `PATH`, then run:

```
powershell -ExecutionPolicy Bypass -File build.ps1
```

This produces `supoka.dll` in the same folder.

## Acknowledgements

Thanks to the developers of [Hachimi Edge](https://hachimi.noccu.art/) for the plugin API that makes this possible.
