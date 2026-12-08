/*
 * This file is part of audiodump.
 *
 * The tags a track's file gets: Vorbis comments under the names Picard and
 * Melody use, from the release it was given, or, untagged, the TOC's track
 * numbers and CD-Text. Facts of the rip go into the log, not the tags.
 */

#pragma once

#include "audiodump.h"

int ad_tags_for_track(ad_ctx *ctx, ad_track *t, AVDictionary **tags);
