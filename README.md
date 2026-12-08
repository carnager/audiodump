# audiodump

Rips audio CDs, accurately, and lets other programs drive it over HTTP.

It's a port of [cyanrip](https://github.com/cyanreg/cyanrip). The parts that
make a rip trustworthy (paranoia reading, offsets, AccurateRip, EAC CRCs, the
log and the `.cue`) are cyanrip's code, and the test suite checks the results
match cyanrip's. What's new around them:

- tag from **any** MusicBrainz release by its MBID, digital releases too,
  after checking that its track lengths fit the disc
- a small daemon: rips are jobs queued per drive, you can watch them over
  server-sent events and stop them
- drives are watched with udev, so it knows when a disc goes in

Output is FLAC, with ReplayGain, the cover, a `.cue` and the rip log.

## Install

On Arch, from [repo.mooned.de](https://repo.mooned.de): `audiodump-git`.
Otherwise:

```sh
meson setup build && ninja -C build
sudo ninja -C build install
```

You need FFmpeg, libcdio, libcdio-paranoia, libcurl, jansson, libmicrohttpd
and libudev.

## Use

Find your drive's read offset once, with a disc AccurateRip knows:

```sh
audiodump offset
```

Then rip:

```sh
audiodump rip ~/Music/Rips                    # untagged
audiodump fit --release <MBID>                # does this release fit the disc?
audiodump rip -R <MBID> ~/Music/Rips          # tagged from it
```

Or run the daemon and talk to it:

```sh
systemctl --user enable --now audiodump
T=$(cat ~/.config/audiodump/token)
curl -H "Authorization: Bearer $T" localhost:5040/api/v1/drives
curl -H "Authorization: Bearer $T" -d '{"drive": "sr0", "release": "<MBID>"}' \
     localhost:5040/api/v1/rips
```

The API, the configuration file, the naming pattern and where audiodump
differs from cyanrip are in [docs/details.md](docs/details.md).

## Tests

`meson test -C build` checks the layout, checksums, fitting, tags and naming,
fakes read errors to see they're caught, and runs the API against disc
images. Give it `-Dcyanrip=/path/to/cyanrip` and it also rips cyanrip's test
images with both and compares the audio, checksums, logs and cue sheets.

## Licence

LGPL-2.1-or-later, like cyanrip.
