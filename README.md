# Wolfang WS03 — SD-card root

Root a **Wolfang WS03** (Anyka AK3918AV130, `gv_ipc`/osaio firmware) with just a
microSD card — no soldering, no UART, no network attack. An unsigned
`jd_factory.ini` on the card is parsed by the vendor app, and two of its keys are
copied unfiltered into a shell command, so you get a root boot hook.

Confirmed on firmware **10.1.85** (`uid=0`). Likely works on sibling cameras on
the same `gv_ipc` family (GNCC/Yoton/Nooie) — unconfirmed; open an issue if you try.

> ⚠️ This is a **persistent root hook**: once set, the camera runs `/mnt/sdcard/i`
> as root on every boot a card is present — i.e. also a physical-access backdoor.
> The example `i` opens an **unauthenticated root telnet on port 23** for first
> login; don't leave that running. Only do this to a camera you own.

## Files

- [`payload/jd_factory.ini`](payload/jd_factory.ini) — the injection
- [`payload/i`](payload/i) — the root boot hook (edit it to do what you want)
- [`payload/jd_factory_reset.ini`](payload/jd_factory_reset.ini) — undo

## Steps

1. (Recommended) dump the flash first — the first boot runs `rm /conf/gv.json`,
   which unpairs the camera and regenerates its Wi-Fi MAC. At least note the MAC.
2. Format a microSD as **FAT32**. Copy `jd_factory.ini` and `i` to its root.
3. Insert, power on. It injects into `/conf/factory.json` and runs `i`.
4. Delete `jd_factory.ini` from the card (keep `i`) — the hook is now persistent.
5. `telnet <camera-ip> 23` → root. Boot log: `/mnt/sdcard/jb/run.log`.

**Undo:** boot once with `jd_factory_reset.ini` renamed to `jd_factory.ini`.

## How it works (short)

`ptz_gpioV_seq`/`ptz_gpioH_seq` from the ini are interpolated unfiltered into
`insmod .../gv_step_motor.ko g_motor_gpioV_seq=%s g_motor_gpioH_seq=%s`, run via
`/bin/sh -c`. The payload closes the `insmod` early (so the motors fall back to
defaults and the camera doesn't boot-loop) and runs `sh sdcard/i` as root.

## Restreamer (bonus)

[`restreamer/`](restreamer/) has `vidcat` — a read-only RTSP server that pulls the
encoder's shared-memory ring and republishes the H.264 locally (no re-encode, no
cloud). See its README.

---

MIT. No warranty — this can brick or unpair your camera. Offsets cross-checked
against a public Yoton WS03 dump (OpenIPC/firmware#2962), not redistributed here.
