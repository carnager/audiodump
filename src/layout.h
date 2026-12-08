/*
 * This file is part of audiodump.
 *
 * Ported from cyanrip's cyanrip_main.c (https://github.com/cyanreg/cyanrip):
 * setup_track_offsets_and_report and setup_track_lsn, Copyright (C)
 * cyanrip's authors, LGPL-2.1-or-later.
 *
 * Where the tracks begin and end once the pregaps, the hidden track before
 * track 1, the gaps and the drive's offset are accounted for. What cyanrip
 * logged while working it out is kept as notes in ctx->gaps instead, which
 * riplog.c prints in cyanrip's words, so the layout can be tested alone.
 */

#pragma once

#include "audiodump.h"

/* Uses ctx->tracks, nb_tracks, start_lsn, end_lsn and the settings offset,
 * over_under_read_frames, overread_leadinout and pregap_action */
void ad_layout_tracks(ad_ctx *ctx);

/* How many frames an offset makes the reads over- or underread */
int ad_offset_frames(int offset);
