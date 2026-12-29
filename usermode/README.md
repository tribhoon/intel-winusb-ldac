# LdacSource: user-mode LDAC A2DP source (Secure Boot safe)

LdacSource is a console app that streams whatever Windows plays to a Bluetooth headset over LDAC
990k, falling back to AAC, then SBC. It runs BTstack in user mode on the PC's Bluetooth adapter (built
and tested on an Intel AX201; others: [the main README](../README.md#bluetooth-adapters)) bound to Microsoft's WinUSB driver, so none of our own kernel code loads and Secure
Boot can stay on. While it runs, Windows has no Bluetooth of its own.

What it does (tuned on a realme TechLife Studio H1):

- LDAC at the capture rate (44.1 or 48 kHz, or 88.2/96 kHz: see LDAC at 96 kHz), stereo, with the
  RTP + LDAC media header.
- SBC fallback: joint stereo, 16 blocks, 8 subbands, loudness, bitpool up to 53.
- Adaptive LDAC bitrate from the send backlog (every 20 ms) and the signal strength (every
  200 ms). See Adaptive bitrate.
- AAC-LC from Windows' own Media Foundation encoder (see AAC below).
- Auto lead-in: 2 x the worst backlog + 30 ms, kept between 60 and 120 ms. Only backlog at
  990k counts. AAC starts at 100 ms.
- Keep-warm for 10 s after audio stops, then SUSPEND.
- Reconnect, and resume if audio is still playing: every 5 s for 2 minutes, then every 30 s.
- AVRCP absolute volume, plus the headset's play/pause/next/previous buttons as media keys.
- An HFP service level connection (no audio) and Fast Pair's message stream for the headset's
  battery level (see Battery).

## Build

```powershell
cmd /c usermode\build.bat          # app (reuses out\btstack.lib)
cmd /c usermode\build.bat full     # BTstack too
cmd /c usermode\build.bat prof     # with the sampling profiler (below)
cmd /c usermode\build.bat test     # simulations: adaptive bitrate, buffer stretching, Intel firmware loading
```

What the build needs, found through environment variables (all optional):

- A compiler: `cl` on PATH (a Visual Studio "x64 Native Tools Command Prompt"), else a portable
  MSVC + Windows SDK under `TOOLS` (default: the folder that holds this repository). No CMake.
- [BTstack](https://github.com/bluekitchen/btstack)'s source in `BTSTACK` (default: `btstack`
  next to this repository), compiled with `usermode\btstack_config.h`. Unmodified.
- Intel's controller firmware in `FIRMWARE` (default: the repository's `firmware\intel`, which
  holds the AX201's `ibt-19-0-4` and `ibt-20-*` files from linux-firmware, unmodified, under
  Intel's licence: see [firmware/README.md](../firmware/README.md)). The log names the file the
  controller asks for.

Output goes to `usermode\out`: both exes and the firmware files.

Firmware: after a cold boot the AX201 starts in its bootloader, and with the adapter on WinUSB
nothing but LdacSource loads its firmware. `intel_fw.c` does that (from `ibt-*.sfi`/`.ddc` next
to the exe, about 1.6 s), in place of BTstack's loader, which takes the AX201 for a newer
controller and gives up ("The Bluetooth adapter's firmware couldn't be loaded").

Profiling: `build.bat prof` builds both exes with `prof.c`, an in-process sampler (the tray runs
elevated, so an outside profiler from a normal shell can't attach). It alternates one-minute
periods: clean ones (CPU per thread, nothing touched) and sampling ones (every 1 ms, the hottest
functions, with time in Windows counted against our caller), written to `out\profile.txt` and
kept as `profile-clean.txt` / `profile-sampled.txt`. Rebuild without `prof` afterwards. Measured
on 2026-11-30: streaming LDAC 990k about 2.5% of one core (most of it BTstack's USB transport,
one kernel call per controller event), connected and idle about 0.1%.

## Run

1. Elevated: `usermode\winusb\install.ps1` moves your Bluetooth adapter to WinUSB (or let the tray
   do it: see Bluetooth hand-over and Adapter switching below). A single Intel adapter is taken
   right away. With several adapters, or another make, it lists them and asks which one.
   `-List` only shows them (no administrator needed), and `-Adapter 0A12:0001` (the USB ID from
   that list) picks one without asking. Only the AX201 is tested; which others can work:
   [the main README](../README.md#bluetooth-adapters).
   If Windows paired the headset since the last sync (see Pairing below), run
   `usermode\scripts\sync-link-key.ps1` too.
2. Choose the Windows output to mirror. There's no virtual device without a kernel driver, so
   LdacSource captures an existing output (WASAPI loopback). Measured on this PC:
   - **Steam Streaming Speakers** (recommended): plays nowhere, and the capture is bit-exact.
     Its volume is software, so it scales the capture. LdacSource undoes that while the headset
     does absolute volume, so the slider sets the headset's volume only once.
   - **Speakers (Realtek)**: its volume is in hardware, and the capture doesn't hear it. Its
     enhancements APO adds about +2.4 dB to the capture, so turn off "Audio enhancements" for a
     clean signal.

   Mute: by default, muting the mirrored output silences the headset (⋯ → "Muting Windows
   silences the headset"). Turned off (`--mute-passthrough`), the audio keeps going at full level
   and the headset's own volume (its buttons, or the slider through absolute volume) sets the
   level: with the Realtek speakers mirrored, that's how they go quiet while the headset plays.
   Windows doesn't apply mute to the loopback (Steam Streaming Speakers even drops its volume
   scaling while muted), so LdacSource does it.

   To make it look like the headset's own device, rename it in Settings → Sound → its
   properties, for example to "realme H1 (LDAC)". Leave your normal output (Realtek) as the
   Windows default: LdacSource does the switching (next step).
3. `usermode\out\LdacSource.exe --device Steam --addr <headset>`. Use `--list` to see the
   outputs and `--help` for all options. With `--device`, the mirrored output becomes the Windows
   default (all three roles) as soon as the headset connects, so apps that follow the default
   move to the headset. When the headset has been gone for 10 s, or LdacSource exits, the
   previous default comes back. That happens only if the mirror is still the default, so a
   choice you made meanwhile stays. A quick reconnect doesn't bounce audio to the speakers.
   `--no-default-switch` turns this off. It uses IPolicyConfig, the undocumented interface the
   Sound control panel uses. If LdacSource is killed without a clean exit, the default stays on
   the mirror: switch it back by hand.
4. Ctrl+C exits cleanly: SUSPEND, disconnect, power off the controller. A second Ctrl+C forces
   the exit.
5. Elevated: `usermode\winusb\revert.ps1` gives Bluetooth back to Windows.
   If LdacSource paired the headset this time, run `usermode\scripts\sync-link-key.ps1 -ToWindows`
   first.

## Tray app

`out\LdacSourceTray.exe` is the same engine without a console: an icon in the notification
area (Windows 11 may tuck it under ^; drag it onto the taskbar) and a flyout above the clock.

- **Click the icon** for the flyout: headset and state, codec and bitrate, a graph of the
  bitrate on air over the last minute, backlog, signal, headset volume and dropouts (packets the
  controller dropped, plus stale audio dropped after a radio stall). After a stall drop, the
  flyout says so for 30 s, and with a fixed LDAC bitrate that Adaptive would step down. Below that: the output to mirror, the codec (LDAC, AAC or SBC) and its bitrate, each
  changeable while it plays. Then Connect/Disconnect, Open log, and ⋯ (start with Windows,
  notifications, Bluetooth hand-over, quit).
- **Headset** (the first row of the flyout) picks the headset: the ones used before and the ones
  LdacSource is paired with, plus "Search for headsets", which lists the audio devices in range
  for 10 s (Class of Device: Audio/Video). Picking one disconnects the current headset and
  connects to that one; one LdacSource isn't paired with gets paired then ("just works" SSP, or
  PIN 0000), which needs it in pairing mode (the flyout says so while it waits). "Forget" drops a
  headset's pairing. The choice is saved (`Headset=` and `[Headsets]` in `LdacSource.ini`);
  `--addr` overrides it. On the first run there's none: the flyout says "Choose a headset". A headset that isn't the chosen
  one and connects by itself is disconnected. While a search runs, LdacSource doesn't page a
  headset (the controller refuses an inquiry during a page), and audio may stutter.
  From a script: `LdacSourceTray.exe --headset <addr>` and `--search` act on the running copy.
- **Right-click** for a short menu.
- The icon's dot: green streaming, blue connected, amber connecting, red stopped, none off.
- **Disconnect** frees the headset for other devices and gives the default output back;
  LdacSource keeps the adapter until **Connect**.
- **Bluetooth hand-over**: `scripts\switch-bluetooth.ps1` moves the adapter between WinUSB
  (LdacSource) and Intel's driver (Windows), copying the headset's link key along so neither
  side pairs again. The tray runs it:
  - **Quit** stops the engine and gives the adapter back to Windows, so Windows has Bluetooth
    whenever LdacSource isn't running.
  - "Give Bluetooth back to Windows" does the same but keeps the tray open; "Use LdacSource"
    takes the adapter back and starts again.
  - Logoff and shutdown only stop the engine (no time for a driver swap): the adapter stays on
    WinUSB until the next logon takes it anyway.
- **Start with Windows** registers the `LdacSource` scheduled task (`scripts\logon-task.ps1`,
  one UAC prompt to set up): LdacSourceTray at logon, elevated. Elevated, the tray swaps the
  adapter's driver without prompts, and at start it takes the adapter from Windows by itself.
  Started unelevated (double-clicking the exe), each swap asks for approval. Start it elevated
  by hand with `schtasks /run /tn LdacSource`.
- Settings are kept in `out\LdacSource.ini` (headset, output, codec, LDAC and AAC bitrates, low
  latency, mute, notifications). The console options still work and override them for that run.
- From a script or a shortcut, acting on the running copy: `LdacSourceTray.exe --connect`,
  `--disconnect`, `--toggle`, `--headset <addr>`, `--search`, `--shortcut`, `--show`,
  `--quit` (Bluetooth back to Windows, then exit) and `--exit` (exit, the adapter stays on
  WinUSB).
- The tray and the console app can't run at once: the adapter's WinUSB handle is exclusive.
  Both write `LdacSource.log`. At 4 MB it becomes `LdacSource.old.log` and a new one starts.
  While streaming, the stats lines come every second for the first 10 s, then once a minute,
  and at once whenever a packet gap (40 ms+), the backlog (half the lead-in) or a drop stands out.
- Idle: without a headset the capture checks for audio every 50 ms (10 ms connected, 2 ms only
  while streaming), the 1 ms timer resolution is only held while streaming, and with the headset
  off it pages for 5.12 s per attempt (every 30 s, every 60 s after 10 minutes).

## Adapter switching

Everything is in this repo: `usermode\winusb\ax201_winusb.inf` binds Intel's adapters
to Microsoft's inbox `winusb.sys`; no driver binary of ours loads, so Secure Boot stays on. For any
other adapter, `install.ps1` writes `out\winusb\ldacsource_winusb.inf`: the same, with only that
adapter's USB ID in it.

In the tray: ⋯ → "Bluetooth adapter" lists the adapters and chooses one, while Windows has
Bluetooth (give it back first to change). Without a choice it uses one already on WinUSB, else an
Intel one. It asks before trying another make, and never takes one by itself until it's chosen.
The choice is `Adapter=` in the ini. LdacSource has one adapter at a time.

- `winusb\install.ps1` (elevated) saves which INF Windows had on the adapter
  (`out\windows-bt-driver.txt`), builds `out\winusb\ax201_winusb.cat` with Inf2Cat, signs it,
  adds the package to the driver store and forces it onto the adapter. Without Inf2Cat it uses
  the release zip's catalog (Intel) or makes one with PowerShell's `New-FileCatalog` (others).
- Signing: PnP wants a signed catalog even for an INF that only uses winusb.sys. The script uses
  this PC's "LdacA2dp Test Signing" certificate if it's there, else creates "LdacSource WinUSB
  (this PC)" once (non-exportable key, LocalMachine) and trusts it in LocalMachine Root and
  TrustedPublisher. That trust is for this PC only.
- Tools: Inf2Cat.exe (WDK) and signtool.exe (SDK) from the portable toolchain's `nuget` folder
  (`-ToolsRoot` points elsewhere). Without signtool it signs with `Set-AuthenticodeSignature`.
- `winusb\revert.ps1` (elevated) forces the saved INF back (or `-Inf`, or the newest Intel
  `ibtusb.inf` in the driver store; for other makes Windows' `bth.inf`) and deletes our package.
  It takes the adapter LdacSource has; for one put on WinUSB by hand, pass `-Adapter VID:PID`. The saved one is the driver Windows
  had on the adapter, even if newer ones are in the store.
- `scripts\switch-bluetooth.ps1 -To LdacSource|Windows` adds the link key copy around those two;
  it's what the tray runs.

## Release zip and Start menu

`scripts\make-release.ps1` (after `build.bat`) writes `out\release\LdacSource-<version>.zip`
(version from `version.h`, now 0.4.5). It keeps the repo's layout (`out\` with the exes and the
Intel firmware, `scripts\`, `winusb\`, this README) because the exes and scripts find each other
that way. It leaves out link keys, the ini, logs and .pdb files, and ships the WinUSB catalog
unsigned: `winusb\install.ps1` signs it on the PC it installs on (it uses Inf2Cat and signtool
when the build toolchain is there, the shipped catalog and `Set-AuthenticodeSignature` when not).
`LICENSES\` carries the licence texts a binary release needs (LdacSource's MIT, BTstack's, which
it reads from `BTSTACK`, libldac's Apache-2.0 and NOTICE, Intel's firmware licence), and
`THIRD-PARTY.txt` says what each covers.

On another PC (adapters: see the main README): unzip anywhere, run
`scripts\logon-task.ps1` elevated (Start with Windows; or the tray's ⋯ menu later), then start
`out\LdacSourceTray.exe`: "Use LdacSource" hands it the adapter.

Start menu: ⋯ → "Shortcut in the Start menu" (or `LdacSourceTray.exe --shortcut`) puts
`LdacSource.lnk` in your Start menu's Programs, per user, no administrator. Starting it while the
tray runs opens the flyout. The exes carry the icon (`res\LdacSource.ico`, drawn by
`res\make-icon.ps1`) and version information (`res\LdacSource.rc`).

## Pairing: one link key for both stacks


BTstack and Windows use the same adapter address, so the headset holds one link key for "this
PC". Whichever stack paired last holds the key the headset knows. If both stacks hold that same
key, switching with `install.ps1` / `revert.ps1` needs no pairing at all.
`scripts\sync-link-key.ps1` copies the key from one stack to the other. Run it elevated, with
LdacSource closed:

| Command | Effect |
| --- | --- |
| `sync-link-key.ps1 -Show` | Fingerprints of both keys and whether they match. Changes nothing. |
| `sync-link-key.ps1` | Windows' key into BTstack's `out\btstack_<adapter>.tlv` (old file kept as `.tlv.bak`). |
| `sync-link-key.ps1 -ToWindows` | BTstack's key into Windows' registry. Best run while the adapter is still on WinUSB, before `revert.ps1`. |

After using a second adapter there are two `.tlv` files: pass `-Adapter <Bluetooth address>`. The
tray's switch then skips the copy, and the headset has to be paired again on the other side.

Once the two keys match, they stay matched until one stack pairs again, so this is a one-off:

- **Windows paired last** (for example after re-pairing the H1 in Bluetooth settings): run
  `sync-link-key.ps1` before starting LdacSource.
- **LdacSource paired last** (it logs "the headset refused our stored pairing", forgets the key
  and pairs again, which needs the H1 in pairing mode): close LdacSource and run
  `sync-link-key.ps1 -ToWindows` before `revert.ps1`.

How it works:

- Windows keeps BR/EDR keys in
  `HKLM\SYSTEM\CurrentControlSet\Services\BTHPORT\Parameters\Keys\<adapter>`, as one
  16-byte REG_BINARY value per device (named by its address in hex). Only SYSTEM can read it. The script
  leaves the ACL alone: it turns on the administrator's backup and restore privileges and opens
  the key with `REG_OPTION_BACKUP_RESTORE`, the way backup tools do.
- BTstack's file is an append-only tag/length/value log (`platform\windows\btstack_tlv_windows.c`).
  Link keys are tags `BTL0`..`BTL15`, each a 32-byte `link_key_nvm_t`: sequence number, address,
  key, padding, key type. The script rewrites the file compacted and keeps every other tag.
- Both stores hold the key in HCI byte order, so it's copied as is. `-ReverseKey` flips it, in
  case a copied key is ever refused.
- Key type: the H1 doesn't do Secure Connections, so "just works" pairing gives an
  unauthenticated P-192 key (type 4). The script keeps the type BTstack already has stored for
  the headset, else uses 4. `-KeyType 7` stores unauthenticated P-256 instead.
- The headset is the tray's (`Headset=` in `out\LdacSource.ini`) and the adapter the one with a
  `.tlv` file in `out\`; `-Device <addr>` and `-Adapter <addr>` pick others.

LDAC: the H1 offers LDAC only while its LDAC switch is on (in the headset's app). With the
switch off, its LDAC endpoint (SEID 3) shows up as SBC. Flipping the switch makes the headset
reconnect, and LdacSource picks up the new codec without a restart.

## LDAC at 96 kHz

The H1's LDAC takes 44.1, 48, 88.2 and 96 kHz. `--ldac-rate` (the tray's Codec menu) picks:

- `auto` (default): the mirrored output's own rate. At Windows' usual 48 kHz that's 48 kHz LDAC.
  For real hi-res, set the output to 96 kHz: Settings → System → Sound → the output (Steam
  Streaming Speakers) → Output settings → Format, "24 bit, 96000 Hz" (Steam Streaming Speakers and
  the Realtek speakers both offer 44.1 to 192 kHz). LdacSource then streams LDAC at 96 kHz.
- `96`: always 96 kHz (88.2 if the output runs at 44.1 kHz or 88.2), Windows' converter
  upsampling the capture. Nothing above 24 kHz gets added, so this only sounds different if the
  headset's own processing does.
- `48`: 44.1/48 kHz LDAC even when the output runs faster (Windows converts down).

Same 990 kbps on air (188 packets/s), so the same stall margins. AAC and SBC always run at 44.1 or
48 kHz: when the stream's codec needs another rate than the capture has, the capture starts over
at that rate (the log says `capture: switching to N Hz`), and the headset doesn't reconnect.

## Low latency

For games and video: `--low-latency`, or ⋯ → "Low latency" in the tray. It sets a fixed 40 ms
lead-in (instead of the auto 60-120 ms), caps LDAC at a fixed 660k (fewer packets per second, so
less send backlog), and drops unsent audio beyond 120 ms instead of 300 ms. Turning it on or off
while playing suspends and restarts the stream, so the headset's own buffer starts over too.
Windows doesn't know our delay, so video can't compensate for it; lowering it is the only fix.

The cost: a radio hiccup the auto lead-in would ride out becomes a short dropout. In a 25 s test
on the H1, the backlog averaged 17 ms with one 128 ms stall (one short gap, then back on time).
`--lead` still wins over both. The headset adds its own buffering on top, which we can't see.

## Battery

LdacSource is an HFP audio gateway (the phone's role, BTstack's HFP AG) with no calls and no
audio. Once A2DP is up it opens the HFP service level connection (unless the headset did), and a
headset that reports its battery there shows it in the flyout's Battery cell and the tooltip, with
a notification at 20%. Two ways are understood: HFP 1.7 HF indicator 2 (`AT+BIEV=2,<0-100>`) and
Apple's `AT+IPHONEACCEV` (0-9, shown as 10-100%). `--no-hfp` leaves HFP out.

Headsets with Google Fast Pair (most recent Android-oriented ones) also offer its Message Stream,
an RFCOMM service (UUID `df21fe2c-2515-4fdb-8886-f12c4d67927c`) that Android opens to get the
battery level from headsets that don't send it over HFP. `fastpair.c` opens it a few seconds
after A2DP is up, says what a phone says (platform, capabilities), and takes the "battery
updated" messages (left/right/case for earbuds: the lower bud is shown). It wins over HFP when
both report. `--no-fastpair` leaves it out. `--lescan <s>` logs the LE advertisements in range,
which shows whether a headset does Fast Pair (service data `2CFE`) and what it broadcasts.

What the headsets tried here send (compared with a phone's Bluetooth dump):

- realme H1: `AT+XAPL`, then `AT+IPHONEACCEV=1,1,<0-9>`. It does Fast Pair too (model ID
  `3EF9B1`), but reports 0% there (advertisement and message stream, with "no components
  active"); a headset that's on isn't at 0%, so 0 counts as "no level" and HFP's value is shown.
- Galaxy Buds Core: `AT+BIEV=2,<0-100>`. No Fast Pair message stream.

Two BTstack quirks stood in the way, worked around in `hfp_link.c`: it reads `AT+BIEV`'s
indicator number as a position in the AG's indicator list (so both indicators 1 and 2 are listed,
in order), and its `IPHONEACCEV` event getter reads past the end of the event (the level is read
from where the AG put it). And the H1 asks `AT+CHLD=?` whatever the AG advertises, then waits for
an answer before it sends anything else, so LdacSource advertises three-way calling (no calls
are ever made).

## AAC

AAC is for headsets without LDAC (AirPods, most non-Sony ones), and for the H1 with its LDAC
switch off. `--codec ldac` (the default) takes LDAC, else AAC, else SBC; `--codec aac` takes
AAC, else SBC; `--codec sbc` only SBC. The tray's Codec row sets the same.

- The encoder is Windows' built-in Media Foundation AAC encoder (`CLSID_AACMFTEncoder`): AAC-LC,
  44.1 or 48 kHz, CBR 96, 128, 160 or 192 kbps (`--aac-bitrate`, the tray's Bitrate row while
  AAC is in use). No licence or extra DLL. fdk-aac would go higher (VBR, 320k) but has a stricter
  licence, and the H1 doesn't take more than 128k anyway.
- The bitrate is capped at what the headset says it takes. The H1 offers MPEG-2 AAC LC at 44.1
  and 48 kHz with a maximum of 131072 bit/s, so it gets 128 kbps whatever the setting. The
  flyout's Bitrate row says "(headset max)" when the bitrate is at the headset's limit, and the
  menu greys out the steps above it. SBC has no setting: the row shows what the headset's
  highest bitpool gives (the H1's 38 is 267 kbps at 48 kHz).
- On air: RTP header, then one LATM AudioMuxElement per AAC frame (1024 samples), with the
  StreamMuxConfig in every element (as Android and BlueZ send it), and no media payload header.
  A frame bigger than a packet is split over several packets with the same timestamp, the RTP
  marker bit on the last (RFC 3016). At 192k about two frames a second of music don't fit the H1's
  679-byte packets; at 128k none did.
- `--test 6 --codec aac` encodes the capture without Bluetooth and also writes what would go on
  air as a LOAS stream, `out\aac-test.loas`, which a decoder can check:
  `ffmpeg -f loas -i aac-test.loas out.wav`.

`--test 15` runs the audio path without Bluetooth: capture, LDAC 990k encode and ABR, with timing
reported once a second. Use it to check capture before swapping the adapter.

## Stalls

With BTstack's default non-flushable ACL packets (PB=00), the H1 stopped acknowledging every
3-17 minutes for 4-20 s, with a strong signal and a healthy controller. The link then timed
out, and the H1 reconnected straight away. Tests ruled out Wi-Fi, a second device, the 990k
bitrate, sniff mode and the number of packets in flight. BlueZ and Android send A2DP media
flushable, so LdacSource now does too (`--flush 500`). The first 19-minute run had no stall.

BTstack sends packets flushable only through its "link watchdog", which also disconnects on
every Flush Occurred event, so after 2.5 hours one dropped packet cost a reconnect. LdacSource
cancels that disconnect, keeps the link and logs `controller dropped an audio packet ...`.

Short ones remain. Most last about 160 ms and end by themselves. Some went on until the controller
gave the stuck packet up at 500 ms, which is a clear hole in the sound (2026-12-23). So once
nothing has been delivered for 190 ms, LdacSource has the controller drop the few packets it holds
(`nothing delivered for ...` in the log), at most every 2 s and not with a very weak signal.
A shorter `--flush` instead made things worse: at 80 ms, a slow spell of the radio turned into
constant drops. `--fake-hang <s>` forces a release every s seconds, to test it.

Should a stall still happen:

- LdacSource drops the link after 4 s without a packet getting out (the log says
  `dropping the link to reconnect`), and the 5 s supervision timeout catches the rest.
- Unsent audio beyond 300 ms is dropped, so playback comes back on time.

`--pklg` plus `--btlog` capture the details.

## Sleep, and an adapter that drops out

When the adapter drops off USB, Windows sets it up again within seconds, but the open handle stays
dead (seen 16 minutes after a wake-up, 2026-12-25). LdacSource then stops with `the Bluetooth adapter
is gone` in the log, and the tray starts it again, turned on or off as it was. It gives up after five
times in a row. With no adapter at all, the tray waits for one. After every wake-up it also checks that
the controller still answers.
The console app only exits (code 5). `--fake-lost <s>` tests it.

The adapter keeps its power while the PC sleeps, and with it the link (up to 20 minutes seen). So the
tray disconnects the headset before the sleep, which lets it turn itself off or go to another device,
and connects again on waking: every 5 s for 2 minutes, however long the headset was gone before.

## Adaptive bitrate

`abr.c` picks 990, 660, 492, 396 or 330 kbps (`--quality auto`, the default). It replaces Sony's
own controller, which only sees the send queue and stepped down after the headset had run dry
when walking away, yet dropped to 660k for some 350 blips of 30-40 ms that nobody could hear.

- **Going away**: the ceiling follows the signal: 660k from -10, 492k from -14, 330k from -17 (dB
  below the controller's ideal range, median of three readings, 200 ms apart). A controller that
  reports plain dBm is recognised and its signal is left out.
- **Backlog**: a blip up to half the lead-in (at most 45 ms) is let through if the signal is
  good. Beyond that, or 200 ms of it, it goes straight to what the link was carrying. With a weak
  signal it doesn't wait.
- **Coming back**: 0.8 s after the signal returns, straight to what it allows. If distance wasn't
  the cause, one step every 1.5 s. A bitrate that fails again is retried after 3, 6, 12 ... 30 s.

`build.bat test` runs it and Sony's against a simulated link (`-v` shows each step):

| Simulated | Sony's | This one |
|---|---|---|
| Walking away and back | 25 ms of silence, 990k 18 s after full signal | no silence, 990k before full signal |
| Signal suddenly gone, back 10 s later | 130 ms of silence, never back in 20 s | no silence, 990k 0.2 s after |
| 30 ms blip every 5 s | stays at 660k | stays at 990k |

At the far end there's a floor: around -25 the link doesn't always carry even AAC's 128 kbps, so
no bitrate prevents dropouts there.

To turn it off: ⋯ → "Lower the bitrate when the link is weak or busy" (`--no-adaptive`, `Adaptive=0`
in the ini). LDAC then stays at 990k (or the fixed bitrate chosen), AAC and SBC at theirs. Low
latency fixes LDAC at 660k, so the item is greyed there.

AAC and SBC adapt the same way, up to the chosen bitrate:

- **AAC**: 160k from -15, 128k from -17, 96k (the least Windows' encoder does) from -20. The new
  encoder runs beside the old one until it has settled and takes over between two frames, about
  130 ms later. A packet holds one frame either way, so packets get shorter, not fewer.
- **SBC**: two thirds of the headset's bitpool from -16, half from -19, 19 from -21 if that's
  lower. On the H1 that's 267, 195 and 153 kbps, and 54, 37 and 29 packets a second.

## Headset buffer

⋯ → "Headset buffer" sets how much audio the headset holds: Automatic, or 40 to 400 ms (`--lead`,
or `BufferMs` in the ini, take any value from 20 to 500). More rides out longer radio stalls, and
the sound comes that much later. A chosen value stays put: no automatic lead-in, and no growing at
the edge of range. It and low latency (which sets 40 ms itself) turn each other off. Whether a
headset really holds the largest values is up to the headset.

## Edge of range: a bigger buffer

Where even 330k gets stuck now and then, only a bigger buffer in the headset helps. When the
signal is very weak (-18 or worse), LdacSource grows it from the lead-in to about 200 ms while
playing, and shrinks it back once the signal has been above -12 for 3 s. It does so by repeating
(later skipping) 3-20 ms of audio at a time where the waveform matches, crossfaded, so there's
no gap and the pitch stays (`stretch.c`). Growing takes under a second, shrinking a few.

Meanwhile the sound is up to 100 ms later. It works for every codec, but not in low-latency mode
or with a fixed `--lead`, nor with an adapter that reports plain dBm. `--fake-weak <s>` pretends
a very weak signal, to try it at the desk.

## Wi-Fi on 2.4 GHz

The AX201 has one radio and antenna for Bluetooth and Wi-Fi. On 2.4 GHz they take turns
(coexistence), so a busy 2.4 GHz Wi-Fi link and LDAC 990k (about 188 packets/s, ~1 Mbit/s on air)
both lose. Measured 2026-12-01 with the H1, downloading with iperf3 (`-R`, 60 s):

| Streaming          | 2.4 GHz Wi-Fi       | LDAC                                   |
|--------------------|---------------------|----------------------------------------|
| AAC 128k           | 161 Mbit/s          | clean                                  |
| LDAC 990k (fixed)  | 55 Mbit/s           | ~135 of 188 packets/s get out: ~400 ms dropped every 1.5 s |
| LDAC Adaptive      | 100 Mbit/s          | 990k -> 660k 0.4 s into the load, 492k 2.3 s later, no dropouts; 990k again 12 s after it |
| LDAC 990k, 5 GHz   | 449 Mbit/s          | clean, 188 packets/s, backlog 12 ms    |

On 5 GHz Wi-Fi doesn't need the shared time, so both run at full speed. On 2.4 GHz, Adaptive
(`--quality auto`, the default) steps down to what gets through (660k is about 125 packets/s,
492k about 94), which also leaves Wi-Fi more air time. (The table was measured with Sony's
controller. The current one, on a link held to about 630 kbps with `--inflight 1`, settled at 492k,
and retrying 660k never cost more than 51 ms of backlog.) A fixed bitrate stays put: the log then
says `LDAC is fixed at 990k ..., so it can't step down` once per stream, and the flyout shows
the dropouts.

## Log

`usermode\out\LdacSource.log` has:

- Codec discovery.
- `LDAC streaming started: 48000 Hz, 990k (ABR)` and `lead-in N ms (auto)`.
- Once a second: packets/s, kbps on air, max packet gap, encoder kbps, FIFO and backlog.
- `LDAC ABR: 990k -> 660k (<why>; send backlog ..., RSSI ...)` and `auto lead: A -> B ms`.
- `send backlog over 300 ms (radio stall): dropped N ms ...` when the radio fell behind, and
  `LDAC is fixed at 990k ..., so it can't step down` when that keeps happening at a fixed bitrate.
- Capture state, clock drift every 60 s, and BTstack errors.

`--pklg` also writes an HCI packet log, `hci_dump.pklg`. It grows by about 120 KB/s.

## Options

| Option | Effect |
| --- | --- |
| `--device <n\|name>` | Output to mirror (index or part of its name). Default: the default output, followed when you switch it in Windows (the same sample rate carries on, so the stream isn't set up again). With it, that output becomes the Windows default while the headset is connected. |
| `--no-default-switch` | Leave the Windows default output alone. |
| `--btlog` | BTstack's info log lines go into LdacSource.log (debugging). |
| `--flush <ms>` | Send A2DP packets flushable and let the controller drop any still undelivered after this long. Default 500, max 1280, 0 = BTstack's non-flushable packets. See Stalls below. |
| `--inflight <n>` | At most n media packets held by the controller. Default 0 = no limit (2 is too few for 990k on the H1). |
| `--addr <bd_addr>` | Headset address. Default: the tray's last choice; with none, LdacSource waits for one to be picked in the tray. |
| `--scan <s>` | Search for headsets for s seconds once the controller is up (after the first connection attempt); results in the log. |
| `--lescan <s>` | Log the LE advertisements in range for s seconds (diagnostics: Fast Pair and the like). |
| `--codec ldac\|aac\|sbc` | Codec preference. `ldac` (default): LDAC, else AAC, else SBC. `aac`: AAC, else SBC. `sbc`: SBC only. |
| `--quality auto\|hq\|sq\|mq` | LDAC bitrate. `auto` (ABR) is the default. |
| `--ldac-rate auto\|96\|48` | LDAC sample rate: the output's (default), 88.2/96 kHz, or 44.1/48 kHz. See LDAC at 96 kHz. |
| `--aac-bitrate <kbps>` | AAC bitrate: 96, 128, 160 or 192 (default; capped at the headset's maximum). |
| `--sbc` | Same as `--codec sbc`. |
| `--for <s>` | Exit cleanly after s seconds (scripts, tests). |
| `--low-latency` | Lead-in 40 ms, LDAC 660k, stale audio dropped past 120 ms. See Low latency. |
| `--lead <ms>` | Fixed headset buffer (lead-in), 20-500 ms. Default: auto, 60-120 ms. See Headset buffer. |
| `--no-adaptive` | Never lower the bitrate for a weak or busy link; LDAC auto is then 990k. |
| `--warm <s>` | How long the stream stays started after audio stops. Default: 10. |
| `--mute-passthrough` | Muting the mirrored output doesn't silence the headset; its own volume sets the level. |
| `--no-avrcp` | Windows' volume stays digital; the headset's volume isn't driven. |
| `--no-hfp` | No HFP link (only there for the battery level). |
| `--no-fastpair` | Don't read the battery level over Fast Pair's message stream. |
| `--pklg` | Write the HCI packet log. |
| `--test <s>` | Audio path only, no Bluetooth (LDAC, or AAC with `--codec aac`). |
