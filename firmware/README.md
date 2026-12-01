# Intel Bluetooth firmware (AX201)

`intel/ibt-*.sfi` and `.ddc` are Intel's Bluetooth controller firmware for the AX201 (USB
8087:0026), unmodified, as Intel distributes them in
[linux-firmware](https://gitlab.com/kernel-firmware/linux-firmware) (`intel/`). They're under
Intel's licence, [LICENCE.ibt_firmware](LICENCE.ibt_firmware) (`LICENSES/LICENCE.ibt_firmware`
in linux-firmware), not this project's MIT license. Intel doesn't endorse this project.

The build copies them next to the exes. LdacSource loads one only when the AX201 comes up in its
bootloader (after a cold boot): the controller asks for `ibt-<variant>-<revision>-<fw revision>`,
and the log names it. The `.sfi` carries Intel's signature, which the controller checks before it
boots it. For another Intel adapter, put its files from linux-firmware here (or point the
`FIRMWARE` variable of `usermode\build.bat` at them).
