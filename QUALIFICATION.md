# Qualification status

The standalone source and offline checks are available. Both candidate
images carried live 2.4 GHz WPA2-PSK/CCMP traffic on the same phone hotspot.
The [2026-12-08 hardware series](#hardware-series-2026-12-08) covers the
release gate for the firmware in commit `15edcae`, with an OpenWrt access point
in place of the phone hotspot. Every test that was run passed, on the first
attempt. The same firmware also [survives suspend](#suspend-failure-fixed),
which commit `6449248` and earlier power-saving builds did not.

The hardware series uses unmodified IMILAB as a control against the same
phone and LAN traffic peer. Each candidate needs three clean cold starts
with scan, association, DHCP, and 35 seconds each of bidirectional TCP and
UDP. Each candidate also needs supplicant, interface, USB, and hotspot
recovery, CCMP metadata, and 15 minutes of passing traffic. Record observed
group decryption and in-place renewals. Open networks, scheduled rekey, and
legacy ciphers require separate evidence for a support claim.

Two clean builds of the original station qualification images passed
`make check` and reproduced both images byte for byte using GCC 9.5.0
and binutils 2.35.2. The hashes below identify the images used for the
traffic results.

These hashes and the results below predate the compact ILM layout and the
GCC 16.2.1 / binutils 2.47 toolchain (optionally with `-flto`). The new layout
and toolchain passed `make check`, `check_efuse_layout.py` and
`check_mt7601u_stack.py`, and two clean builds were byte-identical, but only a
single scan, association and kernel-log comparison has been run on hardware,
with the verbose image built with GCC 16.2.1 and `-flto` (35,824 bytes, build
time 202311142213). It loaded, ran, read the EEPROM and associated, and the
upload stage was about 3.5 ms faster than the previous image. The LTO images
were tested again on 2026-12-08. Non-LTO builds have not been run on hardware.

| Image | SHA-256 |
| --- | --- |
| Quiet | `f151450eec3ce751d381ec3d333aa9e510844e4bc038855e2eb9d56ba4944e08` |
| Verbose | `e1fc97a63a96392d1a3d17bb645e6770e5ad99f8bacaa3a8c841b4ca7670cf63` |

## Live Linux results, 2026-11-21

The USB adapter was `148f:7601`, silicon revision `76010001`, on Linux
`7.0.0-43-generic`. The packaged in-tree driver reported srcversion
`55B6E51E1EB4C388D831423`.

| Image | TCP upload / download | UDP upload / download | Station evidence |
| --- | --- | --- | --- |
| Quiet | 4.43 / 4.89 Mbps | 4.99 / 4.98 Mbps | Passed both traffic flows, supplicant reconnect, and interface cycling. Rejoined after a hotspot restart with a channel change from 6 to 11 and passed 20 recovery pings. The subsequent TCP upload measured 3.70 Mbps, below the 3.75 Mbps gate. |
| Verbose | 4.53 / 4.90 Mbps | 4.75 / 4.97 Mbps | Passed both traffic flows, supplicant reconnect, and interface cycling. USB reset re-enumerated the adapter, and it rejoined and passed 20 recovery pings. The next iperf3 flow timed out. |

Both passing runs correlated the installed pairwise key slot with TX and
hardware-decrypted unicast RX, and both recorded hardware-decrypted group
frames. Neither run observed an in-place PTK or GTK renewal. IMILAB passed
control runs on the same hotspot and also failed some control runs.
The station series stopped before completing three accepted cold starts,
the 15-minute soaks, open-mode testing, and suspend/resume testing.

The project maintainer also reported a successful short WPA3 run. This is a
smoke result. The firmware hash, negotiated AKM, and traffic measurements
were not captured in the qualification logs.

## Build metadata and cold boot, 2026-11-21

With the AP-capable Linux module, both images below loaded from BootROM
after a USB power cycle. Linux printed the generated header time
`202611212012____` and `Firmware running!` with that call site enabled via
dynamic debug. Both returned the expected USB strings, exposed
`COM_REG0=1` and `COM_REG1=0x494e4450`, and recorded the firmware-ready
event on the first serviced register read. NetworkManager reported AP
capability and returned scan results for each image.

| Image | SHA-256 |
| --- | --- |
| Quiet | `7591de8ed6a0f186585402b58d0ed3f1b095c9746de89cfa8c74fdccd1b670c9` |
| Verbose | `5399509f46894d3d8e8b8e2b6b0304096bc2788fe9416ba777af9299b9876f94` |

## Wake on WLAN, 2026-11-21

The directly connected `148f:7601` ran the verbose firmware below with the
companion module built from Linux `v7.0` against Ubuntu
`7.0.0-43-generic` headers. The adapter was associated with a 2.4 GHz AP.
The test enabled wake on the upstream USB hub and controller and used
suspend-to-idle with a 70-second RTC fallback. A separate LAN host sent a
wrong-MAC broadcast first, then magic packets for the adapter.

| Run | Time asleep | RX frames handled in suspend | Linux wake reason | Post-resume ping |
| --- | --- | --- | --- | --- |
| 1 | 22.65 s | 784 | Magic packet | 5/5 |
| 2 | 22.81 s | 796 | Magic packet | 5/5 |

Both runs stayed asleep through the wrong-MAC packet, woke before the RTC
alarm, and retained the USB device number. An earlier run through the USB
power relay reached the RTC fallback and re-enumerated the adapter.

| Artifact | SHA-256 |
| --- | --- |
| Verbose firmware | `26712b75cfd77b88db647a1e7167e02ca6f771b1cd69d2f4c02b202b66f352c4` |
| Companion module | `6a0f082b0d320ec14ee8c59d29a20fb5e6a96c36c3fa7543f1365dc11f610340` |

## LED command, 2026-11-21

The IMILAB firmware implements Andes command 16 at ILM address `0x16b4`.
The TP-Link Linux driver for the TL-WN727N v4 sends the command to channel
1. The production command test checks all supported hardware modes,
dual-channel requests, and validation before register writes.

On the current MT7601U, two Linux LED class on/off cycles changed the
channel-1 pattern at SYS+`0x284` between `0x00010000` and `0x00000000`.
The other outputs’ register values matched their pre-test values. The
adapter passed five station pings, and NetworkManager reported AP
capability. This adapter has no visible LED. Optical verification on a
TL-WN727N v4 remains pending.

| Artifact | SHA-256 |
| --- | --- |
| Verbose firmware | `5900e39bedeb98f69fd60c253e1bee398c7d88874c2af0126469790a3e04b311` |
| Companion module | `75e9c29591acd474b6acc360b8342b1a412be5c181a5a4e04b948b791a51fe1b` |

## EEPROM utility compatibility, 2026-11-22

The unmodified [`mt7601u_eeprom`](https://github.com/xurubin/mt7601u_eeprom/)
userspace tool at `09bd372` worked with the companion Linux
`7.0.0-43-generic` module (srcversion `446C00669DF6FF7E34269E5`) and the
verbose 35,824-byte firmware (build time `202611221114____`, installed-image
SHA-256 `f97823b4f40b74b660b03f2ba6d34823c7cb143555502c84884f50f704082ba6`).

Both `dump` modes read 32 blocks. The 256-byte `save` matched the mapped
physical blocks and all 16 logical blocks in the firmware's separate boot
snapshot. `flash_test` proposed zero block changes for the saved image and
six for the utility's bundled sample. The 512-byte physical dump matched
before and after both dry runs. This run exercised readout and planning.
The utility's bundled kernel module failed to build against the current
kernel headers with mac80211 callback signature mismatches.

## Vendor driver on an IMILAB A1, 2026-12-15

First run on a second chip, silicon revision `76010500`, soldered into a Xiaomi
IMILAB A1 camera (CMSXJ19E), and with MediaTek's vendor driver
(`JEDI.MP1.mt7601u.v1.12.2.2`) on the stock Linux 4.9.84. The driver embeds its
firmware, so the images replaced the IMILAB one inside a copy of the module,
loaded from RAM. Each load followed a power cycle of the chip through its supply
GPIO. The control is the unmodified module.

| Image | Bytes | SHA-256 |
| --- | --- | --- |
| Quiet | 35,916 | `2c4b549204f3f698d8d1f5198ddb8ae01e43993c741d4fcb02185e441cc58dcb` |
| Verbose | 41,460 | `1a24ff04cc01f8a6dce67c43e6efc09de33ccb65f0e96af3c6fbcf43d0871fc7` |

1.1.1 associated and carried traffic, but the driver logged `Expect response
len(0), Command response len(N) invalid` for register writes: it expects the
8-byte acknowledgement that IMILAB sends, and 1.1.1 echoed the whole command.
The message had no other effect. These images acknowledge as IMILAB does.

| | Cold loads | Length messages after a load |
| --- | --- | --- |
| 1.1.1 quiet | 1 | 79 |
| Quiet | 2 | 0 |
| Verbose | 1 | 0 |

Every load associated with WPA2-PSK, got its DHCP lease in 4 to 6 seconds and
answered 200 of 200 pings. 15-minute soaks, alternating TCP upload and download,
with the camera application running:

| | Control | Quiet |
| --- | --- | --- |
| Transfer rounds, failed | 40, 0 | 39, 0 |
| Upload, average (minimum), Mbps | 10.7 (8.8) | 10.1 (8.8) |
| Download, average (minimum), Mbps | 45.8 (25.2) | 41.5 (28.8) |
| Pings answered | 895 of 900 | 899 of 900 |
| Link drops, command timeouts | 0 | 0 |

One run each, so the difference in averages is not a measured regression, nor
ruled out as one. These images still had the filter calibration described next.
The vendor driver also ignores the status of a response, so a failed
calibration would not show in its log.

### Bandwidth filter calibration (fixed)

Every release up to 1.1.1 left the baseband filters at the end of their range.
The search compared two samples that were always zero, so it never stopped
before code 63. That copied what was taken for a defect of the IMILAB image:
its `lbi [sp+0x68]` at ILM `0x876e` and `0x898a` was read as the first byte of a
big-endian word. The runtime stores data little-endian, so the byte is the
sample, and the IMILAB search works.

RF registers on the camera, read by a test build of the vendor driver under
OpenIPC's Linux 4.9.84, the same on every load:

| Image | Loads | B5.R6, R7 | B5.R58, R59 | B0.R59 |
| --- | --- | --- | --- | --- |
| IMILAB | 3 | `33`, `33` | `28`, `28` | `09` |
| 1.1.1 quiet | 1 | `3f`, `3f` | `3f`, `3f` | `3f` |
| Fixed quiet | 3 | `33`, `33` | `28`, `28` | `09` |

The same build sent `RANDOM_READ` (WLAN, BBP and RF registers), `BURST_READ` of
47 words and `READ_MODIFY_WRITE`, and compared them with direct reads: 22 of 22
checks passed on IMILAB and on the fixed image. With the fixed image the camera
then streamed 1080p H.264 over RTSP for 9 minutes: 10,805 frames at 20 per
second, 538 of 540 pings answered.

| Fixed image | Bytes | SHA-256 |
| --- | --- | --- |
| Quiet | 36,012 | `a14c43373fad6751cb90833afc8d7fcc51ba06b1b31d775b4d9a846bf09e320b` |
| Verbose | 41,564 | `d43855b27fceb6f07b808e6e80b195dcbef6413d760baca6e10f5b1303016bda` |

The 2026-12-08 series has not been repeated with the fixed calibration, the
effect on range and throughput has not been measured, and the fixed verbose
image has not been run on hardware.

## Hardware series, 2026-12-08

Run with [`tools/qualify.py`](tools/qualify.py) on one `148f:7601` adapter
(silicon revision `76010001`) and Linux `7.0.0-44-generic` with the in-tree
`mt7601u` driver (srcversion `55B6E51E1EB4C388D831423`). The access point and
station-mode peer was a TP-Link TL-WR802N v2 running OpenWrt 19.07-SNAPSHOT
(`r11436-1da2e82c11`), wired to the host. The adapter ran in its own network
namespace except where NetworkManager is named, so test traffic crossed the
air. Unmodified IMILAB firmware was the control.

The firmware sources are those of commit `15edcae`, built with GCC 16.2.1,
binutils 2.47 and LTO. A clean export reproduces the quiet image byte for byte
with `SOURCE_DATE_EPOCH=1796755644`. The verbose image then differs in one byte,
the hour in its build-time banner.

| Image | Bytes | SHA-256 |
| --- | --- | --- |
| Quiet | 35,612 | `cda15e8e706a81b98cd5e4ba05d05f930245b8be2b818441ea66ccec59b2ab4a` |
| Verbose | 41,148 | `5c5aacbd416bc944e0aa43abb785447376b5b6fd0f728e533677e57227e5dc1d` |
| IMILAB control | 52,168 | `12eb2478002d9f00c2ce948c9ed3d0ec9bf957c603035bcc092af17d49b9b6c4` |

A flow passes at 3.75 Mbps or more (no rate limit applies to TKIP and WEP), a
ping check at 19 of 20 replies, and a soak when it also has no disconnect and
receives at least 80% of broadcasts. Rates are in Mbps.

| Test | Quiet | Verbose | IMILAB |
| --- | --- | --- | --- |
| 3 cold starts, TCP upload | 16.2 to 19.3 | 18.4 to 21.1 | 19.8 to 22.4 |
| 3 cold starts, TCP download | 37.9 to 41.9 | 43.1 to 45.4 | 39.0 to 39.9 |
| 3 cold starts, UDP at 5 Mbps, both ways | 5.0 | 5.0 | 5.0 |
| Supplicant reconnect, interface cycle, USB reset | Pass | Pass | Pass |
| 3 AP reboots under NetworkManager, seconds from loss to ping | 53.7 to 55.8 | 53.8 to 55.8 | 53.8 to 55.8 |
| 15 min soak, card upload / download | 15.3 / 39.4 | 15.8 / 41.2 | 16.7 / 43.4 |
| Group key renewals during soak | 15 | 15 | 15 |
| Broadcasts received during soak | 874 of 917 | 842 of 916 | 866 of 916 |
| 10 min idle, pings | 60 of 60 | 60 of 60 | 60 of 60 |
| WPA-TKIP, WPA2-TKIP, WEP40, WEP104, upload | 12.4 to 12.9 | 11.3 to 12.5 | 10.3 to 12.2 |
| Same four ciphers, download | 3.8 to 3.9 | 3.5 to 3.8 | 3.5 to 3.8 |
| AP mode 15 min soak, card send / receive | 19.0 / 37.1 | 22.3 / 33.6 | 21.8 / 35.8 |
| AP mode, 5 client reconnects, seconds | 4.6 to 12.0 | 4.5 to 4.9 | 4.6 to 7.7 |
| AP mode, 2 AP restarts, seconds | 0.9 to 1.0 | 1.1 to 3.9 | 1.0 to 1.1 |

Two of the quiet image's AP-mode reconnects took 9.5 and 12.0 seconds. The
client had associated again within 5 seconds each time, so the delay came
after that; the cause was not identified.

The last AP reboot of each image also moved the AP from channel 6 to 11. No
one touched the adapter. AP mode used this repository's
[driver patches](linux/README.md) (module SHA-256
`894c135a8492e15fc128a305ea91c306701066328d10b8e448c88b5d9c36f03e`), with the
OpenWrt router as the client.

### Hardware key use

Each image passed WPA2-CCMP, WPA-TKIP, WPA2-TKIP, WEP40 and WEP104, as did the
control. The check captures the adapter's USB transfers while pings and wired
broadcasts run:

- every protected data frame the driver sent was still plaintext, so the MAC
  did the encryption;
- every protected unicast and broadcast frame from the AP arrived marked as
  decrypted by the MAC, with a readable payload and no ICV or MIC error;
- the key table held the expected cipher type (pairwise and shared for CCMP
  and TKIP, shared for WEP). Key material was not read, and captures were kept
  in memory only.

| CCMP, frames | Quiet | Verbose | IMILAB |
| --- | --- | --- | --- |
| Sent, encrypted by the MAC | 429 of 429 | 429 of 429 | 428 of 428 |
| Unicast received, decrypted by the MAC | 432 of 432 | 440 of 440 | 430 of 430 |
| Broadcast received, decrypted by the MAC | 79 of 79 | 74 of 74 | 76 of 76 |

The CCMP run renewed the group key every 30 seconds, and the MAC decrypted
broadcasts under both group key IDs. The TKIP and WEP runs sent 123 or 124
frames each, with the same all-frames result. The verbose WPA-TKIP run lost 9
of 120 pings; the Ethernet link to the test router dropped during that run.

### Earlier series

The images from commit `6449248` passed the same tests earlier that day, apart
from suspend, with some repeats:

- Verbose soak, first run: one upload segment measured 3.61 Mbps and upload
  averaged 6.4 Mbps, with no disconnect. The cause was not identified. The
  repeat passed.
- Quiet soak, first two runs: the test AP lost power, then the Ethernet cable
  to it was unplugged.

Upload rates varied widely between runs in both series, for all three images.

### Found and fixed

At commit `664b4c9` a USB reset or a driver reload made Linux log
`device firmware changed` and re-enumerate the adapter. IMILAB did not. The
firmware served fixed descriptors, while BootROM and IMILAB take board fields
from eFuse. Commit `6449248` applies the same eFuse fields, and the USB reset
test then kept the device without re-enumeration.

### Suspend failure (fixed)

The kernel's device suspend test (`pm_test=platform`, which suspends and
resumes all devices without entering sleep) was run with the adapter connected
under NetworkManager:

| Image | Result |
| --- | --- |
| IMILAB control | Pass, 20 of 20 pings after resume |
| `6449248` verbose (`19d1e084`) | Fail: every USB vendor request returns `-71`, then `resume error -5` |
| Older open build (`251cc2c4`) | Fail, same errors |

The `6449248` quiet image was not run. Real suspends with the older build showed the same
errors and left the host unusable, and one suspend with the verbose image
locked it up. Suspending only the adapter's USB port did not reproduce the
failure.

Cause: Linux disables WLAN before it suspends the port, and while WLAN is
disabled the main loop masks the USB interrupt source and did not see the
suspend. The event stayed latched until the host had resumed and enabled WLAN.
The MCU then slept on a bus in use, and in mode 5 (deep sleep, the IMILAB
default) that stopped USB for good.

Commit `cb7f355` uses light sleep and ends the suspend on the host's next
request. Its images (quiet `ed399f68`, verbose `ae050094`) each passed the
device suspend test once, but the sleep still came after the resume, so this
did not test sleeping during a suspend. The images in the table above predate
it. With one of those, unplug the adapter before suspending.

A port-only suspend test that turns WLAN on as the driver does, without a bus
reset, reproduces the failure with the host awake:

| Image | Result |
| --- | --- |
| IMILAB control | Pass, 2 of 2 cycles |
| `6449248` verbose (`19d1e084`) | Fail in cycle 1, `-71` |
| `cb7f355` with mode 5 put back (`8a0e05fa`) | Fail in cycle 1, `-71` |
| Checking the bus before sleeping (`15ed90ec`) | Survived 2 of 2 cycles, but never slept |
| Also seeing the suspend with WLAN disabled, verbose (`b263b8aa`) | Pass, 20 of 20 cycles, one mode 5 sleep in each |
| The same, quiet (`3aaacb97`) | Pass, 20 of 20 cycles |

In the first three open images, the firmware log read after the resume and
before WLAN was enabled showed no suspend. In `b263b8aa` it showed a mode 5
sleep. The bus was idle before it and active after it, the USB resume interrupt
(SYS+`0x25c` bit 15) had fired, and the crystal and PLL were ready after two
polls. The quiet image keeps no sleep log, so its result shows recovery only.

`b263b8aa` and `3aaacb97` also passed the device suspend test three times each,
with 20 of 20 pings after every resume and no USB errors. The verbose image
logged one mode 5 sleep in each run.

The quiet image (`3aaacb97`) then went through three real suspends
(suspend-to-idle) of 18, 5 and 7 minutes while connected under NetworkManager.
Each time it was associated again 2 seconds after the resume and answered every
ping (11 in all). The kernel logged no USB error, re-enumeration or firmware
reload. The host counted 31 minutes of hardware sleep over the three.

`b263b8aa` and `3aaacb97` are the images of the hardware series above except
for their build timestamps.

### Not covered
- Wake on WLAN, and so suspend with it on, was not run. The companion Linux patch does not send WoW config
  type 2 (the keys), so in-firmware group rekey cannot work with that driver.
- Radio power saving: the in-tree driver does not advertise `SUPPORTS_PS`, so
  the idle result says nothing about it.
- Open networks, WPA3, pairwise key renewal and TKIP MIC failure handling.
- The upstream AP series.
- Other adapters and access points.
