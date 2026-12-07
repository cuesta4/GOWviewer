# GOW Texture Viewer

Read-only WAD/DDS metadata browser and texture dumper for God of War III Remastered assets.
The GUI opens WADs lazily and loads thumbnails asynchronously. The CLI scans all
metadata immediately for scripting and analysis.

## Build

Run `build_no_close_on_error.bat`. It initializes the local EWDK/Windows SDK environment and builds with CMake and Ninja.

Outputs:

```text
Build/Release/gowtex.exe
Build/Release/GOW Texture Viewer.exe
```

## CLI

```text
gowtex list
gowtex list --format csv > textures.csv
gowtex dump --wad BAS100.WAD --name TX9ACE0393.589638EE.dds --output dump
gowtex dump --wad ORIGINAL/COSTUMEIMAGES.WAD --all --output dump
```

`list` recursively scans every WAD and defaults to complete JSONL. `dump` always
requires one explicit `--wad`; use `gowtex dump --help` for selectors and output
formats.

Browsing and listing do not create caches, settings, logs, or temporary files.
The application writes only after an explicit dump request.

## GUI loading model

The initial screen enumerates WAD filenames only. Selecting a WAD maps and parses
that WAD on a worker thread. Visible thumbnails are uploaded first, followed by
nearby and offscreen textures. Switching WADs invalidates queued work from the
previous selection.

## Supported textures

- DXT1 / BC1
- DXT5 / BC3
- RGBA8
- A8
- Mip chains, NPOT textures, and six-face cubemaps

