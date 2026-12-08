/*
 * This file is part of audiodump.
 *
 * Ported from cyanrip's cyanrip_main.c (https://github.com/cyanreg/cyanrip),
 * Copyright (C) cyanrip's authors, LGPL-2.1-or-later.
 */

#pragma once

#include "audiodump.h"

/* What to rip and how; the release, if any, must outlive the rip */
typedef struct ad_rip_opts {
    ad_settings settings;
    const ad_release *release;
    int medium;            /* The release's medium the disc is, from 1 */
} ad_rip_opts;

void ad_settings_default(ad_settings *s);

/* Rips the disc in settings.dev_path. stop may be NULL. Returns what the rip
 * ended as; *ctx_out (if given) gets the context for the caller to read the
 * results from, freed with ad_rip_free(). */
enum ad_rip_result ad_rip_run(const ad_rip_opts *opts, const ad_callbacks *cb,
                              atomic_int *stop, ad_ctx **ctx_out);
void ad_rip_free(ad_ctx **ctx);

/* What ad_rip_run does before it reads: opens the disc, applies the release,
 * lays out the tracks and names the files. *ctx_out is set even on failure
 * (when it could be made); free it with ad_rip_free(). The tests use it. */
int ad_rip_prepare(const ad_rip_opts *opts, const ad_callbacks *cb,
                   atomic_int *stop, ad_ctx **ctx_out);

/* Shared with data.c and offset.c */
const uint8_t *cyanrip_read_frame(ad_ctx *ctx);
void ad_report_progress(ad_ctx *ctx, ad_track *t, int done, int total);
void track_set_creation_time(ad_ctx *ctx, ad_track *t);
