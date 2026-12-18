# systemd units

`xnvme-homi@.service.in` runs a HOMI server, one instance per `homi_id`, with
`homi.conf.example` as the configuration to copy into `/etc/xnvme/`.

It is a template rather than a finished unit: `@libexecdir@` is substituted at
configuration time so the installed unit names the `xnvme-homi` from the same
build. Read the generated unit from the build directory, not this file, when
checking what a given build installs.

`xnvme-qublk@.service.in` is the same thing for the `qublk` ublk server, one
instance per ublk device id, with `qublk.conf.example` naming the backing
device: `systemctl start xnvme-qublk@1` serves `/dev/ublkb1`. It reports
started once the block device node appears, so a client can do I/O the moment
`systemctl start` returns. After a crash, the automatic restart deletes the
ublk device the dead server left behind, except while something such as a
mount still holds it, in which case the restarts fail until it is unmounted
and `systemctl reset-failed` and `systemctl start` bring the unit back. After a
crash under load on a kernel before 6.15, the node of the dead server stays
until its requests time out (30 s by default), so the unit reports started
before the new server is ready.

The build installs both files by default where systemd is present, which
`-Dsystemd=disabled` turns off and `-Dsystemd_unitdir=` relocates. Setup,
multiple instances, and probing a running server are documented under
`docs/tools/homi/`, which is where to look rather than here.
