# WTerminal

WTerminal (`wterminal`) is a Linux terminal emulator with a Windows 11-inspired interface.
It uses GTK 3 and VTE.

## Features

- Tabs, split panes, multiple windows, search and command palette
- Windows 11 style tab strip, colors and settings UI
- Color schemes, actions and keybindings taken from Windows Terminal `defaults.json`
- Settings saved to `~/.config/wterminal/settings.json`

## Files

- `wt_terminal.cpp` - main application source
- `wt_schemes.h`, `wt_actions.h` - generated color schemes and actions
- `gen_wt_data.py` - regenerates the two headers from `assets/defaults.json`
- `assets/` - runtime assets (settings defaults, icons)
- `exe2deb.cpp` - tool that packages the binary into a `.deb`
- `build.sh` - builds the app, the packager and the `.deb`
- `dist/wterminal_0.1.0_amd64.deb` - packaged build
- `wt-terminal` - built binary

## Build

Needs `g++`, `pkg-config`, GTK 3, VTE 2.91, PCRE2, and `dpkg-deb` for packaging.

```sh
./build.sh
```

Run from the source folder:

```sh
WT_DATA_DIR="$PWD/assets" ./wt-terminal
```

Install the package:

```sh
sudo dpkg -i dist/wterminal_0.1.0_amd64.deb
wterminal
```

To regenerate the scheme and action headers:

```sh
python3 gen_wt_data.py assets/defaults.json .
```
