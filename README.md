# trvisionmaxd

trvisionmaxd is a Linux program that drives the screen on the
**Thermalright Peerless Assassin 120 Vision Max** CPU cooler. The screen
shows a theme, which can include a clock and live readings from your
computer: CPU, memory, and GPU load, temperatures, and disk and network
speeds. Each theme picks which readings to show on top of a colored
background, a picture, or a looping video.

Thermalright's own program for the screen, TRCC, only runs on Windows.
trvisionmaxd does the same job on Linux for this one cooler.

**trvisionmaxd is an independent project. It is not affiliated with,
endorsed by, or supported by Thermalright. Product names and trademarks
belong to their owners, and this project uses those names only to
identify the hardware it works with.**

![The nine themes that come with trvisionmaxd](docs/images/themes.jpg)

- **Nine simple demo themes come with this program.** Three have still
  backgrounds and six have animated backgrounds. A script in this
  project, [tools/themegen/gen.py](tools/themegen/gen.py), generated
  every picture and video.
- **You can make your own themes.** A theme is a folder with a short text
  file in it.
- **The program is light on your computer in most operating modes.**
  The program runs as its own restricted user account. How much CPU the
  program uses depends on the theme, and [How it works](#how-it-works)
  explains why:
  - A theme with a still background uses under half a percent of one
    CPU core.
  - A theme with an animated background and no widgets also uses under
    half a percent of one CPU core.
  - A theme with an animated background and overlaid widgets uses 2 to
    5 percent of one CPU core, though this burden can be reduced by
    lowering the theme's frame rate with its `fps` setting.
- **No babysitting needed.** The program starts when the computer
  boots, waits for the cooler if the cooler isn't connected yet, and
  switches to the default theme if your chosen theme has a mistake.

**trvisionmaxd only works with the Peerless Assassin 120 Vision Max.** The
program checks which screen is connected and won't drive any other model.
While this code could be extended to support other coolers and displays, I
don't have any others on hand to try out. The code is released under the
MIT license, so feel free to fork it and have fun making it work with other
hardware.

## Other Thermalright coolers

trvisionmaxd supports one cooler. For other Thermalright screens on
Linux, try
[thermalright-trcc-linux](https://github.com/Lexonight1/thermalright-trcc-linux)
or
[linux-thermalright-lcd-control](https://github.com/rejeb/linux-thermalright-lcd-control).

## Contributing

Bug reports for existing features are very much appreciated, and so are
small improvements for the Peerless Assassin 120 Vision Max.

**Please don't send pull requests that add support for other displays to
this repo: I don't want to integrate anything that I can't personally
test.**

## Installing on Debian 13

Download the `.deb` file from the [Releases](../../releases) page, then
install it, using the file name of the version you downloaded:

```sh
sudo apt install ./trvisionmaxd_1.1.0_amd64.deb
```

There's nothing else to set up. Within a few seconds, the cooler's screen
switches to the `ridges` theme, and the screen comes back every time the
computer starts. The installer also prints a short guide to the next
steps.

The package installs the following:

- **A system service called `trvisionmaxd`.** The service starts right
  away and again every time the computer boots.
- **A system user, also called `trvisionmaxd`, that the service runs
  as.** The user exists only to run the service, and its only
  special access is to the cooler's screen. Removing the package leaves
  the user in place, as Debian packages normally do.
- **A device rule.** The rule lets the service, and whoever logs in at
  the desktop, use the cooler's screen, and keeps everyone else out.
- **A settings file and a themes folder.** Settings live in
  `/etc/trvisionmaxd/trvisionmaxd.conf`, and your own themes go in
  `/etc/trvisionmaxd/themes/`.
- **Two manual pages**, `man trvisionmaxd` and `man trvisionmaxd-theme`.

### Upgrading

Download the newer `.deb` file from the [Releases](../../releases) page
and install it the same way. For example, to upgrade to version 1.1.0:

```sh
sudo apt install ./trvisionmaxd_1.1.0_amd64.deb
```

The service restarts by itself on the new version. Your settings and
your own themes in `/etc/trvisionmaxd/` stay as they are.

To reinstall the version you already have, for example after building
the package again yourself without changing the version number, add
`--reinstall`:

```sh
sudo apt install --reinstall ./trvisionmaxd_1.1.0_amd64.deb
```

`trvisionmaxd --pick` saves your theme choice in
`/etc/trvisionmaxd/trvisionmaxd.conf`. If a new version also changes
that file, the installer asks which copy to keep. Answer `N` (the
default) to keep yours and your theme choice. The new version is saved
next to it as `trvisionmaxd.conf.dpkg-dist`.

If you use a different distribution, see
[Building from source](#building-from-source).

## Choosing a theme

Run this command:

```sh
sudo trvisionmaxd --pick
```

A menu lists the themes. As you move through the list, the cooler shows
each theme live. Press Enter to keep the highlighted theme: the menu
writes your choice to the `THEME=` line in
`/etc/trvisionmaxd/trvisionmaxd.conf` and restarts the service. Press
Esc to leave everything as it was.

| Theme | What it shows |
| --- | --- |
| `ridges` | The default theme: layered mountains at dusk, with the clock, CPU load, CPU temperature, and memory use. |
| `synthwave` | A striped sun over a neon grid, with a big clock and three bars. |
| `system` | A plain dashboard with all the main readings. |
| `nebula` | An animated background of violet gas clouds and stars. |
| `aurora` | An animated background of northern lights over a lake. |
| `warp` | An animated neon tunnel with a science-fiction readout. |
| `plasma` | An animated plasma that flows and changes color. |
| `lava` | An animated lava lamp with a giant CPU percentage. |
| `fireflies` | An animated scene of fireflies in a forest at dusk. |

You can also choose a theme by setting `THEME=` in
`/etc/trvisionmaxd/trvisionmaxd.conf` and then running
`sudo systemctl restart trvisionmaxd`.

## Making your own theme

The quickest way to start is to copy a packaged theme and edit the copy:

```sh
sudo cp -r /usr/share/trvisionmaxd/themes/ridges /etc/trvisionmaxd/themes/mine
sudoedit /etc/trvisionmaxd/themes/mine/theme.txt
```

Then run `sudo trvisionmaxd --pick` and choose your theme, and the cooler
shows your theme. After each later edit, run `sudo systemctl restart trvisionmaxd`
to show the change.

If the cooler shows the default theme instead of yours, your theme has a
mistake. `systemctl status trvisionmaxd` shows which line or widget has
the mistake.

A theme file names a background and then lists widgets, each placed in
percentages of the screen:

```
background = image background.jpg

[widgets]
clock = type=text field=time format="%-I:%M %p" x=5 y=5 w=90 h=12 shadow=#000000
cpu   = type=bar field=cpu.percent x=5 y=80 w=90 h=4 warn=75 crit=90
net   = type=graph field=net.rx_bps x=5 y=86 w=90 h=8 fill=#58a6ff
```

A widget can be text, a bar, a line graph, or a rectangle, and a rectangle
can be partly see-through. Text can use any font on your computer, and
readings can change color when they cross a warning level. The background
can be a color, a gradient, a picture, or a video in any format that
ffmpeg can play.

[docs/theme-format.md](docs/theme-format.md) explains everything a
theme can contain, including every reading a theme can show and where
each reading comes from. For a short reference in the terminal, run
`man trvisionmaxd-theme`. The command `trvisionmaxd --fields` prints
every reading with its current value.

## Troubleshooting

These commands answer the usual questions:

```sh
systemctl status trvisionmaxd       # Is the service running, and what did the service last report?
journalctl -u trvisionmaxd -b       # The service's full log since the computer started
lsusb -d 87ad:70db                  # Does the computer see the cooler?
```

Plug the cooler's USB cable into a USB 2.0 header on the motherboard. The manual page, `man trvisionmaxd`, explains the common
error messages.

GPU readings need either an NVIDIA GPU with NVIDIA's own driver, or an AMD
GPU. On a computer with only Intel graphics, the GPU readings stay blank.

The support for AMD GPUs, for Intel CPU temperatures, and for computers
with more than one GPU is untested on real hardware. The program is also
untested on any processor architecture other than amd64.

## Building from source

First, install the build dependencies. These are the package names on
Debian:

```sh
sudo apt install build-essential libusb-1.0-0-dev libjpeg-dev libfreetype-dev \
    libfontconfig-dev libavcodec-dev libavformat-dev libavutil-dev libswscale-dev \
    fonts-dejavu-core
```

Then build the program and run the tests. The tests don't need the
cooler.

```sh
make
make test
```

To build the Debian package, you also need `dpkg-dev` and `debhelper`.
The following command writes the `.deb` file to the parent folder:

```sh
dpkg-buildpackage -us -uc -b
```

To run the program straight from the source folder, without installing
the package, first give your user access to the cooler's screen. Save
this rule as `/etc/udev/rules.d/60-trvisionmaxd.rules`:

```
SUBSYSTEM=="usb", ENV{DEVTYPE}=="usb_device", ATTR{idVendor}=="87ad", ATTR{idProduct}=="70db", MODE="0660", TAG+="uaccess"
```

Then load the rule and start the program with one of the themes. Press
Ctrl-C to stop the program.

```sh
sudo udevadm control --reload-rules
sudo udevadm trigger --action=add --subsystem-match=usb
./trvisionmaxd --theme themes/nebula
```

The themes that come with trvisionmaxd use the DejaVu fonts. The
program finds fonts by name, so the themes
work on any distribution that has DejaVu installed (on Debian this is
the `fonts-dejavu-core` package).

A script, [tools/themegen/gen.py](tools/themegen/gen.py), generates the
themes' pictures and videos. The script needs `python3-numpy`,
`python3-pil`, and `ffmpeg`.

## How it works

The program talks to the cooler's screen over USB. The screen goes back
to its own logo if the screen doesn't receive a new picture for about two
seconds, so the program sends a fresh picture at least twice a second.

How much work the program does depends on the theme. These numbers were
measured on an AMD Ryzen 9 5900XT:

- **Still background.** Twice a second, the program draws the
  background and the widgets and compresses the result as a JPEG. A
  still theme uses under half a percent of one CPU core.
- **Animated background without widgets.** At startup, the program
  decodes the video once and stores every frame as a JPEG that is ready
  to send. After that, the program only sends the stored frames, which
  uses under half a percent of one CPU core.
- **Animated background with widgets.** The program writes the widgets
  into each stored frame before sending the frame. The program changes
  only the parts of the frame under the widgets. An animated theme with widgets uses 2 to 5 percent of
  one CPU core, depending on how much of the screen the widgets cover.
  The program does this for every frame, so a lower frame rate uses less
  CPU. A theme's `fps` setting controls the frame rate.

## License

trvisionmaxd uses the MIT license. See [LICENSE](LICENSE).
