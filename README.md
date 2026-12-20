# keyclick

A soft click sound on every physical key press, for X11 and Wayland desktops.
Useful on keyboards that give little feedback, like the thin keyboard covers of tablets.

- **X11:** reads XInput2 raw key events. Synthetic input (XTEST, used by on-screen keyboards)
  and `gpio-keys` (tablet buttons) make no click.
- **Wayland:** a client can't see other clients' key presses, so keyclick reads the keyboard's
  evdev node instead. That needs a udev rule (below). Only "a key went down" is used: key
  codes are looked at only to skip mouse buttons, and never stored or printed.
- **Sound:** the click is generated once and kept in PulseAudio's sample cache (works with
  PipeWire's PulseAudio server too). The audio device is kept awake while you type, and
  released 30 s after the last key so it can power down. The click plays with the media
  role "animation", so it is mixed in with music: with the "event" role that cached samples
  get by default, setups that duck music for event sounds (postmarketOS does) turn the
  music down on every key.

## Build and install

Needs libX11, libXi and libpulse (with headers), and a C compiler.

```sh
make
sudo make install                 # /usr/bin/keyclick, keyclick-toggle, two menu entries
sudo make install-autostart       # optional: on at login for every user by default
```

`PREFIX`, `DESTDIR`, `BINDIR`, `DATADIR` and `SYSCONFDIR` work as usual.
## Turning it on and off

Two menu entries (under Settings):

| Menu entry | Command | What it does |
|---|---|---|
| **Toggle key click** | `keyclick-toggle` | on/off right now, for this session only |
| **Key click at login** | `keyclick-toggle login` | start keyclick every time you log in, or stop doing so |

`keyclick-toggle status` prints both. The login switch is the standard XDG autostart file
`~/.config/autostart/keyclick.desktop`, so it is the same switch as the desktop's own autostart
settings (for example Xfce's Session and Startup → Application Autostart) and works in any
desktop that follows the XDG autostart spec. The toggle needs `pgrep` and, for its
notifications, `notify-send`.

## Wayland: give keyclick access to the keyboard

Normal users can't read `/dev/input/event*`. Give the user at the seat access to the one
keyboard you want clicks for: copy `contrib/70-keyclick.rules` to `/etc/udev/rules.d/`, put
your keyboard's name in it, then run `sudo udevadm control --reload && sudo udevadm trigger`.

Any program that user runs can then read that keyboard, the same as under X11. Don't match
every keyboard.

## Settings (environment variables)

| Variable | Default | Meaning |
|---|---|---|
| `KEYCLICK_VOLUME` | `0.4` | 0.0 to 1.0 |
| `KEYCLICK_FREQ` | `750` | pitch of the click, in Hz |
| `KEYCLICK_AWAKE` | `30` | seconds the audio device stays awake after a key press; negative = always |
| `KEYCLICK_BACKEND` | auto | `x11` or `evdev` (default: `evdev` when `WAYLAND_DISPLAY` is set) |
| `KEYCLICK_DEBUG` | unset | `1` prints a running press count (no key codes) |

## About

Written for the Microsoft Surface RT (Touch and Type Cover) and used there daily, but nothing
in it is specific to that tablet. Developed with the help of an AI assistant (Claude); reviewed
and tested by the author.

License: MIT.
