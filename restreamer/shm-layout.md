# Wolfang WS03 (osaio/gv_ipc, AK3918AV130): layout of the "mdq" shared-memory ring

Static analysis only. Nothing was executed and no device was touched.

**Binaries.** `libgv_core.so` holds all `gv_mdq_*` / `gv_ring_*` code and is byte-identical in our 10.1.85 unit's app and in
the public copy (md5 `cf91bfdf7455fd7c1173f432eb37c308`), so every core offset below applies to both. `ipc` and `libgv_ipc.so`
differ between the two. Their ring sizes and push wrappers were re-checked on our `ipc` (call sites 0x25570-0x256d0)
and match. The video push callback, encoder glue and thread arguments were read from the **public** copies only.

Tags: **[C]** = confirmed from disassembly; **[I]** = inferred.

## 1. Segments

| num | key | shm size | ring capacity | max frame | content |
|---|---|---|---|---|---|
| 0 | `ftok("/",1)` | 524380 | 0x80000 | 0x40000 | **main / HD video** |
| 1 | `ftok("/",2)` | 524380 | 0x80000 | 0x40000 | SD video |
| 2 | `ftok("/",3)` | 32860 | 0x8000 | 0x4000 | audio |

- [C] Sizes: `ipc` calls `gv_mdq_init(num, queue_size, frame_limit)` (public ipc 0x23224-0x23254). shm size = capacity + 0x5C.
  Project id = num+1 (`gv_mdq_init` 0xaaf8).
- [C] Channel mapping: `gv_mpp_init` (libgv_ipc 0x1ca78-0x1cabc) starts thread `gv_video_hd` with arg 0 and `gv_video_sd`
  with arg 1. The thread passes that number to the video callback (0x1a204), and `ipc` 0x2072c uses it as the mdq num.
  Audio pushes num 2 (`ipc` 0x23338).
- [I] "HD" comes from the thread name. Confirm resolution at runtime by parsing the SPS.

## 2. Segment header (little-endian, offsets from the shmat address)

```c
/* all integers LE; offsets are from the segment base */
struct mdq_shm {
    /* 0x00 */ uint8_t  lock_type;      /* [C] 0 = process-shared pthread_mutex (gv_lock_init 0x5a44) */
    /* 0x01 */ uint8_t  _pad0[3];
    /* 0x04 */ uint8_t  mutex[32];      /* [C] pthread object; [I] NPTL: int __lock at 0x04, 0 = free */
    /* 0x24 */ uint8_t  proj_id;        /* [C] 1,2,3 */
    /* 0x25 */ uint8_t  _pad1[3];
    /* 0x28 */ uint32_t capacity;       /* [C] 0x80000 or 0x8000 */
    /* 0x2C */ uint32_t user_size;      /* [C] 4 */
    /* 0x30 */ uint32_t write_pos;      /* [C] one past the terminator byte; init 1 */
    /* 0x34 */ uint32_t used;           /* [C] bytes in use including terminator; init 1 */
    /* 0x38 */ uint64_t push_count;     /* [C] records reserved so far = seq of the next one */
    /* 0x40 */ uint64_t newest_seq;     /* [C] LAZY cache, see note */
    /* 0x48 */ uint64_t oldest_seq;     /* [C] seq of the record at oldest_pos */
    /* 0x50 */ uint32_t newest_pos;     /* [C] LAZY cache, see note */
    /* 0x54 */ uint32_t oldest_pos;     /* [C] ring offset of the oldest record (tail) */
    /* 0x58 */ uint32_t frame_limit;    /* [C] user area: 0x40000 / 0x4000 */
    /* 0x5C */ uint8_t  data[/*capacity*/];
};
```

- There is **no magic and no version field** [C]. Sanity-check `proj_id`, `capacity`, `user_size==4` and `frame_limit`.
- `newest_pos` / `newest_seq` are only advanced when someone calls push or `iter_ctrl(newest)` (0xbbec). They can lag and are
  not updated atomically as a pair. A read-only reader should ignore them and walk from the oldest record.
- All positions are **offsets into `data`**, modulo `capacity` [C]. There are no pointers in the segment, so the attach
  address is irrelevant.

## 3. Record (there is no descriptor table; frames are inline in the byte ring)

```c
/* packed, UNALIGNED, any field may wrap around the end of data[] */
struct mdq_record {
    uint8_t  flag;          /* [C] 1 = committed; 0 = terminator / not yet written. Written LAST */
    uint32_t len;           /* [C] 16 + frame_len */
    struct mdq_info info;   /* 16 bytes */
    uint8_t  frame[len-16];
    uint32_t len_trailer;   /* [C] == len (used to step backwards) */
};                          /* total = len + 9 */

struct mdq_info {
    /* 0 */ uint32_t key;   /* [C] video: 1 = I frame, 0 = otherwise. Audio: always 1 */
    /* 4 */ uint32_t junk;  /* [C] never initialised by the producer (stack garbage); ignore */
    /* 8 */ uint64_t ts_ms; /* [C] CLOCK_MONOTONIC in ms (gv_mono_tms, libgv_core 0x63d0) */
};
```

- [C] There is **no codec id and no per-record sequence number**. The seq is positional: `oldest_seq` + index from the tail.
- [C] `ts_ms` is the time the app fetched the frame from the encoder (public ipc 0x1565ac), not a sensor PTS.
  The encoder `ts` and `seq_no` are not stored.
- [C] One record per encoder access unit: the callback concatenates all packs (public ipc 0x20770-0x207c8). It drops the
  frame if it exceeds 0x60000, and `mdq_push` rejects anything over `frame_limit`, so very large I frames can be missing.
- [I] Video is **Annex-B** (`00 00 00 01` start codes). Bytes are copied from the Anyka encoder unchanged, and the in-app
  payloaders look for NAL start codes. Not proven from a static constant; check the first 4 bytes at runtime.
- [C] `ipc` supports both H.264 and H.265 (`venc%d_enc_type`). Detect from the first NAL of a key frame: H.264 SPS has
  `(byte & 0x1F) == 7` (for example 0x67); H.265 VPS is `0x40 0x01`. Live observation says H.264.
- [I] Audio codec (A-law) was not verified.

## 4. Writer protocol (`gv_ring_push` 0xc040)

1. Lock the mutex.
2. Evict from the tail until the record fits, never past the newest committed record (returns -71 if it cannot).
3. Store `used`, `push_count++`, `oldest_pos`, then `oldest_seq` (in that order).
4. Write a 0 terminator after the space being reserved, and advance `write_pos`.
5. **Unlock.**
6. Without the lock: write `len`, payload, `len_trailer`, and last `flag = 1`. The record starts where the previous
   terminator was.

Consequences:
- `oldest_seq` is updated **before** any evicted byte is overwritten, so "copy, then re-check `oldest_seq <= my_seq`" is a
  sufficient seqlock. This is exactly what the vendor's `gv_ring_iter_pop` does, without any lock (0xc608-0xc618).
- `push_count` includes records that are still being written. Only `flag == 1` means readable.
- No memory barriers are used. [I] This is safe because the SoC is a single ARM926 core. Keep compiler fences and volatile
  reads anyway.

## 5. Library reader (for reference)

- `gv_mdq_pop_info` (0xb2a8): normally `iter_ctrl(next)` then reads the 16-byte info. Next position = `pos + len + 9`.
  Errors: **-71** (0x47) = nothing new; **-73** (0x49) = overrun.
- `gv_mdq_pop_data` (0xb4d4): copies the frame, then returns -73 if `seq < oldest_seq`.
- Resync (flag set by `gv_mdq_find_iframe` / `gv_mdq_locate`): searches backwards for `key == 1` (limit 1,800,000 ms),
  otherwise forwards.
- `gv_mdq_locate(t)`: `t <= 0` is relative to the newest timestamp, in ms.
- Do **not** call these from a separate process: `iter_ctrl` takes the mutex and writes into the segment.

## 6. Read-only reader algorithm (lock-free)

```text
open(num):
    key = ftok("/", num+1)
    id  = shmget(key, 0, 0)                 # NEVER IPC_CREAT
    b   = shmat(id, NULL, SHM_RDONLY)
    cap = u32(b+0x28)
    require u8(b+0x24)==num+1 && u32(b+0x2C)==4 && cap+0x5C == segment size

rd(pos, n): copy n bytes from b+0x5C+pos, splitting at cap (volatile reads)

# ORDER MATTERS: seq first, then position. The writer stores position first, so this order can only
# under-estimate the seq (harmless early resync), never over-estimate it.
tail():     s = u64(b+0x48); fence; p = u32(b+0x54); return (p, s)
alive(s):   fence; return u64(b+0x48) <= s

peek(pos, seq):                              # header of one record
    flag = rd(pos,1)
    if !alive(seq):            return OVERRUN
    if flag == 0:              return EMPTY
    len  = le32(rd(pos+1,4))                                # all positions mod cap
    if !alive(seq):            return OVERRUN               # check BEFORE trusting len
    if flag != 1 || len < 16 || len > 16 + u32(b+0x58) || len > cap-9: return CORRUPT
    info = rd(pos+5,16); trail = le32(rd(pos+5+len,4))
    if !alive(seq):            return OVERRUN
    if trail != len:           return CORRUPT
    return (len, info)

sync():                                      # start at the newest key frame
    (p,s) = tail(); best = none
    loop r = peek(p,s):
        OVERRUN or CORRUPT -> restart sync
        EMPTY              -> break
        if r.info.key == 1: best = (p,s)
        p = (p + r.len + 9) % cap; s += 1
    if best is none: sleep 20 ms; restart sync       # wait for an I frame
    (pos,seq) = best

main:
    sync()
    loop:
        r = peek(pos,seq)
        EMPTY   -> sleep 10 ms; continue             # if idle too long, re-open (see below)
        OVERRUN | CORRUPT -> sync(); continue        # tell the consumer there is a discontinuity
        frame = rd(pos+21, r.len-16)                 # pos+1+4+16
        if !alive(seq): sync(); continue             # torn copy: discard
        emit(frame, r.info.key, r.info.ts_ms)
        pos = (pos + r.len + 9) % cap; seq += 1
```

Each record is delivered exactly once because `seq` only increases. After a resync, drop anything with
`seq <= last_emitted_seq`.

## 7. Gotchas for a separate process

- **Never take the mutex.** It is process-shared but not robust [C] (`setrobust` is never called). A reader that dies while
  holding it blocks the camera's video thread. A read-only mapping makes this impossible.
- **Never create the segment.** `gv_shmalloc` tries `IPC_CREAT|IPC_EXCL` first; if the segment already exists it skips
  initialisation (0x55a4, `gv_ring_init` 0xc6c8). A segment created by the reader would leave `ipc` with an all-zero ring.
  If `shmget` fails with ENOENT, wait and retry.
- `gv_mdq_uninit` destroys the segment (`IPC_RMID`). An attached reader keeps seeing the old memory. When idle for a few
  seconds, run `shmget` again and re-attach if the id changed (also check `SHM_DEST` with `IPC_STAT`).
- If `ipc` crashes and restarts, the old segment is reused without reinitialisation; `resync` on CORRUPT covers that. A mutex
  left locked by the crash is the vendor's problem, not something the reader should touch.
- Records are unaligned. On ARMv5, assemble integers from bytes. Read u64 header fields as two u32 (they are not atomic).
- `ftok` depends on the inode and device of `/`, so run the reader in the same filesystem root as `ipc` (no chroot).
- The ring is 512 KiB. [I] At 1-2 Mbit/s that is only about 2-4 s of video: poll often and never block on the network
  inside the read loop (hand frames to another thread with a bounded queue).

## 8. To verify on the camera (read-only)

1. `ipcs -m` sizes match the table.
2. Header: `capacity`, `user_size`, `proj_id`, `frame_limit` as above.
3. First key frame of segment 1 starts with `00 00 00 01 67`; SPS resolution is higher than segment 2.
