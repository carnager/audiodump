# audiodump: the plan

audiodump rips audio CDs accurately and answers over an HTTP API: what disc is
in which drive, which release it is, and a rip as a job, with its progress, that
can be stopped. It tags the files with the release it was given, any release,
including a digital one. Melody talks to it through a plugin, the same way it
talks to karmad; everything else (identifying again, naming, moving into the
library) stays with Melody.

It is a port of [cyanrip](https://github.com/cyanreg/cyanrip), not a new
ripper: cyanrip's reading, offset handling and verification are what make a
rip trustworthy, and they are carried over as literally as possible. What
changes is around them: no interactive command line, a lookup of any release by
its MBID, and an API in place of a terminal.

## Why not cyanrip itself

- cyanrip's `-R` only accepts releases that hold the disc's disc ID. A digital
  release holds none, so it can never be chosen, though its tracks may fit
  the disc exactly.
- It is a program run once per disc, its progress written for a terminal. A
  client can only parse that, guess whether it ended well, and stop it by
  killing it.
- It has no queue and no notion of drives being watched.

## Language, licence, dependencies

- **C** (C17), so the port stays near cyanrip's code line for line and can
  be compared with it. Linux first; cyanrip's Windows and macOS code is left
  out until wanted.
- **Licence:** cyanrip's sources are LGPL-2.1-or-later. audiodump stays
  LGPL-2.1-or-later, or goes GPL-3.0-or-later (open question below). Either
  way, ported files keep cyanrip's copyright lines beside ours.
- **Build:** meson, as cyanrip.
- **Kept from cyanrip:** libcdio, libcdio-paranoia, FFmpeg (libavcodec,
  libavformat, libavutil, libswresample), libcurl.
- **Dropped:** libmusicbrainz5 (XML, disc ID only), libqrencode,
  libchromaprint.
- **New:**
  - libmicrohttpd (LGPL-2.1+) for the API and its event stream;
  - jansson (MIT) for JSON, in place of cyanrip's minimal `json.c` reader,
    because audiodump writes JSON too;
  - libudev, to learn when a disc goes in or out.

## What is ported from where

| cyanrip | audiodump | How |
| --- | --- | --- |
| `cyanrip_main.c`: `cyanrip_ctx_init`, TOC reading, `crip_fill_mcn`, `track_read_extra` (ISRC, preemphasis) | `disc.c` | Ported. The TOC and its facts become a plain struct, so the API can return them without starting a rip. |
| `cyanrip_main.c`: `setup_track_offsets_and_report`, `setup_track_lsn` (pregaps, the hidden track before track 1, gaps, the offset as whole and partial frames) | `layout.c` | Ported literally; the most error-prone part. Logging is split from the computation, so the layout can be tested alone. |
| `cyanrip_main.c`: `cyanrip_rip_track`, `cyanrip_read_frame`, the retry passes, `get_media_changed`, `sample_peak_rel_amp` | `rip.c` | Ported. `quit_now` becomes a per-job stop flag; progress goes to a callback instead of the terminal. |
| `cyanrip_main.c`: `search_for_drive_offset`, `search_for_offset` | `offset.c` | Ported. Offered as its own job: find this drive's offset with a disc AccurateRip knows. |
| `cyanrip_main.c`: `cyanrip_rip_data_track`, `data_sector_edc_ok` | `data.c` | Stage 4: data tracks are detected and logged from stage 1 on, but ripped later. |
| `checksums.h` (EAC CRC32, AccurateRip v1, v1 at 450 frames, v2) | `checksums.h` | Copied unchanged. |
| `accurip.c` (disc IDs, the database query, matching) | `accurip.c` | Ported; only the HTTP call changes to audiodump's libcurl wrapper. |
| `discid.c` (MusicBrainz disc ID) | `discid.c` | Copied. |
| `cyanrip_encode.c` (FFmpeg decode and encode, FIFOs, EBU R128) | `encode.c` | Ported for FLAC only; Melody converts to anything else. The FIFOs (`fifo_*.c`) come with it. ReplayGain stays (cyanrip measures it while ripping). |
| `cue_writer.c` | `cue.c` | Ported; it must keep writing one `FILE` per track, which Melody now reads as whole files. |
| `cyanrip_log.c` (the rip log) | `riplog.c` | Ported, so the `.log` matches cyanrip's. The terminal logging and FFmpeg log capture become the daemon's own log. |
| `musicbrainz.c` (libmusicbrainz5) | `release.c` | **Rewritten** on MusicBrainz's JSON web service: a release by MBID (any release), and the releases that hold a disc ID. |
| `coverart.c` | `cover.c` | Ported: the front cover from the Cover Art Archive, embedded and saved as `cover.jpg`. |
| `naming.c` | `naming.c` | Reduced to one configurable folder and file pattern: Melody renames and moves anyway. |
| `acoustid.c`, `qrcode.c`, `fun512.c`, `genopt.*`, the option parsing in `main` | -- | Dropped. |
| `tests/` (CUE/BIN images ripped through libcdio's image driver, `gen_fixtures.py`, `rip_images.py`) | `tests/` | Kept as the test base, with its fixtures. |

## A release for the disc

A release is chosen by its MBID, or from those holding the disc ID; the API
offers both.

- **Reading:** `ws/2/release/<mbid>?inc=recordings+artist-credits+labels+isrcs+release-groups+media`
  with audiodump's User-Agent, at most one request a second, as MusicBrainz
  asks.
- **Fitting:** each medium is set against the disc's audio tracks:
  1. the same number of tracks;
  2. every track's length within two seconds of the disc's.

  A disc ID match skips this. The answer names the media that fit, best first
  (a three-disc album fits one of three), and how far each track is off. A
  medium that does not fit can still be chosen, which the API says plainly.
  Many digital releases have no lengths at all; those match on track count
  alone, said so.
- **Tags:** Vorbis comments under the names Picard and Melody use: title,
  artist, album, album artist, track and disc numbers with totals, date,
  original date, label, catalogue number, barcode, ISRC, media, the release's
  type, status and country, and the MusicBrainz IDs (release, release group,
  recording, track, artists). Facts of the rip go into the log, not the tags.
  The ISRC read from the disc wins over the release's when both are there,
  and the log says where they differ.

## The API

HTTP/1.1 and JSON at `/api/v1`. It listens on `127.0.0.1:5040` by default;
another address is set in the configuration. Every request carries
`Authorization: Bearer <token>`. The token is made on first start and kept
in `~/.config/audiodump/token`. There is no TLS, as with Melody: use a
reverse proxy or WireGuard.

| Method and path | Does |
| --- | --- |
| `GET /drives` | The drives, each with its device, model, read offset (known or not), and its disc, if any: TOC, MCN, disc ID, AccurateRip IDs, CD-Text. |
| `GET /drives/{id}/releases` | The releases holding the disc's disc ID, each with the medium that is the disc. |
| `GET /drives/{id}/fit?release=<mbid>` | How a release's media fit the disc (above). |
| `POST /drives/{id}/eject` | Ejects, unless a rip is running. |
| `POST /rips` | Starts or queues a rip: `{drive, release, medium, folder?, retries?, pregap?}`. Without a release it rips untagged, with the TOC's track numbers and CD-Text. |
| `GET /rips`, `GET /rips/{id}` | The rips, each with its state (`queued`, `reading`, `verifying`, `done`, `failed`, `stopped`), the track being read, per-track progress, retries, errors, AccurateRip results, and when done, the folder and the files. |
| `DELETE /rips/{id}` | Stops it at the next frame. The unfinished track's file is removed; finished tracks stay and are listed. |
| `POST /drives/{id}/offset` | Finds the drive's offset with the disc in it, as cyanrip's `-f`; the result is kept per drive model. |
| `GET /events` | Server-sent events, so a client need not poll: `disc` (in, out), `rip` (state changes), `progress` (at most twice a second per rip). |

Each drive rips one disc at a time; a second rip for a busy drive waits.
Rips on different drives run side by side. A rip's answer is kept until the
daemon restarts, and its log is kept with the files for good.

### Where files go

Into the configured folder (default `~/Music/Rips`), by the naming pattern
(default `{albumartist}/{album}{ (disc)}/{disc}.{track} - {title}`), with
the `.cue`, the `.log` and `cover.jpg` beside them. A target that exists is
never overwritten: the rip refuses before reading.

## The daemon

- **Running:** a systemd user unit, `audiodump.service`.
- **Drive access:** the drive needs read access. logind gives it to the
  person at the seat; a headless server needs the `optical` group.
- **Configuration:** `~/.config/audiodump/audiodump.conf`, in the same plain
  `key = value` form as `melodyd.conf`:
  - address,
  - output folder and naming pattern,
  - retries,
  - per-drive offsets when they are set by hand.
- **Watching drives:** udev media-change events are watched, so `GET /drives`
  is always current and `disc` events reach clients without polling.
- **Disc changes during a rip:** a disc taken out mid-rip stops the rip
  (cyanrip's media-changed check).

## Testing

- **cyanrip as the reference.**
  - On its own image fixtures, audiodump must give the same decoded audio
    (MD5 of the PCM), the same EAC CRC and AccurateRip checksums, and the
    same `.cue`.
  - The same must hold on at least three real discs:
    - one with a pregap or a hidden track before track 1;
    - one with a data track;
    - one multi-disc album (Out of Control will do).
- **Unit tests** for what can be wrong without a drive:
  - the layout of tracks, gaps and offsets (positive, negative, larger than a
    frame);
  - the checksums against known values;
  - fitting a release to a TOC;
  - the tags written;
  - naming.
- **Faults on purpose.** A test source wraps an image and fails or alters
  chosen frames. It checks that:
  - the retry passes notice;
  - the log says so;
  - a stopped rip leaves no half file.
- **The API** is tested against a daemon reading images instead of a drive.

## Stages

Each stage ends usable, and is checked before the next begins.

1. **A ripping core and a command line.** `audiodump rip --device /dev/sr0
   --offset 6 <folder>` rips a disc untagged: TOC, layout, reading with
   retries, checksums, AccurateRip, FLAC, `.cue` and log. Ends when it matches
   cyanrip on the fixtures and the real discs above.
2. **A release, any release.** Look-up by MBID and by disc ID, fitting,
   tags, cover. `audiodump rip --release <mbid>`. Ends when Out of Control
   rips tagged from its digital release, all three discs.
3. **The daemon.** The API, rips as jobs with a queue, events, watching
   drives, eject, offset finding, token, systemd unit. Ends with a disc ripped
   from `curl` alone, stopped halfway once, then finished.
4. **Melody's plugin, in Melody's `plugins/audiodump`.**
   - **A panel:**
     - the disc, and the releases its disc ID finds;
     - a field for an MBID, with how it fits;
     - **Rip**, then each track with its progress, retries and AccurateRip
       result.
   - **A status entry:** "Ripping CD 2 · 7/18".
   - **When it's done:** `melody://list/add?name=Rips&path=<folder>`.
   - Settings: the address and the token.
   - Data tracks are ripped from this stage on.
5. **Later, when wanted:**
   - CTDB verification and repair;
   - the phone following a rip through `/events`;
   - other output formats;
   - Windows and macOS.

## Open questions

- **Licence:** LGPL-2.1-or-later as cyanrip, or GPL-3.0-or-later?
- **Port:** is `127.0.0.1:5040` free on your machines, and should audiodump on
  gemenon listen on the LAN from the start?
- **Releases without lengths:** should a release with no track lengths be
  allowed without a warning? Many digital releases have them, but not all.
- **Upstream:** should audiodump propose the `-R` change for digital releases
  to cyanrip upstream as well?
