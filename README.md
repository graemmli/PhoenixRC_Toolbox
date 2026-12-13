```
    ____  __                     _         ____  ______   ______            ____
   / __ \/ /_  ____  ___  ____  (_)  __   / __ \/ ____/  /_  __/___  ____  / / /_  ____  _  __
  / /_/ / __ \/ __ \/ _ \/ __ \/ / |/_/  / /_/ / /        / / / __ \/ __ \/ / __ \/ __ \| |/_/
 / ____/ / / / /_/ /  __/ / / / />  <   / _, _/ /___     / / / /_/ / /_/ / / /_/ / /_/ />  <
/_/   /_/ /_/\____/\___/_/ /_/_/_/|_|  /_/ |_|\____/    /_/  \____/\____/_/_.___/\____/_/|_|
    __                        __                          __               ______
   / /_  __  __   _________  / /_   _______  ______  ____/ /___ ___  __   / __/ /_  _____  _____
  / __ \/ / / /  / ___/ __ \/ __/  / ___/ / / / __ \/ __  / __ `/ / / /  / /_/ / / / / _ \/ ___/
 / /_/ / /_/ /  / /__/ /_/ / /_   (__  ) /_/ / / / / /_/ / /_/ / /_/ /  / __/ / /_/ /  __/ /
/_.___/\__, /   \___/ .___/\__/  /____/\__,_/_/ /_/\__,_/\__,_/\__, /  /_/ /_/\__, /\___/_/
      /____/       /_/                                        /____/         /____/
```

# Phoenix RC Toolbox

Install, update, patch and uninstall the RC flight simulator **Phoenix RC** (versions 5.x and 6.0)
in one place. Phoenix is no longer maintained by its original developer; this is a community
tool by cpt sunday flyer, who also runs the revived Phoenix RC online servers – see
[flugsimulatoren.ch](https://www.flugsimulatoren.ch/).

**Version 1.0.4** – please report problems to martin@schraemli.com
or here on GitHub.

## Download and start

Download the ZIP from the [Releases](../../releases) page, extract it and run
`Phoenix RC Toolbox.exe`. Close Phoenix RC first. Everything else is downloaded when needed.

## What it does

The window shows what it found on your PC and only offers what fits:

| Your PC | Offered |
|---|---|
| No Phoenix | **Install Phoenix 5.5.l** or **Install Phoenix 6.0.i**: downloads the full installer from flugsimulatoren.ch, checks every file and starts the Phoenix setup. |
| Phoenix 3 or 4 | *Upgrade Phoenix 3/4 to 5.0.r* (the developer's original upgrade), then the steps below. |
| Phoenix 5.0.x – 5.5.k | *Update Phoenix to 5.5.l* (all official updates in one package). Downloads are offered from 5.5.l on. |
| Phoenix 5.5.l | Optional *Update Phoenix to 6.0.i*. 5.5.l and 6.0.i cannot fly together online, so it is your choice. |
| Phoenix 5.5.l / 6.0.i | The whole download catalog, engine sounds, launcher, Bugfix Patcher, Emu, uninstall. |

### Download catalog
The revived download server holds over 1,900 models (most of them collected and packed by
rickp), 180+ scheme packs, 270 sites and the user guides. Inside the simulator you can only
download them one by one; here you tick whole categories and click **Install selected**.
Already installed items are not downloaded again. You can cancel at any time and continue later.
Every block is checked while it arrives; a damaged block is fetched again on its own.

### Engine sounds
- **Engine Sounds** – the collection of 120 engines, which the simulator's download function
  cannot install (it goes into the Phoenix program folder; administrator rights needed).
  Since 1.0.3 it is no longer built into the exe: the Toolbox downloads it (165 MB) from
  www.flugsimulatoren.ch when you install the sounds, checks it (SHA-256) and keeps it for next time.

### Built in
- **Phoenix Launcher 1.2** – the newest original launcher of the developer, for installations
  that still run an older one (the old file is kept as `PhoenixRC.exe.orig`).
- **Bugfix Patcher** (Phoenix 5.5.l and 6.0.i) – the window of the
  [Phoenix RC BugfixPatcher](https://github.com/graemmli/PhoenixRC_BugFixPatcher): fixes ghost
  models and missing sticks after UAC prompts, the FPS drop of 6.0 in online mode and the
  XAudio sound crashes, and (new in 1.0.4) a security fix, recommended. Its fix DLL (X3DAudio1_7.dll 2.8, from the
  BugfixPatcher 1.1 release) is built in.
- **Emu** – lets Phoenix run with any joystick or USB transmitter instead of the Phoenix
  interface cable. It is *PhoenixEmu* by George Papadopoulos (`launcher.exe` +
  `phnxdll.dll`), integrated into the Toolbox. *Enable/Disable Emu...* sets it up as described in its
  readme (Simulator.exe becomes PhoenixRC.exe, the original PhoenixRC.exe becomes updates.exe,
  the Emu launcher runs as administrator) and can create a desktop shortcut "Phoenix RC (Emu)".
  Disabling restores the original files. Disable it before installing Phoenix updates.
- **Uninstall Phoenix...** – removes Phoenix completely: program folder, Phoenix Builder,
  `Documents\PhoenixRC` with all downloads, the setup's `_backup` folders, start menu entries,
  shortcuts and uninstall entries. Optionally your settings (transmitter profiles, options,
  logbook) are saved as a zip on the desktop first.

## What it changes

- Models, schemes, sites and user guides go into `Documents\PhoenixRC`, exactly where the
  simulator's own download function puts them, and are added to
  `Documents\PhoenixRC\Downloaded\installed.dat` – so Phoenix shows them as installed.
- Existing content is never overwritten: if a model or site folder already exists, that package
  is skipped (remembered in `%LOCALAPPDATA%\Phoenix RC Toolbox\skipped.txt`). Only a newer
  version of an installed package replaces its own files, as Phoenix itself would do.
- Phoenix updates, engine sounds, the launcher, the Bugfix Patcher and the Emu change the Phoenix
  program folder; Windows asks for administrator rights first.
- Log: `%LOCALAPPDATA%\Phoenix RC Toolbox\install.log`.

Connections: the Phoenix download server (catalog, content, updates – the same requests the
simulator makes) and www.flugsimulatoren.ch (Phoenix installers, engine sounds).
Nothing else is sent anywhere.

## Windows warnings

From version 1.0.1 the Toolbox is code-signed (publisher: *Open Source Developer Schraemli Martin*,
certificate by Certum). It asks for administrator rights, downloads and starts installers, and it
carries the fix DLL of the Bugfix Patcher, which loads into the simulator, so virus scanners and
browsers may still warn about it until it is better known. The source code of the Toolbox is in this
repository. If Windows SmartScreen appears: *More info → Run anyway*.

## Command line

    "Phoenix RC Toolbox.exe" [/server host[:port]]
    "Phoenix RC Toolbox.exe" /cli <logfile> ["Category>Subfolder"]

`/cli` runs without a window: it writes a catalog summary to the log file and, with a folder path,
installs that folder (for testing).

## Building

Runs on 64-bit Windows 7 SP1 to Windows 11. Built with MinGW-w64 (posix threads, C++17), zlib and WinHTTP. The network part
needs RakNet with the wire format of the original Phoenix servers (RakNet 3.82). Not part of this
repository: RakNet, the original launcher and the Emu files (resources in `app.rc`), and
`patcher.c` + the fix DLL from the BugfixPatcher repository. `sounds_list.h` (list, size and SHA-256 of the
engine sound package) is made with `python gen_sounds.py Engine_Sounds_Collection.pkg`.

## Credits

- **rickp** – packed and sorted most of the models.
- The authors of all models, schemes and sites in the catalog.
- **George Papadopoulos** – author of PhoenixEmu, integrated into the Toolbox.
- [RCGroups](https://www.rcgroups.com/simulators-172/) – home of the Phoenix community.
- Phoenix RC by Runtime Games Ltd.

## License

MIT – see [LICENSE](LICENSE). The content installed from the download server, the
engine sounds, the original Phoenix launcher and PhoenixEmu belong to their authors.
