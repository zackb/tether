# Experimental WSL2 integration

Tether can run inside a Linux distribution on Windows using
WSL2. Bluetooth access requires a controller passed through
to Linux.

## Validated reference environment

Last version check: 2026-12-08 on the Windows/Fedora WSL2 workstation. The
software versions below describe the reference deployment; the current audit
confirmed the installed versions but did not reproduce an attached Bluetooth
controller or an active PipeWire/WirePlumber audio session.

- Windows 11
- Fedora Linux 45 on WSL2
- Mirrored networking
- USBIPD-WIN 5.3.0
- Intel AX210 Bluetooth
- BlueZ 5.88
- Tether 0.3.9 (working tree `c5df132`)
- PipeWire 1.6.12
- WirePlumber 0.5.19

## Bluetooth controller ownership

A USB Bluetooth controller attached to WSL is not available
to the Windows Bluetooth stack at the same time.

A dedicated second controller is recommended when Windows
must retain its Bluetooth peripherals.

Avoid repeatedly removing and recreating Bluetooth bonds.

## Networking

Mirrored networking was used for local connectivity and
mDNS discovery. Configure the firewall for the required
local-network traffic without disabling firewall protection.

## Bluetooth device class

Verify the adapter class using `tether --bt-setup`.

If the class is overwritten during BlueZ initialization,
configuring `Class = 0x000408` in the BlueZ General section
may help preserve the Hands-Free device classification.

This was validated on the reference environment.

## Audio

Bidirectional call audio was validated using separate
GStreamer RTP pipelines between PipeWire in Fedora and
WASAPI on Windows.

Physical Windows audio devices must remain available while
the Bluetooth controller is assigned to WSL.

## Known limitations

The reference environment required local workarounds for:

- WSLg clipboard crashes reported in microsoft/wslg#1407; this issue was not
  revalidated on the workstation's current WSLg 1.0.79.
- OBEX initialization in the WSL login environment.
- WirePlumber Bluetooth seat monitoring.
- Isolation of the Linux PipeWire PulseAudio socket from WSLg.

These workarounds are experimental and version-dependent.

Do not consider this document a complete installation guide
or official Windows support declaration.
