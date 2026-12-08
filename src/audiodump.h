/*
 * This file is part of audiodump.
 *
 * Ported from cyanrip's cyanrip_main.h (https://github.com/cyanreg/cyanrip),
 * Copyright (C) cyanrip's authors, LGPL-2.1-or-later.
 * Copyright (C) 2026 audiodump's authors.
 *
 * audiodump is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * audiodump is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 */

#pragma once

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdatomic.h>
#include <math.h>

#include "config.h"
#include "util.h"

#include <cdio/paranoia/paranoia.h>
#include <cdio/audio.h>
#include <libavutil/mem.h>
#include <libavutil/dict.h>
#include <libavutil/avstring.h>
#include <libavutil/intreadwrite.h>
#include <libavcodec/avcodec.h>

/* Session 1's lead-out, session 2's lead-in and the pregap, the gap that
 * separates a trailing data track from the audio. libdiscid calls this
 * XA_INTERVAL and applies it to the lead-out used for the disc IDs. */
#define CRIP_XA_INTERVAL ((60 + 90 + 2) * 75)

#define AD_MAX_TRACKS 198

enum ad_pregap_action {
    AD_PREGAP_DEFAULT = 0,
    AD_PREGAP_DROP,
    AD_PREGAP_MERGE,
    AD_PREGAP_TRACK,
};

enum CRIPDataReadMethod {
    CRIP_DATA_READ_UNKNOWN = 0,
    CRIP_DATA_READ_MMC,  /* Raw reads via MMC READ CD */
    CRIP_DATA_READ_CDIO, /* libcdio's raw reads, used by the image drivers */
};

enum CRIPAccuDBStatus {
    CYANRIP_ACCUDB_DISABLED = 0,
    CYANRIP_ACCUDB_NOT_FOUND,
    CYANRIP_ACCUDB_ERROR,
    CYANRIP_ACCUDB_MISMATCH,
    CYANRIP_ACCUDB_FOUND,
};

enum ad_path_type {
    AD_PATH_TRACK, /* arg must be an ad_track * */
    AD_PATH_DATA,  /* arg must be an ad_track * */
    AD_PATH_LOG,   /* arg must be NULL */
    AD_PATH_CUE,   /* arg must be NULL */
    AD_PATH_COVER, /* arg must be NULL */
};

/* What a rip ends as, also its state in the API */
enum ad_rip_result {
    AD_RIP_OK = 0,
    AD_RIP_FAILED,
    AD_RIP_STOPPED,
};

typedef struct ad_settings {
    char *dev_path;
    char *folder;            /* Output folder everything goes under */
    char *pattern;           /* Naming pattern, see naming.c */
    int speed;
    int max_retries;         /* Retries per frame, and the cap on repeated rips */
    int offset;              /* Drive read offset, in samples */
    int offset_set;          /* Whether the offset was given at all */
    int over_under_read_frames;
    int disable_accurip;
    int disable_coverart;
    int overread_leadinout;
    int ripping_retries;     /* Rip each track until its checksum repeats N times */
    int paranoia_level;
    int deemphasis;
    int force_deemphasis;
    int enable_replaygain;
    int disable_data_tracks;
    int allow_overwrite;     /* Tests only: an existing target is no reason to refuse */
    enum ad_pregap_action pregap_action[AD_MAX_TRACKS + 1];
} ad_settings;

typedef struct CRIPAccuDBEntry {
    int confidence;
    uint32_t checksum; /* We don't know which version it is */
    uint32_t checksum_450;
} CRIPAccuDBEntry;

/* The front cover, embedded into every track and saved beside them */
typedef struct ad_cover {
    uint8_t *data;       /* The image as fetched */
    size_t size;
    char *source_url;
    char *extension;
    AVPacket *pkt;
    AVCodecParameters *params;
} ad_cover;

typedef struct ad_track {
    int number; /* Human readable track number, may be 0 */
    int cd_track_number; /* Actual track on the CD, may be 0 */
    AVDictionary *meta; /* Album's dictionary gets copied here; cyanrip's key names */
    char **artist_ids;   /* MusicBrainz artist IDs of the track's credit */
    int nb_artist_ids;
    char **isrcs;        /* The release's ISRCs for the recording */
    int nb_isrcs;
    char *disc_isrc;     /* The ISRC read from the disc */
    char *cdtext_title;
    char *cdtext_performer;
    int placeholder_title; /* The title is cyanrip's "Unknown track" */
    int total_repeats; /* How many times the track was re-ripped */
    int index; /* Array position + 1 */

    int track_is_data;
    int data_mode; /* Sector mode of a data track, 1 or 2 */
    int preemphasis;
    int preemphasis_in_subcode;

    size_t nb_samples; /* Track duration in samples */

    int frames_before_disc_start;
    lsn_t frames; /* Actual number of frames to read, != samples */
    int frames_after_disc_end;

    lsn_t pregap_lsn;
    lsn_t start_lsn;
    lsn_t start_lsn_sig;
    lsn_t end_lsn;
    lsn_t end_lsn_sig;

    /* CUE sheet generator only */
    lsn_t dropped_pregap_start;
    lsn_t merged_pregap_end;

    ptrdiff_t partial_frame_byte_offs;

    int computed_crcs;
    uint32_t eac_crc;
    int edc_sectors; /* Data track sectors with an EDC to check */
    int edc_errors; /* Of those, the ones that never matched it */
    uint32_t acurip_checksum_v1;
    uint32_t acurip_checksum_v1_450;
    uint32_t acurip_checksum_v2;
    int acurip_track_is_first;
    int acurip_track_is_last;

    enum CRIPAccuDBStatus ar_db_status;
    CRIPAccuDBEntry *ar_db_entries;
    int ar_db_nb_entries;
    int ar_db_max_confidence;

    /* EBUR128 values */
    double ebu_integrated;
    double ebu_range;
    double ebu_lra_low;
    double ebu_lra_high;
    double ebu_sample_peak;
    double ebu_true_peak;
    double sample_peak_rel_amp; /* Relative amplitude of the largest sample absolute value, (0.0-1.0) */

    /* What became of it */
    int errors;    /* Read errors while ripping it */
    int progress_done;  /* Frames read of this pass */
    int progress_total;
    int pass;           /* Which rip of the track this is, from 1 */
    int started;
    int done;      /* Ripped to the end, its file complete */
    char *path;    /* Its file, once known */

    struct ad_track *pt;
    struct ad_track *nt;

    struct cyanrip_dec_ctx *dec_ctx;
    struct cyanrip_enc_ctx *enc_ctx;
} ad_track;

/* One of the gaps the layout found, and what was done about it; the log
 * prints these in cyanrip's words */
enum ad_gap_kind {
    AD_GAP_LEADIN_BEFORE_PREGAP,  /* frames: gap length */
    AD_GAP_LEADIN_UNMARKED,
    AD_GAP_PREGAP,                /* track, action, other (previous track number or -1), new_number */
    AD_GAP_DISCONTINUITY,         /* track, other, padded */
    AD_GAP_LEADOUT,
};

typedef struct ad_gap_note {
    enum ad_gap_kind kind;
    int frames;
    int track;
    int other;
    int new_number;
    enum ad_pregap_action action;
    int padded;
} ad_gap_note;

typedef struct ad_ctx ad_ctx;

/* What a rip tells whoever started it, from the rip's own thread */
enum ad_event {
    AD_EV_STATE,       /* Reading, verifying etc., see ad_ctx.state */
    AD_EV_TRACK_START, /* track: the one about to be read */
    AD_EV_PROGRESS,    /* track: a frame of it was read */
    AD_EV_TRACK_DONE,  /* track: its results are in */
    AD_EV_ERROR,       /* An error was logged, see the message */
};

enum ad_state {
    AD_STATE_STARTING = 0,
    AD_STATE_READING,
    AD_STATE_VERIFYING,  /* Repeat passes of a track, comparing checksums */
    AD_STATE_FINISHING,  /* Writing out the files */
};

typedef struct ad_callbacks {
    void *opaque;
    /* Everything the rip says, as cyanrip would print it to the terminal */
    void (*log)(void *opaque, const char *text);
    void (*event)(void *opaque, ad_ctx *ctx, enum ad_event ev,
                  ad_track *t, const char *msg);
} ad_callbacks;

typedef struct ad_release ad_release;

struct ad_ctx {
    cdrom_drive_t     *drive;
    cdrom_paranoia_t  *paranoia;
    CdIo_t            *cdio;
    int64_t            last_media_check; /* When get_media_changed() last asked the drive */
    FILE              *logfile;
    FILE              *cuefile;
    ad_settings        settings;
    ad_callbacks       cb;
    atomic_int        *stop;           /* Set from elsewhere to stop the rip */
    uint64_t           paranoia_status[PARANOIA_CB_FINISHED + 1];
    enum ad_state      state;

    ad_track tracks[AD_MAX_TRACKS];
    int nb_tracks; /* Total number of output tracks */
    int nb_cd_tracks; /* Total tracks the CD signals */
    int disregard_cd_isrc; /* If one track doesn't have ISRC, universally the rest won't */

    ad_gap_note gaps[AD_MAX_TRACKS * 2 + 4];
    int nb_gaps;

    char *mb_submission_url;

    /* The release the files are tagged with, if any */
    const ad_release *release;
    int medium;                 /* Its medium the disc is, from 1 */
    char **album_artist_ids;
    int nb_album_artist_ids;
    int placeholder_album;      /* The album title is cyanrip's "Unknown disc" */
    char fit_note[512];         /* How the medium fits the disc, for the log */

    ad_cover cover;
    int have_cover;

    /* How data track sectors are read, latched on the first success */
    enum CRIPDataReadMethod data_read_method;

    /* Drive caps */
    cdio_drive_read_cap_t  rcap;
    cdio_drive_write_cap_t wcap;
    cdio_drive_misc_cap_t  mcap;

    /* CD-Text, of the disc as a whole */
    char *cdtext_title;
    char *cdtext_performer;

    /* Metadata, cyanrip's key names (see tags.c for what the files get) */
    AVDictionary *meta;
    enum CRIPAccuDBStatus ar_db_status;
    uint32_t ar_ids[3];         /* AccurateRip's IDs, from the TOC before the layout */
    int ar_audio_tracks;

    /* State */
    int separate_writeout; /* Files are only written once the disc is ripped */
    int total_error_count;
    lsn_t start_lsn;
    lsn_t end_lsn;
    lsn_t duration_frames;
    lsn_t id_leadout_lsn; /* Lead-out the MusicBrainz and CDDB IDs derive from */

    lsn_t frames_read;
    lsn_t frames_to_read;

    char *folder_path;     /* Where the files went */
    char *log_path;
    char *cue_path;
    char *cover_path;

    /* Album EBUR128 values */
    struct cyanrip_dec_ctx *peak_ctx;
    double ebu_integrated;
    double ebu_range;
    double ebu_lra_low;
    double ebu_lra_high;
    double ebu_sample_peak;
    double ebu_true_peak;
};

static inline int ad_should_stop(ad_ctx *ctx)
{
    return ctx->stop && atomic_load(ctx->stop);
}

extern const int crip_max_paranoia_level;

/* Name of a pregap action, and back; -1 if unknown */
const char *ad_pregap_action_name(enum ad_pregap_action a);
int ad_pregap_action_parse(const char *s);
