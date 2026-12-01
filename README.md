# LdacSource

Stream what Windows plays to a Bluetooth headset over **LDAC** (up to 990 kbps, 96 kHz), with
AAC and SBC as fallbacks, from a tray app. No kernel driver of its own, so **Secure Boot stays
on**: it runs the [BTstack](https://github.com/bluekitchen/btstack) Bluetooth stack in user mode
on the PC's Bluetooth adapter, bound to Microsoft's inbox WinUSB driver, and mirrors a Windows
output (WASAPI loopback, Steam Streaming Speakers recommended).

<img src="docs/flyout.png" width="360" alt="The tray flyout while streaming LDAC 990k with Adaptive bitrate: bitrate graph, battery, backlog, signal, volume, dropouts, and the headset, mirror, codec and bitrate settings">

*The tray flyout, opened from the icon by the clock.*

- LDAC 990/660/330 kbps or adaptive, 44.1 to 96 kHz; AAC-LC (Windows' own encoder); SBC.
- Tray flyout: headset, codec and bitrate (changeable while playing), live bitrate graph,
  signal, battery (HFP or Google Fast Pair), headset search and pairing.
- AVRCP absolute volume (Windows' slider drives the headset) and the headset's media buttons.
- Low-latency mode for games and video; follows Windows' default output; hands the adapter
  back to Windows on Quit.

## Limits

- **Intel AX201 only** (USB `8087:0026`), the adapter it was built and tested on. Other Intel
  adapters may work with their own firmware files; others need BTstack's support for them and
  the WinUSB INF changed.
- While LdacSource has the adapter, **Windows has no Bluetooth** (no mouse, keyboard, other
  headsets through Windows). Quit gives it back.
- Tested with one headset, a realme TechLife Studio H1. LDAC behaviour is per headset.
- No microphone: Windows can't get a virtual microphone without a driver.

## Getting started

A ready-built zip is on the Releases page: unzip it and follow "Release zip and Start menu" in
[usermode/README.md](usermode/README.md). That README also covers building (MSVC and BTstack's
source; the AX201's firmware is in `firmware/`), moving the adapter to WinUSB, the tray, pairing,
and every option.

## License

LdacSource's own code is under the MIT license ([LICENSE](LICENSE)). It builds with:

- **BTstack** (BlueKitchen GmbH), not included: free only for **personal, non-commercial use**
  (its LICENSE, clause 4). A built LdacSource contains BTstack, so the same applies to the
  program as a whole; commercial use needs a license from BlueKitchen.
  `usermode/intel_fw.c` is derived from BTstack's Intel firmware loader and is under BTstack's
  license too.
- **libldac** (Sony, from AOSP), in `third_party/libldac`: Apache-2.0.
- **Intel Bluetooth firmware** (`ibt-*.sfi`/`.ddc`), in `firmware/intel`: unmodified from
  linux-firmware, under Intel's licence ([firmware/LICENCE.ibt_firmware](firmware/LICENCE.ibt_firmware)),
  not MIT.

Release zips carry all of these licence texts in `LICENSES\`.

LDAC is a trademark of Sony Corporation. This project isn't affiliated with or endorsed by Sony,
Intel, Google, realme or BlueKitchen.
