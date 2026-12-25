# vidcat — read-only RTSP restreamer for the WS03

`vidcat` gives you a local RTSP feed from a rooted WS03 **without touching the
vendor app**. It attaches the `gv_ipc` encoder's SysV shared-memory ring
**read-only**, walks the lock-free byte ring, and republishes the already-encoded
H.264 access units as RTSP (RTP/AVP interleaved over the RTSP TCP connection). No
re-encode, no extra load on the SoC, and it never takes the segment mutex or
creates the segment — so it cannot disturb recording.

- `num 0` = main / HD stream (`ftok("/",1)`)
- `num 1` = SD stream (`ftok("/",2)`)

The full memory layout it relies on is documented in
[`shm-layout.md`](shm-layout.md) (static analysis of the vendor binaries).

## Build

It is a single C file, no dependencies. Cross-compile for the camera
(ARM, uClibc/musl soft-float, ARMv5):

```sh
# example with a musl ARM toolchain
arm-linux-musleabi-gcc -Os -static -o vidcat vidcat.c
# or uClibc, matching the camera's libc; -static avoids libc mismatches
```

Any `arm-*-linux-*eabi` toolchain targeting ARMv5 (ARM926) works. Static linking
is the simplest way to avoid libc version issues on the camera.

## Run (on the camera, as root)

```sh
./vidcat 0 8555 &   # HD on port 8555
./vidcat 1 8556 &   # SD on port 8556
```

Then pull from any client on the LAN:

```sh
ffplay rtsp://<camera-ip>:8555/
vlc    rtsp://<camera-ip>:8556/
```

Any RTSP path is accepted. The boot hook `payload/i` can launch both instances
automatically — copy the built `vidcat` binary to `/mnt/sdcard/jb/vidcat` and the
hook picks it up.

## go2rtc

See [`go2rtc.example.yaml`](go2rtc.example.yaml) for a minimal go2rtc stream
block. Replace `<camera-ip>` with the camera's address.

## Notes

- The ring is ~512 KiB (≈2–4 s of video). `vidcat` polls often and starts each
  client at the newest key frame.
- On `OVERRUN`/`CORRUPT` it resyncs to the next key frame, so a slow client gets
  a discontinuity rather than garbage.
- Read-only mapping means a crash of `vidcat` can never block the camera's video
  thread. This is the whole point of not using the vendor's library reader.
