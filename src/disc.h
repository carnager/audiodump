/*
 * This file is part of audiodump.
 *
 * Ported from cyanrip's cyanrip_main.c (https://github.com/cyanreg/cyanrip),
 * Copyright (C) cyanrip's authors, LGPL-2.1-or-later.
 */

#pragma once

#include "audiodump.h"

/* cyanrip_ctx_init(): opens the device and reads the TOC into ctx->tracks */
int ad_disc_open(ad_ctx *ctx);
void ad_disc_close(ad_ctx *ctx);

CdIo_t *ad_open_dev(const char *dev_path);
int ad_dev_is_image(const char *dev_path);

void crip_fill_mcn(ad_ctx *ctx);
void ad_fill_cdtext(ad_ctx *ctx);
void track_read_extra(ad_ctx *ctx, ad_track *t);
int get_media_changed(ad_ctx *ctx);

/* The facts of a disc, without starting a rip: what the API returns */
typedef struct ad_disc_track {
    int number;
    int is_data;
    int data_mode;
    int32_t pregap_lsn;     /* -1 if none */
    int32_t start_lsn;
    int32_t end_lsn;
    int preemphasis;
    char *title;            /* CD-Text */
    char *performer;
} ad_disc_track;

typedef struct ad_disc_info {
    char vendor[16];
    char model[24];
    char revision[8];
    int nb_tracks;
    int first_track;
    ad_disc_track tracks[100];
    int32_t leadout_lsn;
    int32_t id_leadout_lsn;   /* What the MusicBrainz disc ID counts as the lead-out */
    char mcn[16];
    char discid[32];
    char cddb[12];
    char *toc_url;            /* MusicBrainz' attach URL */
    char toc[1024];           /* The TOC in MusicBrainz' "first last leadout offsets..." form */
    uint32_t ar_id1, ar_id2, ar_cddb;
    int audio_tracks;
    char *title;              /* CD-Text */
    char *performer;
} ad_disc_info;

int ad_disc_info_read(const char *dev_path, ad_disc_info *info,
                      char *err, size_t err_len);
void ad_disc_info_free(ad_disc_info *info);

/* The length of each audio track as MusicBrainz counts it, start to start,
 * in milliseconds; returns how many */
int ad_disc_audio_lengths(const ad_disc_info *info, int *lengths_ms, int max);
