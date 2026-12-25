# Wolfang WS03 — SD-card root

Root a **Wolfang WS03** pan/tilt Wi-Fi camera using nothing but a microSD card.
No case opening, no soldering, no UART, no network attack. You write two small
text files to a FAT32 card, boot the camera once, and you have a root shell.

The method is a command injection in the camera's **factory-mode handler**: an
unsigned `jd_factory.ini` on the SD card is parsed by the vendor app, and two of
its keys are copied unfiltered into a shell command. It was found and confirmed
on a real WS03; see [How it works](#how-it-works) for the full chain.

- **SoC:** Anyka AK3918AV130_B (single ARM926 core)
- **App:** vendor `gv_ipc` build (osaio / "apeman2" family)
- **Confirmed firmware:** `10.1.85` (root obtained, `uid=0`)
- **Code-confirmed:** `10.1.52` (same functions, different offsets)
- **Likely (unconfirmed):** other cameras on the same `gv_ipc` codebase —
  GNCC, Yoton, Nooie and other Wolfang models. If you try one, please open an
  issue with the result.

---

## ⚠️ Read this first — security warning

This is a **persistent root hook**. Once the one-time injection is done, the
camera runs `/mnt/sdcard/i` **as root on every boot** while a card with that
file is inserted. That cuts both ways:

- It is also a **physical-access backdoor.** Anyone who can slip a microSD card
  into the slot gets root on your camera at the next boot. Treat the SD slot as
  a trust boundary.
- The example boot hook in this repo starts an **unauthenticated root telnet**
  on port 23, purely so you can get in the first time. **Do not leave that
  running.** As soon as you are in, replace it with something authenticated
  (dropbear with a key, or a minimal purpose-built agent) and/or firewall the
  camera off the internet. See [Hardening](#hardening).
- This is a surveillance camera. Rooting it does not make it more private by
  itself — the vendor firmware still runs. If privacy is the goal, your next
  step is blocking its outbound cloud traffic at the router.

Only do this to **a camera you own.** You are responsible for what you run on it.

---

## What you need

- The WS03 (or a sibling on the same firmware family).
- A microSD card the camera accepts, formatted **FAT32**.
- A way to reach the camera once telnet is up (same LAN).
- Optional but **strongly recommended:** a full SPI-NOR flash backup before you
  start (see [Backup first](#backup-first)).

---

## Quick start

1. **Back up the flash** if you can (see below). The one-time factory step
   deletes `/conf/gv.json` (cloud pairing + Wi-Fi MAC); back it up or at least
   write down the MAC.
2. Format a microSD card as FAT32. Copy onto its **root**:
   - [`payload/jd_factory.ini`](payload/jd_factory.ini) — the injection
   - [`payload/i`](payload/i) — the boot hook (make it executable: `chmod +x i`
     — not strictly required, it is run as `sh i`)
3. Insert the card, power the camera on. It enters factory mode once, writes the
   injected values into `/conf/factory.json`, and runs your hook.
4. **Delete `jd_factory.ini` from the card** (leave `i`). The injection is now
   persistent in `factory.json`; the ini is only needed for that first boot.
5. `telnet <camera-ip> 23` → you are root. Check `/mnt/sdcard/jb/run.log` on the
   card for boot output.

To **undo**: boot once with [`payload/jd_factory_reset.ini`](payload/jd_factory_reset.ini)
renamed to `jd_factory.ini` on the card. It resets the two keys to their real
defaults and scrubs the injected values from `factory.json`.

---

## How it works

The vendor app `ipc` has a "factory mode" that, among other things, reads
`/mnt/sdcard/jd_factory.ini` (and `/conf/tmp_jd_factory.ini`). Two of the INI
keys it parses are the PTZ motor GPIO sequences, `ptz_gpioV_seq` and
`ptz_gpioH_seq`. Each is copied with `snprintf(dst, 12, "%s", value)` (so up to
11 bytes) **with no validation**, then both are interpolated into:

```
insmod /app/drivers/gv_step_motor.ko g_motor_gpioV_seq=%s g_motor_gpioH_seq=%s
```

which is executed through `gv_exec` = `/bin/sh -c "..."`. Classic shell
injection. This runs on **every** boot (normal and factory), gated only on the
PTZ product type being 1 or 8.

The injected values also get persisted into `/conf/factory.json`, so after the
first factory boot the injection fires on every normal boot **even with the
`jd_factory.ini` removed**.

**The payload** (`payload/jd_factory.ini`):

```ini
[factory]
ptz_gpioV_seq=;cd /mnt;
ptz_gpioH_seq=;sh s*/i
```

The resulting shell line becomes:

```
insmod /app/drivers/gv_step_motor.ko g_motor_gpioV_seq=;cd /mnt; g_motor_gpioH_seq=;sh s*/i
```

which the shell splits into:

1. `insmod ... g_motor_gpioV_seq=` — `insmod` with no real seq args, so the
   motor driver falls back to its built-in defaults `0,1,2,3`. **The motors keep
   working and the camera does not boot-loop.** (This is why the payload uses
   empty values rather than garbage.)
2. `cd /mnt`
3. `g_motor_gpioH_seq=` — an empty variable assignment that harmlessly absorbs
   the leftover text.
4. `sh s*/i` — the glob `s*/i` expands to `sdcard/i`, so this runs
   `/mnt/sdcard/i` through `sh`. It works even though the FAT32 card is mounted
   **noexec**, because the file is passed as an argument to `sh`, not executed
   directly.

Each key must stay within 11 bytes — the payload above is crafted to fit.

`/mnt/sdcard` is mounted **before** the PTZ init runs (confirmed from boot-log
ordering), so the hook is already reachable at the moment the injection fires.

### The boot hook (`payload/i`)

Runs as root. The example here mounts `devpts`, starts a throwaway root telnet,
and (optionally) launches the RTSP restreamer. Read it — it is short — and edit
it to do whatever you actually want. See [Hardening](#hardening) before you rely
on it.

---

## Backup first

Entering factory mode runs `rm /conf/gv.json` **before** reading the ini, which
unpairs the camera from the cloud app and drops its stored Wi-Fi MAC (a new one
is generated). Nothing else is lost, but you want a way back:

- Best: dump the whole 8 MiB SPI-NOR flash (e.g. once you have a root shell,
  `cat /dev/mtd0 > /mnt/sdcard/mtd0.bin` etc. for each `mtd`, or read it with a
  programmer) **before** your first factory boot if you can reach a shell some
  other way — otherwise dump it immediately after, as your baseline.
- At minimum: note the camera's Wi-Fi MAC before you start.

---

## RTSP restreamer (bonus)

Once you have root, `restreamer/` contains **`vidcat`**, a small read-only RTSP
server. It attaches the vendor encoder's shared-memory ring **read-only**,
pulls the already-encoded H.264 (no re-encode, no CPU cost, no interference with
the vendor app) and serves it as plain RTSP that any client (go2rtc, VLC, ffmpeg)
can pull. This gives you a local, cloud-free video feed.

See [`restreamer/README.md`](restreamer/README.md) for build and usage, and
[`restreamer/shm-layout.md`](restreamer/shm-layout.md) for the full
reverse-engineered memory layout.

---

## Hardening

The shipped `i` opens **unauthenticated root telnet** — fine for the first login,
dangerous to leave. Once you are in, do at least one of:

- Replace telnet with **dropbear** using public-key auth, and remove the
  `telnetd` line from `i`.
- **Block the camera's internet access** at your router (it will still work on
  the LAN). The vendor firmware is still running and still phones home.
- Keep the SD card in the camera only as long as you need the hook; remember
  that *any* card with an `i` file now runs as root, so don't reuse that card
  casually.

---

## Other SD routes we tried (that don't work)

So you don't waste time:

- `akv130L*.bin`, `jd_factory_test.bin` — the real firmware/factory-test
  updaters are **Ed25519-signed**; no public key, so no go. Don't put these
  filenames on a card.
- `wifitest/`, `Factory/config.sh`, `autorun.sh`, `tuya.dat`, `enable_telnetd.dat`,
  `syscfg.ini`, `debug.ini`, and the other names from older Wansview / Victure /
  Nooie `gv_ipc` builds — **not referenced** in this firmware's init chain.
- `jd_laohua/` — works but harmless (runs an aging-test log thread; no code exec).
- SD-boot ROM mode — no evidence this SoC exposes one without opening the case
  (only UART / USB recovery, both internal).

---

## Credits & references

- Found by reverse-engineering the stock firmware. All of the technical content
  here (the injection, the shared-memory layout, `vidcat.c`) is original RE of
  vendor binaries shared by many units of this camera family — no third-party
  code is bundled.
- A public sibling dump (a Yoton WS03 on `10.1.52`) was used to cross-check
  offsets; it is **not** redistributed here. See the OpenIPC firmware tracker
  (search issue *"Yoton WS03"* / `OpenIPC/firmware#2962`) for that dump.

No warranty. This can brick or unpair your camera. You do this at your own risk,
on hardware you own.
