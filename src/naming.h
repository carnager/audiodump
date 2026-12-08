/*
 * This file is part of audiodump.
 *
 * Reduced from cyanrip's naming.c (https://github.com/cyanreg/cyanrip),
 * Copyright (C) cyanrip's authors, LGPL-2.1-or-later.
 *
 * One pattern names the folder and the files, Melody renames and moves them
 * anyway. Its last component names the tracks, what comes before it the
 * folder they go in, under the configured output folder. The .cue and .log
 * are named after that folder, cover.jpg is beside them.
 *
 *   {key}           the value of a tag, made safe for a file name
 *   {text key text} the text around the value, only when the tag has one
 *
 * Keys: albumartist, artist, album, title, track, tracktotal, disc,
 * totaldiscs, year, date, label, catalognumber, discid. disc has a value
 * only for a release of more than one disc, so
 *
 *   {albumartist}/{album}{ (disc)}/{disc.}{track} - {title}
 *
 * gives "Artist/Album/3 - Title.flac", and "Artist/Album (2)/2.03 - Title.flac"
 * for the second disc of a set.
 */

#pragma once

#include "audiodump.h"

#define AD_DEFAULT_PATTERN "{albumartist}/{album}{ (disc)}/{disc.}{track} - {title}"

/* 0 if the pattern parses, else <0 with why in err */
int ad_pattern_check(const char *pattern, char *err, size_t err_len);

/* Works out every path the rip writes: ctx->folder_path, log_path,
 * cue_path, cover_path and each track's path */
int ad_build_paths(ad_ctx *ctx);

/* Replaces what can't be in a file name with what looks like it, as
 * cyanrip's default sanitizer does */
char *ad_sanitize(const char *str, int keep_slash);
