# cppwm

A tiling window manager for Linux and X11 with tags, side-by-side columns, master-and-stack tiling, floating and monocle layouts, and multi-monitor support. This C++26 port of the Crystal WM uses Xlib directly. The implementation and compile-time configuration are in [src/cppwm.cpp](src/cppwm.cpp).

## 1. Install and build

Use a compiler that accepts `-std=c++26`. On Ubuntu or Linux Mint with Clang 20 available, install the build and runtime packages.

```sh
sudo apt install build-essential clang-20 pkg-config libx11-dev libxrandr-dev libxinerama-dev libxft-dev fonts-dejavu-mono \
  suckless-tools alacritty pulseaudio-utils x11-utils
```

From the project directory:

```sh
make CXX=clang++-20
```

## 2. Add cppwm to the LightDM login screen

From the project directory, install the binary and create the X11 session entry.

```sh
sudo install -Dm755 bin/cppwm /usr/local/bin/cppwm
sudo tee /usr/share/xsessions/cppwm.desktop >/dev/null <<'EOF'
[Desktop Entry]
Name=cppwm
Exec=/usr/local/bin/cppwm
TryExec=/usr/local/bin/cppwm
Type=Application
EOF
```

Log out, choose **cppwm** in the login screen’s session menu, and sign in. Press **Super+Enter** to open Alacritty. To return to i3, press **Super+Shift+e**, confirm logout, and select **i3** at login.

## Start from a text console (optional)

With Xorg and `xinit` installed, log in on a text console and run this from the project directory.

```sh
startx "$PWD/bin/cppwm"
```

## Everyday shortcuts

| Shortcut | Action |
|---|---|
| Super+Enter / Super+d | Open Alacritty / open dmenu at the bottom of the screen |
| Super+h/j/k/l or Super+Arrow | Focus the tile to the left, below, above, or right |
| Add Shift to a directional shortcut | Swap the focused tile with its neighbor in that direction |
| Super+Ctrl+j/k / Super+Ctrl+Shift+j/k | Cycle focus / swap tiles in list order, wrapping at the ends |
| Super+1–9 or Super+0 | View tag 1–9 or 10. Add Shift to send the selected window there |
| Super+minus / Super+Shift+minus | View all tags / put the selected window on all tags |
| Super+Tab / Super+Shift+Tab | Switch to the previous tag view / send the selected window there |
| Super+f / Super+Shift+Space | Toggle fullscreen / toggle floating for the selected window |
| Super+Space | Switch focus between floating and tiled windows |
| Super+e | Select side-by-side columns (the default). New tiles open on the right |
| Super+t / Super+Ctrl+f / Super+m | Select master-and-stack / floating / monocle layout |
| Super+Shift+Enter | Promote a tile to the master area |
| Super+i / Super+Ctrl+d | Increase / decrease the number of master tiles |
| Super+Ctrl+h/l | Shrink / grow the master column by 10 percentage points |
| Super+, / Super+. | Focus the previous / next monitor. Add Shift to send the selected window there |
| Super+left drag / Super+right drag | Move / resize a window |
| Volume up/down, speaker mute, mic mute | Adjust volume by 10% or toggle the default output/input mute |
| Super+Shift+q / Super+Shift+e | Close the focused window / open the logout confirmation |

## Configure

- Edit the `config` namespace at the top of [src/cppwm.cpp](src/cppwm.cpp) for shortcuts, rules, borders, and bar settings. After rebuilding, LightDM users should repeat the `sudo install` command above and log back in.
- The bar uses Xft and defaults to `monospace:size=16`. Set `font` to another Fontconfig pattern to change it.
- The built-in status line shows used and total RAM, free disk space on `/`, one-minute load, and the local clock. Set `status_filesystem` to another mount point or set `show_system_status` to `false` to disable it. The X11 root window name, set with `xsetroot -name`, can override the status line.
- The terminal defaults to Alacritty. To use another installed terminal, set `DWM_TERMINAL` before starting the WM (for example, `export DWM_TERMINAL=xterm`).
- For a monitor-specific rule, get the monitor name with `xrandr --listmonitors` and use it in `config::rules`, for example `Rule{.app_class = std::regex{"^firefox$", std::regex::icase}, .tags = {2}, .monitor = "DP-1"}`.
