```
    ____  __                     _         ____  ______         _          ____           __        ____         
   / __ \/ /_  ____  ___  ____  (_)  __   / __ \/ ____/  ____ _(_)___     /  _/___  _____/ /_____ _/ / /__  _____
  / /_/ / __ \/ __ \/ _ \/ __ \/ / |/_/  / /_/ / /      / __ `/ / __ \    / // __ \/ ___/ __/ __ `/ / / _ \/ ___/
 / ____/ / / / /_/ /  __/ / / / />  <   / _, _/ /___   / /_/ / / /_/ /  _/ // / / (__  ) /_/ /_/ / / /  __/ /    
/_/   /_/ /_/\____/\___/_/ /_/_/_/|_|  /_/ |_|\____/   \__,_/_/\____/  /___/_/ /_/____/\__/\__,_/_/_/\___/_/     
    __                        __                          __               ______                                
   / /_  __  __   _________  / /_   _______  ______  ____/ /___ ___  __   / __/ /_  _____  _____                 
  / __ \/ / / /  / ___/ __ \/ __/  / ___/ / / / __ \/ __  / __ `/ / / /  / /_/ / / / / _ \/ ___/                 
 / /_/ / /_/ /  / /__/ /_/ / /_   (__  ) /_/ / / / / /_/ / /_/ / /_/ /  / __/ / /_/ /  __/ /                     
/_.___/\__, /   \___/ .___/\__/  /____/\__,_/_/ /_/\__,_/\__,_/\__, /  /_/ /_/\__, /\___/_/                      
      /____/       /_/                                        /____/         /____/                              
```

# Phoenix RC aio Installer

All-in-one content installer for the RC flight simulator **Phoenix RC** (versions 5.x and 6.0),
which is no longer maintained by its original developer.

The revived Phoenix download server holds a large part of the Phoenix legacy: about 1,900 models
(most of them collected and packed by rickp), 180+ scheme packs, 270 sites and the user guides.
Inside the simulator you can only download them one by one. This installer installs whole
categories at once – and the engine sound collection, which the simulator's download function
cannot install.

Maintained by cpt sunday flyer, who also runs the revived Phoenix RC online servers –
see [flugsimulatoren.ch](https://www.flugsimulatoren.ch/).

## Download and use

Download the ZIP from the [Releases](../../releases) page.

1. Close Phoenix RC.
2. Extract the ZIP and run `Phoenix RC aio Installer.exe`.
3. The installer reads the download catalog and shows it as a tree. For every category you see how
   many items it has, how many are already installed and how much is left to download.
4. Tick what you want and click **Install selected**. The free disk space and the estimated space
   needed are shown below the tree.
5. **Engine Sounds**: tick this entry to install the built-in engine sound collection
   (118 engines). Windows asks for administrator rights, because the sounds go into the Phoenix
   program folder. They are used by the models that need them.
6. **Phoenix Launcher 1.2**: the newest original launcher (`PhoenixRC.exe`) of the developer is built
   in as well. Many installations still run an older launcher from their CD or an older installer;
   tick this entry to update it (administrator rights needed). The old file is kept as
   `PhoenixRC.exe.orig`. Phoenix 4, where `PhoenixRC.exe` is the simulator itself, is left alone.

Already installed items are not downloaded again. You can cancel at any time and continue later.

## What it changes

- Models, schemes, sites and user guides go into `Documents\PhoenixRC`, exactly where the
  simulator's own download function puts them, and are added to
  `Documents\PhoenixRC\Downloaded\installed.dat` – so Phoenix shows them as installed.
- Engine sounds go into `resources\engines\...` and `resources\soundEffects\...` of every Phoenix
  installation found on the PC.
- The launcher update replaces an older launcher `PhoenixRC.exe` in Phoenix 5/6 installations with
  the newest original launcher 1.2 (the first original is kept as `PhoenixRC.exe.orig`; rename it
  back to undo).
- **Existing files are never overwritten.** If a model or site folder already exists (installed
  by hand, or another variant using the same folder), that package is skipped. Skipped packages
  are remembered in `%LOCALAPPDATA%\Phoenix RC aio Installer\skipped.txt`.
- Only a newer version of an already installed package replaces its own files, as Phoenix
  itself would do.
- Every package is first unpacked into a temporary folder and then moved into place in one step,
  so an interrupted installation never leaves half a model behind.
- Log: `%LOCALAPPDATA%\Phoenix RC aio Installer\install.log`.

## Updating old Phoenix versions

- **Phoenix 3 and 4** cannot reach today's servers. If the installer finds such an installation,
  it offers *Upgrade Phoenix 3/4 to 5.0.r*: it downloads the developer's original upgrade
  (ManualInstaller + 5 packages, about 975 MB, every block checked) and starts it. Follow its
  steps. The files are kept until the upgrade has worked, so an interrupted download continues.
- **Phoenix 5 and 6** update through the Phoenix launcher, one step at a time:
  5.0.x – 5.5.k get the update to **5.5.l** first. Once on 5.5.l, the launcher offers **6.0.i**.
  That second step is optional: 5.5.l and 6.0.i cannot fly together online, so everybody can
  decide for himself. The installer shows the installed version of every Phoenix it finds.

Nothing is sent anywhere except the normal download requests to the Phoenix download server
(the same requests the simulator makes).

## Command line

    "Phoenix RC aio Installer.exe" [/server host[:port]]
    "Phoenix RC aio Installer.exe" /cli <logfile> ["Category>Subfolder"]

`/cli` runs without a window: it writes a catalog summary to the log file and, with a folder path,
installs that folder (for testing).

### Virus warnings
The installer is new and not yet code-signed. Some virus scanners and browsers may warn about
it. The full source code is in this repository. Windows SmartScreen may also warn when you start
it: *More info → Run anyway*.

## Building

Windows 64-bit, built with MinGW-w64 (posix threads, C++17) and zlib. The network part needs
RakNet with the wire format of the original Phoenix servers (RakNet 3.82); it is not part of this
repository.

## Credits

- **rickp** – packed and sorted almost 1,900 models and the engine sound collection.
- The authors of all models, schemes and sites in the catalog.
- Phoenix RC by Runtime Games Ltd. This is an independent community project; it does not modify
  any Phoenix program file.

## License

MIT – see [LICENSE](LICENSE). The content installed from the download server, the built-in
engine sounds and the built-in original Phoenix launcher belong to their authors.
