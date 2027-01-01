# Macro Editor (GTK4 / Linux)

A small GTK4 application for creating keyboard/input macros on Linux. Pick an
input device, choose the key to replay, set a delay, and optionally bind a
global hotkey to toggle the macro. The key is replayed through a virtual
`uinput` device, so it works no matter which window has focus.

![Linux](https://img.shields.io/badge/platform-linux-blue)

## Features

- Create, edit, enable/disable, and delete macros.
- Persists macros in `~/.config/macro-editor/macros.conf`.
- Replays keys in a background thread — the window never freezes.
- Global hotkeys to start/stop macros (X11).
- Asynchronous key capture: press the key on the target device to record it.
- Requests root privileges automatically (via `pkexec`, falling back to
  `sudo`) because writing `/dev/uinput` requires them, and restores the
  config file's original ownership afterwards.
- No external config/language dependencies beyond GTK4 and libevdev.

## Requirements

- Linux with a kernel supporting `uinput` (`/dev/uinput`).
- GTK4 (4.6 or newer) and GLib.
- libevdev 1.8 or newer.
- X11 libraries for global hotkeys (optional; hotkeys are stored on Wayland
  but can only be activated with the on-screen buttons there).
- A compiler and `pkg-config` to build.

On Debian/Ubuntu:

```
sudo apt install build-essential pkg-config libgtk-4-dev libevdev-dev libx11-dev
```

On Fedora:

```
sudo dnf install gcc make pkgconf-pkg-config gtk4-devel libevdev-devel libX11-devel
```

## Build and run

```
make
./macros
```

Or manually (the Makefile handles the X11 flags when available):

```
gcc -O2 -Wall -Wextra $(pkg-config --cflags gtk4 libevdev) macros.c \
    -o macros $(pkg-config --libs gtk4 libevdev) -pthread
```

The Makefile defines `HAVE_X11` automatically when the X11 headers are present;
without it the program still builds and runs, but global hotkeys are disabled.

## Usage

1. Launch the app. If it is not running as root it re-executes itself with
   elevated privileges (a polkit prompt or a sudo prompt may appear).
2. Click **New Macro**.
3. Choose the **device** to listen to (for example your keyboard), the **key**
   to replay (click *Choose…* and press it), the **delay in milliseconds**,
   and optionally a **hotkey** (click *Set…* and press the combination).
4. Click **Add**. The macro appears in the list; press **Start** (or use its
   hotkey) to replay the key repeatedly, and **Stop** to stop.
5. **Edit** changes any field; **Delete** removes a macro after confirmation.

Starting a macro requires write access to `/dev/uinput`. If you run with
`--no-elevate`, that step (and possibly reading the device) may fail.

## Options

```
--config PATH     Use a different configuration file.
--no-elevate      Do not re-exec with root privileges.
-h, --help        Show help.
--version         Show version.
```

## Configuration

The config is a GKeyFile stored at:

```
$XDG_CONFIG_HOME/macro-editor/macros.conf
# usually ~/.config/macro-editor/macros.conf
```

Each macro stores its device, keycode, delay, enabled state, and optional hotkey.
When elevated through `pkexec`/`sudo`, the config file (and its directory) are
chowned back to the invoking user so normal runs can update them.

## Hotkeys and Wayland

Global hotkeys use X11 passive grabs and therefore require an X11 session
(`DISPLAY` set and no `WAYLAND_DISPLAY`). On Wayland the compositor controls
input, so the app stores the hotkeys but you start/stop macros with the
**Start**/**Stop** buttons. Wayland global-shortcut portals could be added in
the future; they require per-shortcut user approval.

## Troubleshooting

- **"Cannot create a virtual input device"**: run as root (or a user in the
  `input` group with write access to `/dev/uinput`; the latter may require udev
  rules). Check that `/dev/uinput` exists and is writable.
- **Macro replays nothing**: the virtual device may be blocked by a keyboard
  layout/remap, or the keycode may not exist on the target device. Re-capture
  the key and confirm the device supports it.
- **Hotkey does nothing**: you are probably on Wayland, or another application
  already grabbed the combination. Check the status line.
- **Device list is empty**: check permissions on `/dev/input` (usually the
  `input` group) and that `/dev/input` exists.

## Development

- `make clean` removes the binary.
- The code keeps runtime state (threads, uinput fds) out of the config file and
  uses one thread per macro, waking every 10 ms to respect stop requests.
- Key capture and macro runtime run in worker threads; GTK is only touched on
  the main thread (via `g_idle_add`).