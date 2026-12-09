# audiodump in detail

audiodump rips audio CDs accurately and answers over an HTTP API. It is a
port of [cyanrip](https://github.com/cyanreg/cyanrip): cyanrip's reading,
offset handling, verification, checksums, `.cue` and log are carried over as
literally as possible. What changes is around them:

- the files are tagged from **any** MusicBrainz release, given by its MBID,
  a digital one too, after checking how its tracks fit the disc;
- rips are jobs on a daemon, queued per drive, with progress as server-sent
  events, and they can be stopped;
- drives are watched with udev.

The plan it follows is [plan.md](plan.md).

## Building

Needs meson, a C17 compiler, FFmpeg (libavcodec ≥ 61.13, libavformat,
libavutil, libswresample, libavfilter), libcdio ≥ 2.0, libcdio-paranoia,
libcurl, jansson, libmicrohttpd and libudev.

```sh
meson setup build
ninja -C build
meson test -C build            # add -Dcyanrip=/path/to/cyanrip to compare with it
sudo ninja -C build install    # the binary, and the systemd user unit
```

## The command line

```sh
audiodump rip -s 6 ~/Music/Rips                     # untagged, CD-Text if any
audiodump rip -s 6 -R <release MBID> ~/Music/Rips   # tagged from a release
audiodump info                                      # the disc's TOC and IDs, as JSON
audiodump releases                                  # releases holding its disc ID
audiodump fit --release <MBID>                      # how a release fits the disc
audiodump offset                                    # find the drive's offset (cyanrip -f)
audiodump serve                                     # the daemon
```

`audiodump rip --help` lists the rest. The options keep cyanrip's letters
where cyanrip has them (`-s`, `-r`, `-Z`, `-p`, `-P`, `-S`, `-A`, `-C`, `-K`,
`-O`, `-W`, `-E`). `-d` takes a drive or a disc image (`.cue`, `.nrg`,
`.toc`). A drive's offset is required, as in cyanrip; once `audiodump offset`
has found it, or `offset.<vendor model>` is set in the configuration, it is
used without `-s`. A rip exits with 0 when done, 1 when it failed, 3 when
stopped (SIGINT or SIGTERM).

## Configuration

`~/.config/audiodump/audiodump.conf`, `key = value`, `#` for comments; all
optional:

| Key | Default | |
| --- | --- | --- |
| `address` | `127.0.0.1:5040` | Where the API listens |
| `folder` | `~/Music/Rips` | Where rips go |
| `pattern` | `{albumartist}/{album}{ (disc)}/{disc.}{track} - {title}` | Folders and file names |
| `retries` | `10` | Retries per frame |
| `device` | `/dev/sr0` | The drive the command line uses |
| `drives` | | Drives or images to serve besides udev's, `,` between |
| `udev` | `yes` | Whether to find and watch drives with udev |
| `contact` | | Added to the User-Agent MusicBrainz sees, e.g. an email |
| `offset.<vendor model>` | | A drive model's offset, set by hand |

Offsets audiodump finds are kept in `~/.config/audiodump/offsets`; one set by
hand wins. The API token is made on first start, in
`~/.config/audiodump/token` (mode 0600); `audiodump token` prints it.

### Naming

`{key}` is replaced by the value; `{text key text}` gives the text around it
only when the key has a value. Keys: `albumartist`, `artist`, `album`,
`title`, `track`, `tracktotal`, `disc`, `totaldiscs`, `year`, `date`, `label`,
`catalognumber`, `discid`. `disc` has a value only when the release has more
than one medium, so a single disc has no disc number anywhere. Track numbers
are padded as cyanrip pads them. The `.cue` and `.log` are named after the
folder, the cover is `cover.jpg` (or `.png`). Characters a file system or
Windows would refuse are replaced with look-alikes, as cyanrip does. A file
that exists is never overwritten: the rip refuses before reading.

## The daemon

```sh
systemctl --user enable --now audiodump.service
```

The drive needs read access: logind gives it to the person at the seat; a
headless server needs the `optical` group. On SIGTERM, running rips stop at
the next frame (finished tracks stay) and queued ones are dropped.

### The API

JSON at `/api/v1`. Every request needs `Authorization: Bearer <token>`.
Errors are `{"error": "..."}` with a fitting status: 400 for a wrong
request, 401 without the token, 404 for a drive or rip that isn't there, 409
for a drive that can't do it now (no disc, unknown offset, busy), 502 when
MusicBrainz can't be reached.

| Method and path | Does |
| --- | --- |
| `GET /drives` | `{"drives": [...]}`, each with `id`, `device`, `model`, `image`, `offset` (null: unknown), `busy`, `job`, `queue` and `disc` (null: none): its TOC, MCN, disc ID, AccurateRip IDs and CD-Text |
| `GET /drives/{id}` | One drive |
| `GET /drives/{id}/releases` | `{"discid", "releases": [{"release": ..., "medium": n}]}`: the releases holding the disc's disc ID |
| `GET /drives/{id}/fit?release=MBID` | `{"release": ..., "media": [...]}`: each medium set against the disc, best first, with `fits`, a plain `note`, and how far each track is off |
| `POST /drives/{id}/eject` | Ejects, unless the drive is ripping or has rips queued |
| `POST /drives/{id}/offset` | Queues a job finding the drive's offset with a disc AccurateRip knows; the offset found is kept for the drive's model |
| `POST /rips` | Queues a rip: `{"drive", "release"?, "medium"?, "folder"?, "retries"?, "pregap"?}` → 201 and the rip |
| `GET /rips` | `{"rips": [...]}`, rips and offset jobs (`kind`) since the daemon started |
| `GET /rips/{id}` | One rip, with its tracks |
| `DELETE /rips/{id}` | Stops it at the next frame (202), or drops it when still queued (200) |
| `GET /events` | Server-sent events, below |

`POST /rips`:

- `release`: tag from this release; without it the rip is untagged, with
  the TOC's track numbers and the disc's CD-Text.
- `medium`: which of its media the disc is, from 1; without it, the one
  that fits best. One that does not fit can be chosen: the rip's `fit` says so.
- `folder`: an absolute path in place of the configured folder; the naming
  pattern still applies inside it.
- `pregap`: what to do with a track's pregap, `{"2": "drop"}`; actions are
  `default`, `drop`, `merge` and `track`, as cyanrip's `-p`.

A rip's `state` is `queued`, `reading`, `verifying` (`-Z`'s repeated passes
of a track), `done`, `failed` or `stopped`; `phase` gives finer steps while it
runs (`starting`, `reading`, `verifying`, `finishing`). It has the `track`
being read, `errors` (cyanrip's count of ripping errors), `read_errors` and
`skips` (what paranoia could not read, and the sectors it skipped
unverified, whose audio may be wrong), its `messages`, and each track's
`state`, `progress`, `pass`, `repeats`, `checksums` (EAC CRC32, AccurateRip
v1 and v2) and `accurip` (`status`: `match`, `mismatch`, `not_found`,
`error` or `disabled`, with the `confidence` of the matching entry). When it
has ended: the `folder`, the `files` written (finished tracks, `.cue`,
`.log`, cover) and the `log`.

Events on `/events` (`event: <type>`, `data: <json>`):

- `disc`: `{"drive", "present", "disc"}`, for each drive on connecting, then
  whenever a disc goes in or out;
- `rip`: the rip, whenever its state or track changes;
- `progress`: `{"id", "drive", "state", "track", "pass", "done", "total",
  "errors"}`, at most twice a second per rip;
- `drive`: `{"drive", "offset"}` when an offset job has ended.

A rip from `curl` alone:

```sh
T=$(audiodump token); A=http://127.0.0.1:5040/api/v1
curl -sH "Authorization: Bearer $T" $A/drives
curl -sH "Authorization: Bearer $T" "$A/drives/sr0/fit?release=<MBID>"
curl -sH "Authorization: Bearer $T" -d '{"drive": "sr0", "release": "<MBID>"}' $A/rips
curl -NsH "Authorization: Bearer $T" $A/events
curl -sH "Authorization: Bearer $T" -X DELETE $A/rips/1
```

## Tests

`meson test -C build` runs:

- **unit**: the layout of tracks, pregaps and offsets; the checksums against
  an independent implementation; fitting; the tags; naming.
- **faults**: `AUDIODUMP_FAULTS` wraps the drive's reads (`fail@LSN[xN]`,
  `flip@LSN[xN]`, `slow=MS`). Checks that read errors and bad data are
  retried and repaired, that a sector that never reads is skipped and logged,
  and that a stopped rip keeps its finished tracks and leaves no half file.
- **api**: a daemon serving disc images: the drives, the token, queueing, a
  rip stopped halfway, one finished, the events.
- **compare_cyanrip** (with `-Dcyanrip=`): rips cyanrip's image fixtures with
  both, and checks the same decoded audio, data track bytes, checksums, `.cue`
  and log, line for line once versions, dates and tags are left out.

`AUDIODUMP_MB_URL`, `AUDIODUMP_CAA_URL` and `AUDIODUMP_AR_URL` point
MusicBrainz, the Cover Art Archive and AccurateRip elsewhere;
`AUDIODUMP_CONFIG_DIR` the configuration.

## Where audiodump differs from cyanrip and the plan

- **Default pattern**: `{disc.}{track}`, not the plan's `{disc}.{track}`, so
  that a single disc's files don't start with a dot.
- **Data tracks** are ripped from the start (cyanrip's code was there), not
  only from stage 4; `-X` (no data) leaves them out.
- **libavfilter** is needed besides the plan's FFmpeg libraries: cyanrip
  measures EBU R128 (ReplayGain) and deemphasizes with it.
- **The log** has no AcoustID line and no FUN512 hash (both dropped), and
  starts with `audiodump`; otherwise it is cyanrip's. Tags never get
  cyanrip's placeholders ("Unknown disc (…)", "Unknown track"), which stay
  in the log and `.cue`.
- **Disc images at max paranoia**: cyanrip reads images with a one-sector
  cache model, which leaves paranoia nothing to verify with: every frame is
  skipped and the audio is mostly silence (cyanrip's own tests use `-P 0`).
  audiodump reads images 26 sectors at a time when paranoia verifies; at
  `-P 0` it keeps cyanrip's one sector, so its logs stay alike.
- **A sector that never reads, with paranoia off** (`-P 0`), makes
  libcdio-paranoia retry forever; cyanrip does the same. At the default
  level paranoia skips it after the retries.
- **Ripping errors** count what libcdio reports, as in cyanrip; sectors
  paranoia skipped are in the log's paranoia counts, and in the API as
  `skips`.
- **The rip's `folder`** in `POST /rips` replaces the base folder; the
  pattern still decides the folders inside it. A stopped rip keeps its
  finished tracks, so ripping the disc again needs another folder or those
  files removed.
- **Offset jobs** share the drive's queue with rips and are listed in
  `/rips` with `"kind": "offset"`.

## Open questions from the plan

Taken as defaults until decided otherwise:

- **Licence**: LGPL-2.1-or-later, as cyanrip.
- **Port**: `127.0.0.1:5040`; listening on the LAN is one `address` line.
- **Releases without lengths** are allowed, and the fit's note says the match
  was on track count alone.
- **Upstream**: nothing proposed to cyanrip yet; the image cache model above
  would be worth proposing too.

## Licence

LGPL-2.1-or-later, as cyanrip; see [LICENSE.md](../LICENSE.md). Ported files keep
cyanrip's copyright lines.
