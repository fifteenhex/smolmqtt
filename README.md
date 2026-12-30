# smolmqtt

A single-header MQTT 3.1.1 client on smolutils' helpers. Builds against
libc or as a fully static binary with nolibc + nolibc-extensions.

## What

`smolmqtt.h` implements the minimum of the protocol:

- CONNECT / CONNACK, with a Last Will if asked (`smolmqtt_connect_will()`)
- PUBLISH, QoS 0 and QoS 1 (waits for the PUBACK)
- SUBSCRIBE / SUBACK, with a callback for incoming messages
- PINGREQ (keepalive, opt-in) and DISCONNECT

No auth, no TLS, no QoS 2. The broker address is an IPv4 dotted-quad, so
there is no DNS.

## Keepalive

There is none by default, which means a broker that goes away *without*
closing the socket — powered off, a cable pulled, a firewall that starts
dropping — leaves a blocking read waiting for ever. Define
`SMOLMQTT_KEEPALIVE` to a number of seconds before including the header to
turn it on:

```c
#define SMOLMQTT_KEEPALIVE 30
#include "smolmqtt.h"
```

The CONNECT then declares that keepalive, the socket gets a receive and send
timeout to match, and a read that waits a whole window with nothing arriving
sends a PINGREQ instead of waiting longer. If the window after that passes
unanswered, the call returns `-SMOLMQTT_ERR_IO`: a dead broker shows up in
two windows rather than never. Measured against a frozen broker with a 2
second keepalive, it is noticed in 4.0 s; with the keepalive off the same
client is still blocked in `read()` when the test gives up.

`serial2mqtt` always has a keepalive, 30 s unless `make KEEPALIVE=<s>` says
otherwise. It pings from its own poll loop every window, takes a window with
nothing at all back from the broker as the broker gone, and then connects
again (1 s, doubling to 30 s between tries) with the serial port held open,
so a bridge comes back by itself after a broker restart, however it was
started. Against a frozen stub broker with a 2 s keepalive: noticed in
2.1 s, reconnected 2.0 s after a new broker came up, data both ways after.

`file2mqtt` always has one too, 30 s unless `make KEEPALIVE=<s>` says
otherwise: the library pings from inside its blocking read, and when the
broker is gone `file2mqtt` says so and exits, for whatever started it to
start it again. Two things to know before using it anywhere else:

- The ping is sent from inside a blocking read, so a program that spends
  minutes not reading is not pinging either, and a broker drops a client
  that has said nothing for one and a half windows. `beacon` is that
  program, and it does not need this — it sets its own socket timeouts.
  `mqtt2pty` is too, less obviously: it waits in its own `poll()` with no
  timeout and only calls into smolmqtt once the socket is readable, so it
  would never ping either. (`serial2mqtt` did the same and now pings for
  itself; see above.)
- The send timeout is the same window, so the keepalive has to be longer
  than the slowest write the program will ever make.

## Using it

```c
#include "smolmqtt.h"

struct smolmqtt m = { 0 };

smolmqtt_connect(&m, "192.168.3.2", 1883, "my-client-id");
smolmqtt_publish(&m, "some/topic", "hello", 5, 0, false);
smolmqtt_subscribe(&m, "some/topic", 0);
smolmqtt_poll(&m, my_callback, NULL);   /* blocks for one packet */
smolmqtt_disconnect(&m);
```

Everything is `static inline`; include it in one translation unit.

## Programs

- `smolmqtt_test [broker_ip]` -- subscribes to a unique topic, publishes
  to it and confirms the message comes back, plus a QoS 1 PUBACK check.
- `smolmqtt_pub <broker_ip> <topic> <message>`
- `smolmqtt_sub <broker_ip> <topic>` -- a line a message, `<topic>:
  <payload>`, the payload written whole (NULs and all) and flushed, so a
  capture redirected to a file loses nothing when it is killed.
- `mqtt2pty [-m ascii|data] [-l <link>] <broker_ip> <topic>` -- the other end
  of `serial2mqtt`: a pty on this machine that stands in for the shared port.
  Bytes written to it go to `<topic>/tx`, messages on `<topic>/rx` come out of
  it. It prints the pty's path (`/dev/pts/N`) and `-l` keeps a symlink at a
  fixed name, so a tool that wants a serial device can be pointed straight
  at it: `mqtt2pty -m data -l /tmp/clie 192.168.3.2 clielinux1 &` then
  `smallrom -d /tmp/clie ...`. The mode must match the far end's. Whatever
  the tool sets on the pty (a baud rate) is accepted and ignored; the real
  line runs at whatever `serial2mqtt` was started with.
- `file2mqtt [-r] [-s maxsize] <directory> <broker_ip> <topic>` -- serve a
  directory over MQTT: files can be pulled from it and pushed into it. `-r`
  makes it read-only, `-s` caps a push, in bytes or with a K, M or G suffix
  (default 32M). Names are bare, with no slashes and no leading dot, so
  nothing outside the directory is reachable. A push is written to
  `<name>.part` and only renamed into place once its size and CRC match, so
  an interrupted transfer never replaces a good file with a broken one.
- `mqttfile [-t seconds] [-d usec] <broker_ip> <topic> list|get|put ...` --
  the other half: `list`, `get <remote> [local]`, `put <local> [remote]`. `-d`
  paces the chunks of a push, in microseconds (default 300).
- `serial2mqtt [-b baud] [-c 8N1] [-f none|dtr] [-m ascii|data] [-d ms]
  [-e] <serial> <broker_ip> <topic>` -- bridges a serial port to MQTT:
  bytes from the port go to `<topic>/rx`, messages on `<topic>/tx` go to
  the port. `data` mode base64-encodes each way so arbitrary binary
  survives. `-f dtr` honours the DTR/DSR handshake, for devices that hold
  the line low to say "stop sending". `-d` paces the way to the port, one
  character then that many milliseconds. `-e` echoes the traffic in
  `ascii` mode, a line a chunk (`rx: ` from the port, `tx: ` to it) with
  line ends, tabs and anything unprintable as C escapes.
- `gpio2mqtt [-l] [-i <offset>]... [-o <offset>[=<value>]]... <chip>
  <broker_ip> <topic>` -- bridges gpio lines to MQTT: every edge on an `-i`
  input is published to `<topic>/in/<offset>` as `0` or `1`, retained, and
  the inputs are published once at start so the state is there before the
  first edge. A `0` or `1` sent to `<topic>/out/<offset>` drives an `-o`
  output, which starts at `<value>` (default 0). `-l` makes every line
  active low. `<chip>` is `gpiochip<n>`, `<n>` or a path.
- `beacon [-i <seconds>] [-n <name>] <broker_ip> <topic>` -- says "I am
  here": every `-i` seconds (default 60) a small JSON document goes to
  `<topic>/<name>`, retained, QoS 1:
  `{"name":"clie1","machine":"sh4","ipv4":"192.168.3.7","uptime":1234,"interval":60,"seq":17}`.
  `name` is the hostname unless `-n` says otherwise, `ipv4` is the address
  the host reached the broker from, `uptime` is seconds since boot. A
  watcher that has seen nothing for a couple of `interval`s can take the
  host to be gone, and `uptime` going backwards is a reboot. The broker
  going away is retried every interval, so it can be started at boot and
  left alone. The retained beacon goes when the host does: the connection
  declares a keepalive of one interval and has an empty retained Last
  Will, so a beacon that is killed, or a host that loses power or its
  network, is cleared within an interval and a half. No IPv6 yet.
- `bridged [-n name] [-t base] [-s serial2mqtt] [-r root] <broker_ip>` -- a
  serial bridge provider, below.
- `bridgectl [-t base] [-w seconds] <broker_ip> list | query <provider> |
  up <provider> <adapter> <topic> [baud [pace]] | down <provider> <topic>`
  -- asks the providers.

## Serial bridge providers

A machine with USB-serial adapters plugged into it runs `bridged`, which
reports the adapters it has and runs a `serial2mqtt` (ascii mode) on one when
asked. The messages are `bridge.proto`, encoded with
[nanopb](https://github.com/nanopb/nanopb):

| topic                     | who                  | what                           |
| ------------------------- | -------------------- | ------------------------------ |
| `<base>/<provider>/state` | provider, retained   | `State`: adapters and bridges  |
| `<base>/<provider>/req`   | client               | `Request`: query, up or down   |
| the request's `reply_to`  | provider             | `Reply`, with the new `State`  |

`base` is `clank/bridges` and the provider's name is its hostname. An
adapter is named `usb:<path>` (its USB device in sysfs, `2-1`, or `3-2.4`
behind a hub), `serial:<serial number>` or `tty:<ttyUSB3>`; the first two do
not move when the ttyUSB numbers do.

Bridges are brought up on demand and nothing is kept across a restart of
`bridged`. A bridge whose adapter is not plugged in waits for it, one whose
`serial2mqtt` exits is started again five seconds later, and the
`serial2mqtt`s die with `bridged`. A pacing in milliseconds, for a board
with no flow control, is passed to `serial2mqtt` as `-d`.

The retained state is republished at least once a minute, so its `uptime`
stays current, and the connection's Last Will is an empty retained state, so
a provider that dies or drops off the network leaves `list` rather than
leaving a stale state behind.

```
bridged 192.168.3.2 &
bridgectl 192.168.3.2 list
bridgectl 192.168.3.2 up benchhost serial:A9BKSP82 board1/serial 9600
bridgectl 192.168.3.2 up benchhost usb:3-2 board2/serial 115200 100
bridgectl 192.168.3.2 down benchhost board1/serial
```

`-r <dir>` reads `sys/` and `dev/` under a directory instead of `/`, for
testing with a made-up sysfs. nolibc's `readdir` seeks to each entry's
offset, which a 32-bit build cannot do on ext4 (its offsets are 64-bit
hashes), so keep such a tree on tmpfs; sysfs itself is fine.

## Building it

Both builds come from `smolcommon.mk`, a copy of smolutils' one; keep the two
in sync. The helpers are smolutils' too: its `inc/` does the option parsing,
the printing and the write loops, so a checkout of
[smolutils](https://github.com/fifteenhex/smolutils) has to be beside this
or named with `SMOLUTILSDIR`.

`bridged` and `bridgectl` also need [nanopb](https://github.com/nanopb/nanopb),
which is a submodule here because the committed generated code only builds
against the nanopb that made it: `git submodule update --init nanopb` (or
`git clone --recurse-submodules`), or `NANOPBDIR` for a checkout somewhere
else. Its URL is relative (`../nanopb.git`), so it is fetched from beside
wherever this was cloned from. `bridge.pb.[ch]` are committed, so no Python
is needed to build;
`make proto` remakes them from `bridge.proto` with nanopb's own generator,
which needs `protoc` and `python3-protobuf`.

`make` builds them all against the host's libc, into `<prog>.libc.elf`:

```
make SMOLUTILSDIR=/path/to/smolutils
./smolmqtt_test.libc.elf 192.168.3.2
```

`SMOL_ARCH` adds the static nolibc build. It needs a cross prefix, nolibc and
nolibc-extensions, plus `NOPIE=1` for a nolibc that cannot relocate itself:

```
make SMOL_ARCH=x86_64 CROSS_COMPILE=x86_64-linux-gnu- NOPIE=1 \
     SMOLUTILSDIR=/path/to/smolutils \
     NOLIBCDIR=/path/to/linux/tools/include/nolibc \
     NOLIBCEXTDIR=/path/to/nolibc-extensions
```

`SMOL_ARCH` is one of `x86_64`, `cortexa7`, `cortexa9`, `68000`, `68030`,
`68040`, `68060`, `sh3`, `sh4`. Output is `<prog>.<arch>.elf`, stripped, with the
symbols in `<prog>.<arch>.elf.dbg` beside it, so one tree holds several
targets. Add `UAPIDIR=/path/to/uapi/include` when the target's kernel headers
are not this machine's. `V=1` prints the command lines.

## Installing it

`make install` puts the libc build in `/usr/bin` under plain names (no
`.libc.elf`), the systemd unit below in `/usr/lib/systemd/user` and the
example configuration in `/usr/share/doc/smolmqtt/examples`. `DESTDIR`,
`prefix`, `bindir`, `userunitdir` and `docdir` are all overridable:

```
make SMOLUTILSDIR=/path/to/smolutils
sudo make install
```

The static builds are not installed; `rootfs.tarwak.json` already says where
they go in a rootfs.

## Running a bridge under systemd

`systemd/file2mqtt@.service` is a **user** unit template: one instance per
directory served, running as you, with no root anywhere. Each instance reads
one file named after it:

```
mkdir -p ~/.config/smolmqtt/file2mqtt
cp /usr/share/doc/smolmqtt/examples/file2mqtt.conf.example \
   ~/.config/smolmqtt/file2mqtt/clie.conf
$EDITOR ~/.config/smolmqtt/file2mqtt/clie.conf     # DIR, BROKER, TOPIC, OPTS
systemctl --user daemon-reload
systemctl --user enable --now file2mqtt@clie
```

So a list of directories and topics is a directory of little conf files, and
the bridges are `file2mqtt@<name>` for each. `systemctl --user status
'file2mqtt@*'` and `journalctl --user -u 'file2mqtt@clie'` are the usual
things; each instance logs under `file2mqtt@<name>`.

One bridge per directory is on purpose. `file2mqtt` serves one directory on
one topic, and a bridge for each means they are enabled, restarted and
watched separately, and one directory going wrong does not take the rest
with it. Two bridges on *one* topic is the thing to avoid: both answer
every request on it.

If the directories belong to boards listed in
[clankercontrol](https://github.com/fifteenhex/clankercontrol)'s
`targets.toml`, its `clank-bridges` writes these conf files and enables the
instances for you, taking each board's broker and topic from there:

```
clank-bridges setup --root /srv/tftp ebaz e17
```

Notes worth having:

- `loginctl enable-linger $USER` is needed for user units to start at boot
  and keep running when you are not logged in. Without it they come up when
  you log in and go when the last session ends.
- A dropped broker exits the bridge, so systemd restarts it every five
  seconds for ever; the unit turns the start rate limit off so a long
  outage can never make systemd give up. A bridge that keeps failing is a
  broker that is not there or a conf file that is wrong -- the journal says
  which.
- `OPTS` is split on whitespace, the other three settings are each one
  argument, so a directory with a space in its name is fine.
- `ExecStartPre` checks the directory exists, since `file2mqtt` would
  otherwise sit there answering every request with an error. `systemctl
  --user status` names the check when it is what failed.
- A glob (`systemctl --user restart 'file2mqtt@*'`) only matches units
  systemd has loaded, which includes failed ones from earlier attempts.
  `systemctl --user reset-failed 'file2mqtt@*'` clears those out.
- A broker that vanishes *without* a FIN is noticed by `file2mqtt`'s
  keepalive (see above): it exits within a minute and the unit restarts it.

## Debian package

`debian/` builds a `smolmqtt` package of everything `make install` lays
down:

```
sudo apt install build-essential debhelper
git clone https://github.com/fifteenhex/smolutils.git ../smolutils
git submodule update --init nanopb
dpkg-buildpackage -b -us -uc
sudo apt install ../smolmqtt_*.deb
```

**That smolutils checkout is not optional, and it has to be a sibling of
this tree.** Its `inc/` headers do the option parsing, the printing and the
write loops, and they are not packaged anywhere, so the build looks for
`../smolutils` and stops before compiling anything when it is not there:

```
SMOLUTILSDIR=/home/you/smolmqtt/../smolutils is not a smolutils checkout.
```

`make deb` does the same, with the smolutils checkout from `SMOLUTILSDIR`
like every other target, so `make deb SMOLUTILSDIR=/path/to/smolutils`
needs no environment. The package comes out the same whatever else is on
that command line: it is built from `debian/rules`, and `make deb
KEEPALIVE=5` does not reach it. CI builds it this way, installs it and
runs the roundtrip test from `/usr/bin`.

A checkout somewhere else is fine if you say where it is:

```
SMOLUTILSDIR=/path/to/smolutils dpkg-buildpackage -b -us -uc
```

`debuild` scrubs the environment down to a whitelist, though, so there it
has to be `debuild -e SMOLUTILSDIR -b -us -uc` or the variable is dropped
on the way and the build stops exactly as above.

The package is built with Debian's own compiler and linker flags, and the
symbols the build keeps in `<prog>.libc.elf.dbg` end up in the `-dbgsym`
package rather than being thrown away.

## DTR/DSR flow control

Linux termios only does RTS/CTS, so `-f dtr` is by hand: with a null modem
the far end's DTR arrives on our DSR, and `serial2mqtt` waits for it before
each few bytes. Off by default, since a device that never drives DTR would
stall every write until the timeout.

## Rootfs tarball

`rootfs.tarwak.json` lays the static binaries out under `/bin`. Adding `TARWAK`
to the static build above produces `smolmqtt.<arch>.tar`:

```
make SMOL_ARCH=x86_64 CROSS_COMPILE=x86_64-linux-gnu- NOPIE=1 \
     NOLIBCDIR=/path/to/linux/tools/include/nolibc \
     NOLIBCEXTDIR=/path/to/nolibc-extensions \
     TARWAK=/path/to/tarwak
```

[tarwak](https://github.com/fifteenhex/tarwak) builds the tarball.
