<p align="center">
<img src="./assets/Liber.png" alt="Showcase" width="300"/>
</p>

<p align="center">
<img src="./assets/Title.png" alt="Showcase" width="150"/>
</p>

<p align="center">
  A book-style PDF reader for Linux, written in C with GTK3 and Poppler.
</p>

## Features

- Two-page spread with a page-turn animation
- Zoom, clickable links, jump back
- Portable: no installation required, no configuration files written

<p align="center">
  <img src="assets/showcase.gif" alt="Liber demo" width="700">
</p>

## Portable release (x86_64)

Extract the archive and run:

```sh
tar xf Liber-1.0-linux-x86_64.tar.gz
cd Liber-1.0-linux-x86_64
./Liber document.pdf
```

Liber uses the system libraries, so GTK3 and Poppler must be installed:

```sh
sudo apt install libgtk-3-0t64 libpoppler-glib8t64
```

The icon is read from `assets/Liber.ico`. Window transparency requires a compositor (GNOME and KDE include one; otherwise use e.g. `picom`).

## Build from source (Debian 13)

```sh
sudo apt install build-essential pkg-config libgtk-3-dev libpoppler-glib-dev
make
./Liber document.pdf
```

When building from source, the icon is expected in `../assets/Liber.ico`.

`make install` adds Liber to the application menu (`make uninstall` removes it). `make release` builds the portable archive.

## Controls

| Action | Control |
|---|---|
| Turn page | click right or left, `←` `→`, `Space`, mouse wheel |
| First / last page | `Home` / `End` |
| Skip ahead or back | click on the grey page edge |
| Follow a link | click on it |
| Go back after a link | `b` or `Alt` + `←` |
| Zoom | `Ctrl` + wheel, `+` `-` |
| Reset zoom | `0` or `Esc` |
| Pan (when zoomed) | drag, mouse wheel |
| Move the window | drag the page |
| Resize | drag the bottom-right corner, or `Shift` + wheel |
| Full screen | `f` or `F11` |
| Title bar on / off | `d` |
| Open a PDF | `o` |
| Quit | `q` |

## Release notes

### 1.0

First release: book view with page-turn animation, zoom, links, transparent window, full screen, portable archive.

## License

Copyright © 2026 8192bits

Anyone may use, copy, modify and share Liber free of charge, under these conditions:

1. **Credit is required**: every copy or modified version must name "Det" as the original author and keep this license. Changes must be stated.
2. **No resale**: selling Liber or a modified version, alone or as part of a paid product, is forbidden.

The software is provided "as is", without warranty of any kind. The author is not liable for any damage arising from its use.

This license covers Liber's own code only. GTK and Poppler remain under their own licenses.
