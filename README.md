<p align="center">
  <img src=".github/assets/boingcast-icon.png" width="144" height="144" alt="BoingCast icon: a checkered ball sending rings">
</p>

<h1 align="center">BoingCast</h1>

<p align="center">Sends the Amiga's sound to AirPlay 2 and Google Cast receivers on your home network:<br>
Apple TV, HomePod, a Mac, AirPlay 2 speakers, Chromecast and Google TV.</p>

<p align="center">
  <img src="https://img.shields.io/badge/version-1.0.0-ff6600" alt="version 1.0.0">
  <img src="https://img.shields.io/badge/AmigaOS-3.0%2B-ff6600" alt="AmigaOS 3.0+">
  <img src="https://img.shields.io/badge/CPU-68020%2B-ff6600" alt="68020+">
  <img src="https://img.shields.io/badge/audio-AHI-3366aa" alt="AHI">
  <img src="https://img.shields.io/badge/streams%20to-AirPlay%202%20%7C%20Google%20Cast-3366aa" alt="streams to AirPlay 2 and Google Cast">
  <img src="https://img.shields.io/badge/license-Apache--2.0-3da639" alt="Apache-2.0">
</p>

Pick a receiver, and whatever an AHI program plays (a module player, a demo,
a game) comes out of it. The programs need no change: BoingCast brings its
own AHI audio mode. It speaks AirPlay 2 with HomeKit pairing and an encrypted,
lossless stream, as Apple devices do, and also AirPlay 1 and Google Cast.

<p align="center">
  <img src=".github/assets/shot-hippoplayer.png" width="749" alt="HippoPlayer plays a module through the BoingCast AHI mode; the BoingCast window next to it streams to an Apple TV">
  <br><sub>HippoPlayer and BoingCast on an A1200 under AmiKit, streaming to an Apple TV.</sub>
</p>

## What you can do with it

- **Amiga music in another room.** HippoPlayer, Eagleplayer, a tracker or
  any other AHI program plays on an Apple TV, a HomePod or a Mac.
- **Amiga sound in your AirPods.** Pair your AirPods with the Apple TV
  (on the Apple TV: Settings, Remotes and Devices, Bluetooth), then send
  BoingCast to the Apple TV.

  <img src=".github/assets/usecase-airpods.png" width="800" alt="Amiga, BoingCast, AirPlay 2 to the Apple TV, Bluetooth to the AirPods">
- **Amiga sound on the TV.** A Chromecast, or a Google TV / Android TV
  with Chromecast built in, plays it over Google Cast. No pairing; the TV
  shows the BoingCast picture while the Amiga plays.

  <img src=".github/assets/shot-cast.png" width="442" alt="The BoingCast window streaming to a Google Cast receiver">
  <img src=".github/assets/googlecast-tv-illustration.png" width="560" alt="Illustration: a TV shows Google's Default Media Receiver with the BoingCast picture and 'Amiga is playing'">
  <br><sub>Casting to a Google TV (TV: illustration).</sub>
- **The same moment in two rooms.** Mirror mode plays on the receiver and on
  the Amiga's own sound at once, in step: through any AHI card, picked by name, or directly
  on an AmiGUS or a ZZ9000AX. A fine-tuning slider (-500..+1000 ms, heard while you move
  it) matches the two rooms by ear. With *Play here anyway*, it plays there
  without a receiver too, so programs can stay on the BoingCast audio mode.

  <img src=".github/assets/usecase-mirror.png" width="800" alt="BoingCast sends one mix to an AirPlay 2 receiver in another room and, delayed to match, to the Amiga's own output">
- **A file from the Workbench.** Drop a WAV file on the BoingCast icon, or
  use *Playback > Play file...*.

## Features

<p align="center">
  <img src=".github/assets/shot-settings.png" width="518" alt="The BoingCast settings window: what plays at start and how it plays on this Amiga">
  <img src=".github/assets/shot-sound.png" width="340" alt="The BoingCast sound window: bass up 6 dB, treble down 3 dB, with the curve">
  <br>
  <img src=".github/assets/shot-about.png" width="763" alt="The BoingCast About window">
</p>

- **Any AHI program, unchanged.** BoingCast adds the audio mode "BoingCast:
  44.1 kHz 16 bit stereo" (and a 22 kHz one for slow machines). Point a
  player, a tracker or AHI's music unit at it.
- **Finds receivers by itself** over mDNS: AirPlay and Google Cast. The
  window searches when it opens and once a minute while it is open and
  idle; *Search* looks at once. On TCP/IP
  stacks without multicast, you add them by address.
- **Pairs once.** An Apple TV shows a code; you type it once and BoingCast
  remembers it. A HomePod connects without a code, and so does a Mac
  whose AirPlay Receiver allows anyone on the same network (it may ask on
  its screen to accept the connection; set to "Current User" or with a
  password, it asks for a code). Google Cast receivers need no pairing.
  *Forget pairing* in the menu starts over.
- **Bass and treble** for the receiver, with their curve (bass up to
  +12 dB, treble -12 to +6 dB). Off, the sound goes out bit for bit.
- **Song title on the TV.** Over Google Cast, the TV shows the name of the
  WAV file, a text set over ARexx or, if you switch it on, HippoPlayer's
  module name. It is set when the connection starts.
- **Notices when the receiver goes away**, for example an Apple TV that
  went to sleep, and offers to connect again.
- **Lossless.** ALAC at 44.1 kHz, 16 bit, stereo, encrypted as AirPlay 2
  requires.
- **No MUI.** GadTools only.
- **Fifteen languages** (the translations are drafts, corrections are
  welcome): English, Deutsch, Polski, Français, Español,
  Italiano, Suomi, Svenska, Dansk, Čeština, Slovenčina, Magyar, Русский,
  Ελληνικά, Türkçe.
- **ARexx port** for scripts.

## Requirements

| | |
|---|---|
| system | AmigaOS 3.0 or newer, AHI 4 or newer |
| CPU | 68020 or better. Recommended for AirPlay 2: 68040 at 40 MHz or faster, 68060 or PiStorm. Recommended for Google Cast and AirPlay 1: 68030 at 25 MHz or faster |
| PowerPC | optional: a BlizzardPPC or CyberStorm PPC with WarpOS takes over the pairing and, where it pays off, the encryption |
| ZZ9000 | optional: its ARM does the key exchange of every connection, the HomePod and Mac pairing and, where it pays off, the encryption |
| network | Ethernet or WiFi, about 180 KB/s. A plipbox is too slow |
| TCP/IP | any bsdsocket stack. Finding receivers automatically needs multicast, for example Roadshow |
| receivers | AirPlay 2: Apple TV (4th generation and later), HomePod, Mac (macOS AirPlay Receiver), AirPlay 2 speakers. AirPlay 1 receivers. Google Cast: Chromecast, Google TV, Android TV with Chromecast built in |

AirPlay buffers about two seconds. That suits music and demos, but not
playing a game by ear.

The AirPlay part is a port of
[airplay2-sender-cpp](https://github.com/akustikrausch/airplay2-sender-cpp),
which was tested against Apple TV 4K, HomePod and macOS receivers. BoingCast
itself has run on an A1200 with an Apple TV 4K, the macOS receiver and a
Google TV.

### Slower Amigas

AirPlay 2 encrypts every packet, and HomePod and Mac need a large
calculation at each connection (an Apple TV only when it pairs). On a 68030,
use Google Cast or AirPlay 1: neither encrypts the sound. Google Cast needs
one key exchange per connection, AirPlay 1 none.

AirPlay 1 works with shairport-sync (for example on a Raspberry Pi), the
Apple TV 3 and older AirPlay speakers. Current Apple devices, such as Apple
TV 4K, HomePod and Mac, need AirPlay 2.

On an A1200 with PiStorm32 Lite (Emu68), BoingCast took about 4 % of the
CPU while it played a WAV file to an Apple TV, and the driver of the Pi's
WiFi about 28 %.

### PowerPC cards (WarpOS)

On a Phase 5 BlizzardPPC or CyberStorm PPC with WarpOS (powerpc.library 14
or newer), BoingCast hands the heavy calculations to the PowerPC: the SRP
pairing of HomePod and Mac, X25519 and Ed25519 of every connection, and the
ChaCha20-Poly1305 of the stream when the PowerPC is faster at it than the
68k, the trip there and back included (measured at start). BoingCast stays a
68k program; the PowerPC code is the file `BoingCast.ppc` next to it. Each
PowerPC calculation must give known results before it is used. It has
run in WinUAE's emulation of a BlizzardPPC only; real cards have not been
measured yet.
`SetEnv BoingCast/NoPPC 1` switches it off.

### ZZ9000

On an Amiga with a ZZ9000 whose firmware offers the crypto service,
BoingCast hands work to the card's ARM through zz9k.library: X25519, the key
exchange of every AirPlay 2 connection and of Google Cast's TLS
(zz9k.library 2.23 or newer); the SRP calculation of the pairing with a
HomePod or a Mac (zz9k.library 2.45 or newer and firmware that offers
modular exponentiation); and the ChaCha20-Poly1305 of the stream when the
card is faster at it than the 68k, the trip over the Zorro bus included
(measured at start). The card has no Ed25519, so the signatures stay on the
68k. With a PowerPC card as well, the PowerPC keeps everything it does and
the ZZ9000 takes only what is left. Each ZZ9000 calculation must give known
results before it is used, and a call that fails later hands the work back
to the 68k. `SetEnv BoingCast/NoZZ9000 1` switches it off.

On an A4000 with a 68060 and a Zorro III ZZ9000, BoingCastBench measured:

| | 68060 | ZZ9000 |
|---|---:|---:|
| X25519 (2 multiplies) | 169 ms | 10 ms |
| SRP proof for HomePod and Mac (g^x and S) | 10.9 s | 0.59 s |
| SRP g^a (done ahead, while idle) | 1.0 s | 0.12 s |
| CPU the stream's encryption needs | 65 % | 19 % |

A Zorro II ZZ9000 has not been measured yet.

## Installation

1. Unpack `BoingCast.lha` anywhere.
2. Double-click **Install**. It asks whether BoingCast should start with
   every boot and copies:
   - the commodity to `SYS:WBStartup` or `SYS:Tools/Commodities`,
   - the AHI driver to `DEVS:AHI` and its mode file to `DEVS:AudioModes`,
   - the catalogs to `LOCALE:Catalogs` and the manual to `HELP:`,
   - with WarpOS, `BoingCast.ppc` next to the commodity.
3. Start BoingCast. The ball appears in the title bar.

To remove it, run **Install** again and choose *Remove*.

## Using it

<p align="center">
  <img src=".github/assets/shot-protracker-desktop.png" width="960" alt="The AmiKit Workbench on an A1200: ProTracker 4.1 plays a module through the BoingCast AHI mode, the BoingCast window next to it streams to an Apple TV">
  <br><sub>ProTracker 4.1 playing through BoingCast to an Apple TV, on an A1200 with AmiKit.</sub>
</p>

1. Click the **ball** in the title bar. Double-click a receiver.
2. Set your player to AHI and the audio mode **BoingCast: 44.1 kHz 16 bit
   stereo** (or set AHI's music unit to it).
3. Play.

The first time you pick an Apple TV, it shows a four-digit code. Type it into
the requester. BoingCast keeps the pairing in `ENVARC:BoingCast/`.

A Mac may ask on its screen whether to accept the connection; click
*Accept* there. BoingCast waits 30 seconds for that. A receiver that was switched on later appears
with the next search (*Search*, or by itself within a minute).

### Example: HippoPlayer

In HippoPlayer's preferences:

- *AHI*: switch AHI on, choose the mode **BoingCast: 44.1 kHz 16 bit
  stereo**, mixing 44.1 kHz, and disable the non-AHI replayers.
- *PS3M*: if you have an AmiGUS, set "Use AmiGUS hardware mixer" to *No*;
  otherwise HippoPlayer plays straight to the card and past AHI.

Save, connect BoingCast to a receiver, and play a module.

### Tooltypes

All of these are also in the settings or the sound window; tooltypes give the defaults.

| tooltype | default | meaning |
|---|---|---|
| `CX_POPKEY` | `ctrl alt b` | hotkey for the window |
| `CX_PRIORITY` | `0` | commodity priority |
| `BUTTON` | `YES` | `NO` hides the title-bar button |
| `RECEIVER` | | receiver to connect to at start; `LAST` for the last one |
| `LOCALUNIT` | | output for mirror mode: `AMIGUS` for the AmiGUS directly, `ZZ9000AX` for the ZZ9000AX directly, or an AHI mode id in hex (`0x00020004`) |
| `LOCALDELAY` | `SYNC` | `SYNC` plays in step with the receiver, `DIRECT` at once |
| `LOCALOFFSET` | `0` | fine tuning of the local delay in ms, -500..1000 |
| `LOCALWHEN` | `ALWAYS` | `STREAMING` plays mirror mode only while a receiver is connected |
| `TITLE` | `YES` | `NO` sends no song titles to Google Cast receivers; `HIPPO` also asks HippoPlayer for its module name (off by default: an ARexx command can cost HippoPlayer its font setting) |
| `LANGUAGE` | | a language for BoingCast alone, e.g. `english` or `deutsch`; without it the system's |
| `APPICON` | `NO` | `YES` puts an icon on the Workbench: drop a WAV file on it to play it |

### ARexx

Port `BOINGCAST`:

```
LIST                 receivers found, one per line
CONNECT "Kitchen"    start streaming to a receiver
PLAY song.wav        stream a WAV file (44.1 kHz, 16 bit)
PIN 1234             the code an Apple TV shows
STOP                 stop streaming
VOLUME 60            volume 0-100 (without a number: the current one)
TITLE "My song"      title on the TV, from the next Google Cast connection
BASS 6               bass in dB (0..12; without a number: the current one)
TREBLE -3            treble in dB (-12..6)
MIRROR ON            mirror mode on or off
MIRROR DELAY 120     fine tuning of mirror mode in ms (-500..1000)
MIRROR WHEN ALWAYS   mirror mode also without a receiver (or STREAMING)
STATUS               idle, connecting, streaming or error, and the receiver
INFO                 everything at once, one key=value per line
VERSION              version, build date and build, e.g. 1.0.0 (2.12.2026, 22dcdff)
SHOW                 open the window
SETTINGS             open the settings
SOUND                open the sound window
ABOUT 3              open the About window (page 1-4)
HELP Mirror          open the manual (at a page)
QUIT                 end BoingCast
```

### From the Shell

```
BoingCast "Living Room" Music:demo.wav
```

## How it works

AirPlay 2 realtime audio consists of:

- HomeKit pairing (SRP-6a 3072 bit, X25519, Ed25519),
- an encrypted RTSP control channel and an event channel that keeps the
  session alive,
- ALAC packets of 352 frames, about 125 a second, each sealed with
  ChaCha20-Poly1305.

BoingCast is a C99 port of
[airplay2-sender-cpp](https://github.com/akustikrausch/airplay2-sender-cpp).
The loops where the time goes are hand-written 68k assembler: ChaCha20, Poly1305,
the field arithmetic of X25519 and Ed25519, and the big-number
multiplication of SRP, with a separate path for the 68060, which has no 64-bit
multiply. Every assembler routine has a C twin checked against the same test
vectors. On a PowerPC card under WarpOS, the same C code, built with a
PowerPC gcc into `BoingCast.ppc`, runs on the PowerPC (`src/crypto/ppc`);
`make test-ppc` runs that block under qemu-ppc against the C reference. On
a ZZ9000, X25519, SRP's modular exponentiations and ChaCha20-Poly1305 go to
the card's firmware through zz9k.library (`src/host/amiga/bc_zz9k.c`).

For Google Cast, BoingCast talks CASTV2 to the receiver over
TLS, starts Google's Default Media Receiver and points it at a small HTTP
server on the Amiga, which serves the sound as an endless 44.1 kHz 16-bit
WAV stream, paced to the Amiga's clock, together with the cover picture.

### Building

`make test-pc` builds and runs the tests on the PC. `make amiga-68k` builds
BoingCast, boingcast.audio, its mode file, BoingCastBench and the tests for
the Amiga with GCC 16 (`m68k-amigaos-gcc`). The
`amigadev/crosstools:m68k-amigaos` image has the compiler, vasm and the NDK
3.2 with the Roadshow and AHI includes:

```
docker run --rm -v "$PWD:/w" -w /w amigadev/crosstools:m68k-amigaos make amiga-68k
```

`make amiga` adds `BoingCast.ppc`, which needs a compiler for the PC as well.
`TOOLCHAIN=vbcc` builds with vbcc instead (`tools/build-toolchain.sh`;
`VBCC`, `NDK` and `AHIDEV` point at the toolchain, the NDK 3.2 and the AHI
developer files).

## Donate

BoingCast is free. If you like it, you can support its author:

<a href="https://paypal.me/akustikrausch"><img src="https://img.shields.io/badge/PayPal-paypal.me%2Fakustikrausch-00457C?logo=paypal&logoColor=white" alt="Donate with PayPal: paypal.me/akustikrausch"></a>

## License

Apache License 2.0, see [LICENSE](LICENSE). (c) 2026 Andreas Wendorf (Akustikrausch).

Built on the author's own projects:
[airplay2-sender-cpp](https://github.com/akustikrausch/airplay2-sender-cpp)
(the AirPlay engine), FXChainPlayer
([releases](https://github.com/akustikrausch/FXChainPlayer-Releases); the
Google Cast sender), and
[ProTracker 4.1](https://github.com/akustikrausch/protracker4) (the AmiGUS
output), all by Andreas Wendorf (Akustikrausch).

Third-party parts, with their licences in [NOTICE](NOTICE): pyatv (MIT),
pair_ap (MIT), orlp/ed25519 (zlib), the poly1305-donna layout (public domain).

BoingCast contains no Apple code, keys, FairPlay or MFi material. It is made
for interoperability with your own devices.

BoingCast is not affiliated with, authorized or endorsed by Apple Inc. or
Google LLC. AirPlay, Apple TV, HomePod, HomeKit and macOS are trademarks of
Apple Inc.; Google Cast, Chromecast, Google TV and Android TV are trademarks
of Google LLC. They are named only to describe compatibility. Amiga is a
trademark of its respective owner.
