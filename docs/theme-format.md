# Theme format

A theme is a folder containing a `theme.txt` file, plus any picture,
video, or font the theme uses. The `theme.txt` file sets the background and
lists the widgets that sit on top of the background: text, bars, rectangles, and
graphs.

The screen is 480 pixels wide and 854 pixels tall. You position widgets
in percentages of the screen.

For a short reference in the terminal, run `man trvisionmaxd-theme`.

## Making your own theme

The easiest way to start is to copy one of the packaged themes and edit
the copy. Copy the whole folder, because a theme keeps its picture or
video in the same folder as `theme.txt`:

```sh
sudo cp -r /usr/share/trvisionmaxd/themes/ridges /etc/trvisionmaxd/themes/mine
sudoedit /etc/trvisionmaxd/themes/mine/theme.txt
```

Then run `sudo trvisionmaxd --pick` and choose your theme, and the cooler
shows your theme. After each later edit, run `sudo systemctl restart trvisionmaxd`
to show the change.

If the cooler shows the default theme instead of yours, your theme has a
mistake. `systemctl status trvisionmaxd` shows what's wrong and which
line or widget has the mistake.

Keep your themes in `/etc/trvisionmaxd/themes/`. Package upgrades never
change that folder, so your themes stay safe. Don't edit the packaged
themes in `/usr/share/trvisionmaxd/themes/`, because each upgrade
replaces them.

To see every reading your computer offers, with its name and current
value, run `trvisionmaxd --fields`. The list includes each drive and GPU
on your computer. Use a reading's name in a widget's `field=` setting,
such as `field=cpu.percent`. [Data fields](#data-fields) explains each
reading.

## An example

Here is a complete theme:

```
# hello - three bars, a clock, and a graph.

background = gradient #101a26 #0a0f14

[widgets]
panel = type=rect fill=#000000 opacity=40 x=3 y=4 w=94 h=30
cpu   = type=bar field=cpu.percent x=6 y=7  w=88 h=7 overlay=yes format=%.0f%% warn=75 crit=90
mem   = type=bar field=mem.percent x=6 y=16 w=88 h=7 overlay=yes format=%.0f%% fill=#58a6ff
gpu   = type=bar field=gpu.percent x=6 y=25 w=88 h=7 overlay=yes format=%.0f%% fill=#d2a8ff
clock = type=text field=time format="%-I:%M %p" x=10 y=44 w=80 h=12
cpu_t = type=text field=cpu.temp_package_c format="CPU %.0f°C" x=10 y=70 w=80 h=5 warn=75 crit=90
graph = type=graph field=cpu.percent min=0 max=100 x=6 y=80 w=88 h=14 fill=#4cd787
```

Because `panel` comes first in the list, the three bars sit on top of
the panel. The CPU bar and the temperature turn amber, then red, as the
readings climb.
On a computer without a supported GPU or temperature sensor, the `gpu`
bar and the `cpu_t` text don't appear.

## How the file is laid out

The file has two parts, separated by a line that reads `[widgets]`.

Settings for the whole theme go above the `[widgets]` line: a `background` line,
and optionally `font`, `clip`, and `fps` lines. The sections below explain
each one.

Each line below `[widgets]` defines one widget. A widget line starts with
a name, an equals sign, and then the widget's settings as `key=value` pairs
separated by spaces. The name is a label for your own use, and each widget
needs a different name. The daemon draws widgets from top to bottom, so
later widgets cover earlier ones.

A few more rules apply throughout the file:

- A line that starts with `#` is a comment. Comments can't go at the end
  of a line, because `#` also starts a color.
- The first line of the file should be a comment that names the theme's
  folder and describes the theme, such as `# mine - my own theme`. The
  theme picker shows the description. If you copied a packaged theme,
  change this line to your folder's name.
- If a value contains spaces, put the value in double quotes, as in
  `format="%a, %b %-d"`.
- Write colors as `#RRGGBB`, for example `#58a6ff`.

## The background

There are four kinds of background:

| Line | What it does |
| --- | --- |
| `background = color #0d1117` | Fills the screen with a single color. A theme with no background line uses the dark gray `#0d1117`. |
| `background = gradient #101a26 #0a0f14` | Blends from the first color at the top to the second at the bottom. Add `horizontal` at the end to blend from left to right instead. |
| `background = image background.jpg` | Shows a picture. Name the picture `background.jpg` and put the file in the theme's folder. The daemon scales the picture to fill the screen and crops what doesn't fit. A picture of at least 480×854 pixels stays sharp. |
| `background = video clip.mp4` | Plays a video on a loop. Any format that ffmpeg can read works. A plain file name means a file in the theme's folder. |

### Video backgrounds

At startup, the daemon decodes the whole video once and keeps the frames
in memory. Decoding the video up front makes playback
cheap from then on. While the daemon decodes the video, the cooler shows
a loading bar.

Short clips that loop seamlessly work best. Each frame takes about 30 to
40 KB of memory. The daemon caps a video's memory use at 1 GiB, and at
less on a computer with less memory: never more than a quarter of the
computer's memory, or half of the memory free when the video starts. If
the daemon can't open the video, or the video needs more memory than
the cap allows, the daemon logs the problem and uses a plain background
color instead. A `clip` line or a lower `fps` makes a long video fit.

The daemon turns phone videos upright, and crops every video to fit the
screen.

Two optional settings control how much of the video the daemon uses:

- A `clip` line plays only part of the file. For example,
  `clip = 0 - 2:00` plays the first two minutes. You can write times in seconds (`90`), as
  minutes and seconds (`1:30`), or as hours, minutes, and seconds
  (`1:30:00`). You can add up to eight `clip` lines, and the daemon plays
  the parts one after another in the order you list the `clip` lines.
- An `fps` line caps the frame rate. For example, `fps = 20` shows at
  most 20 frames per second. The video still plays at normal speed, just
  with fewer frames. Slow-moving videos look the same at 15 to 20 frames per second
  and use less memory and processing power.

## Fonts

A `font` line sets the font for all of the theme's text. Any widget can
use a different font with its own `font=` setting. Without a `font` line,
the theme uses DejaVu Sans Mono.

The simplest way to choose a font is by name, such as
`font = DejaVu Sans`. To use a bold or italic style, add the style after a colon:
`font = DejaVu Sans:bold`. Inside a widget, put names that contain spaces
in quotes: `font="DejaVu Sans:bold"`. Any font on your computer
works, and the command `fc-list : family` lists every installed font.
Font names work on every Linux distribution.

You can also use a font file that you put in the theme's folder, such as
`font = MyFont.ttf`. A font file in the theme's folder makes the theme
look the same on any computer, even one without the font installed.

The DejaVu Sans, DejaVu Sans Mono, and DejaVu Serif fonts are always
available, because the package installs the DejaVu fonts. If a theme
names a font that your computer doesn't have, the daemon uses the closest
match and notes the substitution in the log.

## Placing widgets

Four settings place each widget, all as percentages of the screen:

| Setting | Meaning |
| --- | --- |
| `x` | how far from the left edge the widget starts |
| `y` | how far from the top edge the widget starts |
| `w` | how wide the widget is |
| `h` | how tall the widget is |

For example, `x=5 y=5 w=90 h=10` makes a strip across the top of the
screen with a small margin. A widget has to fit on the screen, so `x + w`
and `y + h` can't go over 100.

Decimals work for finer placement. A height of `h=0.1` makes a line one
pixel thick, which works well as a divider.

## Widgets

Every widget needs a `type=` setting: `text`, `bar`, `rect`, or `graph`.

### Text

A text widget shows one of the [data fields](#data-fields), such as the
time or the CPU temperature, or a fixed piece of text that you write
yourself.

| Setting | What it does |
| --- | --- |
| `field` | The data field to show, such as `field=cpu.percent`. |
| `text` | Fixed text to show instead, such as `text="CPU"`. Use either `field` or `text`, not both. |
| `format` | How to write the value. For numbers, use a printf-style format containing one number: `format="CPU %.0f%%"` shows "CPU 42%". For the time, use an [strftime](https://man7.org/linux/man-pages/man3/strftime.3.html) format: `format="%-I:%M %p"` shows "2:05 PM". |
| `unit` | For the disk and network speeds, which the daemon measures in bytes per second. `unit=auto` picks a readable unit, such as "4.2 MB/s". You can also choose a fixed unit: `kb`, `mb`, or `gb` for bytes, `kib`, `mib`, or `gib` for binary bytes, or `mbit` or `gbit` for bits per second. |
| `fg` | The text color. The default is a soft white, `#e6e9f2`. |
| `bg` | A color to fill the widget's box behind the text. |
| `size` | The font size in pixels. Without a `size`, the daemon picks the largest of 16, 32, 48, or 64 pixels that fits in the box. For bigger text, set `size`. |
| `font` | A font for this widget only, chosen as described in [Fonts](#fonts). |
| `shadow` | A shadow color, which helps text stay readable over a busy picture or video. |
| `align` | Where the text sits in the box: `left`, `center`, or `right`. The default is `center`. |
| `ampm` | Set `ampm=small` to draw the AM or PM smaller than the time. The format needs `%p`, such as `format="%-I:%M %p"`. |
| `warn`, `crit` | Values at which the text turns amber or red. See [Warning colors](#warning-colors). |
| `fallback` | What to do when the value isn't available, for example a GPU reading on a computer without a supported GPU. With `fallback=hide`, the default, the daemon leaves the widget out. With `fallback=n/a`, the widget shows "n/a". |

### Bar

A bar widget fills from left to right in proportion to a value, such as
the CPU load.

| Setting | What it does |
| --- | --- |
| `field` | The value to show, which must be a number. |
| `min`, `max` | The values for an empty bar and a full bar. The defaults are 0 and 100, which suit percentages. |
| `fill` | The color of the filled part. |
| `track` | The color of the empty part. |
| `overlay` | Set `overlay=yes` to write the value on the bar. You can then use `format`, `size`, and `font` as you would for text. |
| `fg_bar`, `fg_bar_track` | The number's color over the filled part and over the empty part. Two colors keep the number readable as the bar fills in beneath the number. |
| `warn`, `crit` | Values at which the bar turns amber or red. |
| `fallback` | What to do when the value isn't available. With `fallback=n/a`, the daemon still draws the empty bar. |

### Rectangle

A `rect` widget is a plain colored rectangle. A rectangle works well as a panel
behind other widgets, or as a divider line.

| Setting | What it does |
| --- | --- |
| `fill` | The rectangle's color. |
| `opacity` | How solid the rectangle is, from 0 (invisible) to 100 (solid). A partly see-through panel behind text keeps the text readable while letting the background show through. |

### Graph

A graph widget draws a line showing how a value has changed recently,
with the newest reading on the right. The graph starts empty and adds a point
every half second.

| Setting | What it does |
| --- | --- |
| `field` | The value to graph, which must be a number. |
| `window` | How many seconds of history to show. The default is 60. |
| `min`, `max` | The range of the graph. Without `max`, the graph scales itself to fit the values on screen, which suits network and disk speeds. |
| `fg` | The color of the line. |
| `line` | The line's thickness in pixels. The default is 2. |
| `fill` | A color to shade the area under the line. |
| `opacity` | How solid the shading is, from 0 to 100. The default is 35. |
| `track` | A background color for the graph's box. |
| `warn`, `crit` | Values at which the line turns amber or red, so you can see when something ran hot. |

## Warning colors

Text, bar, and graph widgets can change color when a value gets too high.
Past the `warn` value the widget turns amber, and past the `crit` value
the widget turns red. For example, `warn=75 crit=90` suits a temperature. You can choose
different colors with `warn_color=` and `crit_color=`.

Some values, such as free memory, are a problem when the value gets too
low. For a low-is-bad value, set `warn` higher than `crit`, as in
`field=mem.free_gib warn=4 crit=1.5`. The value then turns amber below
4 GiB and red below 1.5 GiB.

## Data fields

A data field is a reading that a widget can show, picked with the
widget's `field=` setting. Fields hold plain numbers: bytes per second,
degrees Celsius, percent, or gibibytes. A widget's `format=` and `unit=`
settings decide how the number looks on the screen.

To see every field with the current reading on your computer, run:

```sh
trvisionmaxd --fields
```

| Field | What the field holds |
| --- | --- |
| `time` | The current time. A widget's `format=` setting chooses how the time looks, such as `%-I:%M %p`. |
| `uptime` | How long the computer has been running, such as `1d 02:14`, or `00:14:22` when the computer has been on for less than a day. |
| `cpu.percent` | How busy the CPU is, from 0 to 100, across all cores. |
| `cpu.load1`, `cpu.load5`, `cpu.load15` | The system's load average over the last 1, 5, and 15 minutes. |
| `cpu.temp_package_c` | The CPU's overall temperature, in °C. |
| `cpu.temp_max_c` | The temperature of the hottest part of the CPU, in °C. |
| `mem.percent` | How much of the memory is in use, from 0 to 100. |
| `mem.free_gib` | How much memory is still available, in GiB. |
| `mem.total_gib` | How much memory the computer has, in GiB. |
| `disk.read_bps`, `disk.write_bps` | How fast the computer is reading from and writing to its drives, in bytes per second. |
| `disk.temp_c` | The temperature of the hottest drive, in °C. |
| `disk.NAME.temp_c` | The temperature of one drive, in °C. NAME is the drive's name as the `lsblk` command shows the name, such as `disk.nvme0n1.temp_c` or `disk.sda.temp_c`. |
| `net.rx_bps`, `net.tx_bps` | How fast the computer is receiving and sending network data, in bytes per second. |
| `gpu.percent` | How busy the main GPU is, from 0 to 100. |
| `gpu.temp_c` | The main GPU's temperature, in °C. |
| `gpu.vram_gib` | How much of the main GPU's memory is in use, in GiB. |
| `gpu.N.percent`, `gpu.N.temp_c`, `gpu.N.vram_gib` | The same three readings for GPU number N. Numbering starts at 0, so `gpu.1.temp_c` is the second GPU's temperature. |

One GiB, or gibibyte, is 1024 × 1024 × 1024 bytes.

### The main device, or a particular one

The drive and GPU fields come in two forms. `disk.temp_c` and the
`gpu.` fields without a number describe the main device, so those fields
work on any computer. Use the main-device fields in themes you plan to
share. The fields
with a drive name or a GPU number watch one particular device, which
lets a theme show several drives or GPUs side by side.

`trvisionmaxd --fields` lists each GPU's number next to the GPU's model,
and the name of each drive:

```
gpu.0.percent          9.00             NVIDIA GeForce RTX 5080
gpu.0.temp_c           57.00
gpu.0.vram_gib          3.88
disk.nvme0n1.temp_c    45.85
disk.nvme1n1.temp_c    42.85
```

A theme can name a device that the computer doesn't have. The theme
still loads, and the widget follows its `fallback=` setting. A graph
leaves a gap where a reading is missing.

GPU numbers start with NVIDIA cards, in the order the `nvidia-smi`
command lists them. AMD cards come next, ordered by the slot each card
sits in. The main GPU is the first NVIDIA card. A computer without an
NVIDIA card uses the AMD card with the most video memory as the main
GPU, so a graphics card wins over the graphics built into the processor.

GPU numbers and drive names stay the same when the computer restarts. If
you add, remove, or move a drive or a graphics card, the numbers and names
can change, so run `trvisionmaxd --fields` again afterwards.

### How often readings change

The daemon takes a new reading of every field twice a second. The CPU
load and the disk and network speeds are averages over the last two
seconds, so the numbers update twice a second and change smoothly.

Drive temperatures are the exception. The daemon reads them every two
seconds.

The disk and network speeds only count real hardware, so the daemon
never counts the same data twice:

- **Disks:** the daemon counts whole physical drives, such as `sda` or
  `nvme0n1`. The daemon skips partitions, loop devices, encrypted and LVM
  volumes, software RAID, and `zram`, because the activity on those
  devices already shows up on a physical drive.
- **Network:** the daemon counts network cards, Wi-Fi, USB tethering, and
  a virtual machine's network card. The daemon skips the loopback
  interface, bridges, Docker networks, and VPN tunnels. Traffic on those
  interfaces either never leaves the computer or already shows up on the
  physical card the traffic passes through.

### Where the readings come from

**CPU temperature.** The daemon reads the CPU's temperature sensor
through the Linux kernel: the `k10temp` driver on AMD processors, and the
`coretemp` driver on Intel processors. `cpu.temp_max_c` is the highest
reading of every sensor on the CPU, including each core. On a computer
with more than one CPU, `cpu.temp_package_c` is the temperature of the
hotter CPU.

**Drive temperature.** Each NVMe drive reports a temperature. SATA drives
report a temperature only after you load the kernel's `drivetemp`
module. To load the module now, run `sudo modprobe drivetemp`. To load
the module every time the computer starts, add the line `drivetemp` to
`/etc/modules`.

**GPU.** For NVIDIA cards, the daemon uses NVIDIA's monitoring library,
which comes with NVIDIA's own driver. The library takes about 25 MB of
memory, so the daemon only loads the library when the theme shows a GPU
reading. For AMD cards, the daemon reads what the `amdgpu` driver
reports. The daemon doesn't support Intel graphics, so the GPU readings
stay empty on a computer with only Intel graphics.
