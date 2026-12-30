```                                                                        
                                                                        .-''''''-.
 ___  ___  ___  _____  ___  ___   ___  _____  ___ __   __ ___        .-'          '-.
| _ \| __|/ __||_   _|| _ \|_ _| / __||_   _||_ _|\ \ / /| __|     .' \\             '.
|   /| _| \__ \  | |  |   / | | | (__   | |   | |  \ V / | _|     /     \\  /\         \
|_|_\|___||___/  |_|  |_|_\|___| \___|  |_|  |___|  \_/  |___|   ;        \\  \         ;
                                                                 |        / \\ \        |
         ___  _   _  ___  _     ___   ___  _  _   ___            ;       /____\\\       ;
        | _ )| | | ||_ _|| |   |   \ |_ _|| \| | / __|            \      |  []  \\     /
        | _ \| |_| | | | | |__ | |) | | | | .` || (_ |             '.    |______| \\ .'
        |___/ \___/ |___||____||___/ |___||_|\_| \___|               '-.          .-'
                                                                        '-......-'
```
Server plugin that stops players from placing structures on top of the spots that matter: spawn points,
beaver dams, mission/city/tribute terminals, supply drop points, orbital supply drops and element spots,
explorer notes, and custom locations. The map is scanned for those actors automatically; each zone
type has its own range, whitelist and message. There are no bypass lists.

**Last maintenance release before the server API's fmt/spdlog update.** Version 1.4 works on every API version and
fork that uses the old spdlog 0.16 / fmt 4.1, and stays available under Releases. The updated API is planned to keep
loading plugins built for the old one. Once the next version of this plugin is out, 1.4 is marked as deprecated and
gets no more patches.

| Folder | Game | Server API (submodule) |
|---|---|---|
| [`ASA`](ASA/README.md) | ARK: Survival Ascended | [AsaApi](https://github.com/bushome/AsaApi) at `ASA/extern/AsaApi` |
| [`ASE`](ASE/README.md) | ARK: Survival Evolved | [AseApi, Aquatica build](https://github.com/bushome/AseApi-Aquatica) at `ASE/extern/AseApi` |

Each folder is a self-contained Visual Studio solution. Clone with submodules:

```
git clone --recurse-submodules https://github.com/bushome/RestrictiveBuilding.git
```

or, in an existing clone:

```
git submodule update --init --recursive
```

The zone logic (`src/ZoneLogic.h`), the tests and the configs are the same in both folders; only
`src/Main.cpp` and the project files differ by API. Build and install steps are in each folder's README.

## Version 1.4

[Download](https://github.com/bushome/RestrictiveBuilding/releases/tag/v1.4). ASA and ASE. Existing configs and databases keep working.

- ASA: supply drop points are protected again. Versions 1.2 and 1.3 could not read them. `DestroyStuff` now also lists structures built on them since; check the list before using `confirm`.
- `DestroyStuff` does nothing while the plugin is turned off or its config could not be loaded.
- `Rescan` and `Reload` keep the beaver dams found earlier.
- The shipped `config.json` no longer writes every refused placement to the log (`LogBlockedPlacements`).

## Development

Developed with AI assistance (Claude Opus 5.5 and Codex GPT 6.2 Sol). Every change was reviewed and tested on a dedicated test server
before going live.
Work from 2026-12-21 onward uses Claude Opus 5.6 in place of Opus 5.5.

Coding conventions and the review and testing process: [bushome/standards](https://github.com/bushome/standards).
