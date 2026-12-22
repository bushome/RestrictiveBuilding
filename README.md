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

## ASA 1.3 release

[Download ASA v1.3](https://github.com/bushome/RestrictiveBuilding/releases/tag/v1.3) — rebuilt against [AsaApi 3.0](https://github.com/bushome/AsaApi/releases/tag/v3.0). The published ASA ZIP matches the local package by SHA-256; its DLL reports file version `1.3.0.0`, product version `1.3`, and the bundled `PluginInfo.json` reports `1.3`.

- Coordinated ASA build/version update; no new plugin gameplay features are introduced by the version bump. Existing configs and databases should be retained.
- AsaApi's fork release is 3.0, but the plugin-facing API compatibility value remains 2.11. The plugin's existing minimum API requirement has not been raised by this version bump.
- The ASE version and its release cycle are separate from this ASA rebuild.
- Package integrity/version validation is not a substitute for individual live-server regression testing of the rebuilt plugin.

## Development

Developed with AI assistance (Claude Opus 5.5 and Codex GPT 6.2 Sol). Every change was reviewed and tested on a dedicated test server
before going live.
Work from 2026-12-21 onward uses Claude Opus 5.6 in place of Opus 5.5.

Coding conventions and the review and testing process: [bushome/standards](https://github.com/bushome/standards).
