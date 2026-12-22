# Intel Bluetooth firmware (AX201)

`intel/ibt-*.sfi` and `.ddc` are Intel's Bluetooth controller firmware for the AX201 (USB
8087:0026), unmodified, as Intel distributes them in
[linux-firmware](https://gitlab.com/kernel-firmware/linux-firmware) (`intel/`). They're under
Intel's licence, [LICENCE.ibt_firmware](LICENCE.ibt_firmware) (`LICENSES/LICENCE.ibt_firmware`
in linux-firmware), not this project's MIT license. Intel doesn't endorse this project.

The build copies them next to the exes. LdacSource loads one only when the AX201 comes up in its
bootloader (after a cold boot): the controller asks for `ibt-<variant>-<revision>-<fw revision>`,
and the log names it. The `.sfi` carries Intel's signature, which the controller checks before it
boots it. 
## Other Intel adapters

The AX200 uses the same `ibt-20-*` files. For any other, start LdacSource once: the log says which
file it can't open (for example `ibt-0041-0041.sfi` for an AX210). Get that `.sfi` and the `.ddc`
of the same name from linux-firmware's `intel/` folder and put them next to the exes (`out\`), or
here before building. A BE200 needs two `.sfi` files, `...-iml.sfi` first; the log names each.
Only the AX201 has been tried.
