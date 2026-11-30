# PS5 Time & Date Sync by Deckerr97 (modified by kqueue-kid)

A lightweight, standalone PS5 payload that restores the console's system date
and time using public NTP servers.

It is intended for consoles with a depleted, disconnected, or faulty CMOS/RTC
battery where the clock resets after the PS5 is completely powered off.

## DISCLAIMER

This software has only been tested by kqueue-kid on 12.70. This software is provided
with no warranty whatsoever, not even the implied warranty of merchantability.
Under no circumstances will kqueue-kid be responsible for any device malfunctions,
issues, damage, bricking, or other adverse effects which may arise from the use
of this software. If you do not agree to these terms, do not run this software on your
device. By downloading this software, you agree to these terms and agree to hold harmless
and indemnify, and release from all claims kqueue-kid.


Use this software at your own risk. This project is not affiliated with or
endorsed by Sony Interactive Entertainment.

## Download

Download the latest precompiled `ps5-date-time-sync.elf` from the
[Releases](../../releases/latest) page.

## Features

- Automatically retrieves the current date and time from public NTP servers.
- Uses Cloudflare, `pool.ntp.org`, and Google Public NTP, or the servers you
  name in an `ntp.conf` (see [Choosing NTP servers](#choosing-ntp-servers)).
- Tries Cloudflare's published numeric NTP addresses first, allowing clock
  recovery even when DNS is unavailable on the PS5.
- Spreads retries across the addresses a hostname resolves to, and moves on
  immediately when a server refuses service (NTP "Kiss-o'-Death") or reports that it is not
  synchronized.
- Validates the reply endpoint, NTP version and mode, stratum, the server's
  own accuracy (root distance), a random per-request nonce, and the accepted
  date range before changing the clock.
- Compensates for network round-trip time and for the time spent between
  receiving the reply and setting the clock.
- Reads the clock back after the update and rejects failed verification.
- Then sets the console's network clock to the same verified time and reads
  it back (see [The network clock](#the-network-clock)).
- Preserves the console's existing timezone setting.
- Displays one notification per execution that states whether the sync
  worked and, on the second line, what happened to the network clock:

  > Time synced: 2026-10-10 14:02:33 UTC<br>
  > network clock: set to the system clock<br>
  > PS5 time & date sync v1.1.0-kk.1 by Deckerr97, mod by kqueue-kid

- Exits automatically after synchronization.
- Does not install an application or modify files on the console.
- Is fully standalone and independent of other payloads.

## Usage

1. Connect the PS5 to the Internet.
2. Inject or launch `ps5-date-time-sync.elf` with a compatible payload loader.
3. Wait for the notification. It says either **Time synced** (with the new
   time in UTC) or **Time sync failed** with the reason.
4. The payload exits automatically.

If the clock resets after a complete shutdown, launch the payload once after
booting the console.

## Requirements

- A compatible PS5 exploit and ELF payload loader.
- An active Internet connection.
- Outbound UDP port 123 access for NTP.
- An execution environment that permits `settimeofday`.

The numeric Cloudflare fallbacks remove the initial dependency on DNS. If the
router, firewall, or Internet provider blocks UDP port 123, synchronization
will still fail.

## Choosing NTP servers

By default the payload uses the servers listed under [Features](#features).
To use your own (your router, a local time server, or a pool you prefer),
give it a small text file named `ntp.conf`:

1. On your computer, make a plain text file named `ntp.conf` with one line
   per server, for example:

   ```text
   # My router first, then the pool.
   server 192.168.1.1
   pool pool.ntp.org
   ```

2. Copy it to the console as `/data/ps5-date-time-sync/ntp.conf`, creating
   the `ps5-date-time-sync` folder if it is not there. Any FTP server payload
   or file manager that can write to `/data` will do.
3. Run the payload. From then on it asks only the servers in the file.

The payload looks for `ntp.conf` in two places, in this order:

1. `/data/ps5-date-time-sync/ntp.conf`
2. `/data/jb/etc/ntp.conf` (for a Unix-like userland installed under
   `/data/jb`)

If both exist, the first one wins and the second is not read, even when
they name different servers. The second is used only when the first is
missing or names no server. To go back to the built-in servers, delete
every `ntp.conf` you made (or leave none that names a server).

The format is ntpd's and chrony's. Only `server` and `pool` lines (and
OpenNTPD's `servers`) are read, in order, up to 8 of them; options around the host and every other directive are
ignored, so an existing ntpd, chrony or OpenNTPD file works as it is. A host
is a name or an IPv4 address (IPv6 is not supported); ntpd's reference-clock
addresses (`127.127.x.x`) are skipped. A `#` starts a comment.

Your servers replace the built-in ones entirely: if none of them answers, the
sync fails rather than falling back to the public servers. With no such file,
or one that names no server, the built-in servers are used. The payload
output says which file was used and why any line was skipped.

## Compatibility

The CI build uses the PS5 Payload SDK release pinned in
[`.github/workflows/build.yml`](.github/workflows/build.yml).

This does not guarantee operation on every firmware. Runtime compatibility
depends on the exploit, ELF loader, firmware-specific restrictions, and
whether the active environment permits system-clock modification.

## Building

Install the [PS5 Payload SDK](https://github.com/ps5-payload-dev/sdk), set
`PS5_PAYLOAD_SDK` to its installation directory, and run:

```sh
make
```

The output will be:

```text
ps5-date-time-sync.elf
```

To send it through a normal ELF loader:

```sh
make deploy PS5_HOST=192.168.0.233
```

(`make test` does the same thing, following the PS5 Payload SDK convention.)

To upload and launch it through Payload Manager:

```sh
make manager-deploy PS5_HOST=192.168.0.233
```

Every push is also built by GitHub Actions with a pinned, checksum-verified
SDK. The build is reproducible, so the SHA-256 printed by the workflow (and
uploaded next to the ELF as a build artifact) can be compared against a
release download.

## Notification and logs

The on-screen notification shows the outcome:

| Notification | Meaning |
| --- | --- |
| Time synced: *date/time* UTC | The clock was set and verified. The time is shown in UTC; the PS5 still displays it in your configured timezone. |
| Time sync failed: no NTP server answered | At least one server was asked, but none gave a valid reply. Check the Internet connection, the servers in your `ntp.conf` if you have one, and that UDP port 123 is not blocked. |
| Time sync failed: no NTP server name could be resolved | No server name gave an address, so none was asked. Check DNS, and the names in your `ntp.conf` if you have one. |
| Time sync failed: network unavailable | The payload could not initialize networking. |
| Time sync failed: the clock could not be set | The loader's environment does not permit changing the system clock. |

The second line, about the network clock, is one of:

| Line | Meaning |
|---|---|
| `network clock: set to the system clock` | Set, and read back within 2 seconds of the system clock. |
| `network clock: already in step` | It already agreed with the system clock; left alone. |
| `network clock: not attempted` | The system clock was not set, so neither was this. |
| `network clock: clock library not available` | `libSceRtc.sprx` could not be loaded. |
| `network clock: not supported on this firmware` | The library lacks one of the functions needed. |
| `network clock: system clock could not be read` | `sceRtcGetCurrentTick` failed. |
| `network clock: the console refused the change` | `sceRtcSetCurrentNetworkTick` failed. |
| `network clock: set, but it did not read back` | Set, but reading it back failed or gave a time more than 2 seconds from the system clock. |

The payload exits with status 0 when both clocks were set, 1 when the system
clock was not set, and 2 when the system clock was set but the network clock
was not.

Detailed information (each server tried, rejection reasons, timing
corrections) is written to the payload output.

If the notification appears more than once after a single intended launch,
the payload manager or ELF loader has most likely launched the ELF multiple
times.

## The network clock

The console keeps a second clock beside the system clock: the network clock
(`sceRtcGetCurrentNetworkTick` in `libSceRtc`). A console signed in to
PlayStation Network gets it from there. One that never signs in has no value
in it (the call returns `0x80b50001`), however correct its system clock.

PlayReady takes its "now" from that clock: `libScePlayReady4.sprx` asks
`sceRtcGetCurrentNetworkTick`, not the system clock. On the console tested,
with the network clock empty, every PlayReady test licence that carried dates
(a start or an expiry) gave an unusable key, even one valid from yesterday to
tomorrow, while licences without dates worked. So an app whose licences carry
dates fails to play although the date and time on screen are right; an app
whose licences carry none, or whose video is not protected, is not affected,
which is why many apps play normally without this.

So once the system clock has been set from NTP and verified, the payload gives
the same value to the network clock: read with `sceRtcGetCurrentTick`, handed
to `sceRtcSetCurrentNetworkTick`, and read back with
`sceRtcGetCurrentNetworkTick`. `libSceRtc.sprx` is loaded by name at run time.

Seen on firmware 12.70, on a console that has never signed in to PlayStation
Network: before, the network clock read failed with `0x80b50001`; after, it
returned the same tick as the system clock, and a live-TV app's PlayReady
licence, which carries dates and had given an unusable key, gave a usable one
and the video played.

## How it works

```text
Launch payload
      |
      v
Initialize network
      |
      v
Read the servers from ntp.conf, if there is one
      |
      v
Try them in order (built in: numeric Cloudflare NTP addresses first)
      |
      +-- fall back to the next server if needed
      |   (retries go to a different address when one is available)
      |
      v
Request and validate NTP time
      |
      v
Update and verify the PS5 system clock
      |
      v
Set and verify the network clock to the same time
      |
      v
Write details to the payload output
      |
      v
Show one notification with the result and exit
```

## Acknowledgements

Special thanks to **John Törnblom** and every contributor to the
[PS5 Payload SDK](https://github.com/ps5-payload-dev/sdk) for creating and
maintaining the toolchain that made this payload possible.

Thanks also to the public time-service providers used by the payload:
[Cloudflare Time Services](https://developers.cloudflare.com/time-services/ntp/),
the [NTP Pool Project](https://www.ntppool.org/), and
[Google Public NTP](https://developers.google.com/time).

## License

This project is licensed under the
[GNU General Public License v3.0 or later](LICENSE).


---

Created by **Deckerr97**. Network clock support & further modifications by **kqueue-kid**.
