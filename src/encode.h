/*
 * This file is part of audiodump. Ported from cyanrip's cyanrip_encode.h,
 * Copyright (C) cyanrip's authors, LGPL-2.1-or-later.
 */

#pragma once

#include "audiodump.h"

typedef struct cyanrip_dec_ctx cyanrip_dec_ctx;
typedef struct cyanrip_enc_ctx cyanrip_enc_ctx;

int cyanrip_create_dec_ctx(ad_ctx *ctx, cyanrip_dec_ctx **s, ad_track *t);
int cyanrip_init_track_encoding(ad_ctx *ctx, cyanrip_enc_ctx **enc_ctx,
                                ad_track *t);
int cyanrip_send_pcm_to_encoders(ad_ctx *ctx, cyanrip_enc_ctx **enc_ctx,
                                 int num_enc, cyanrip_dec_ctx *dec_ctx,
                                 const uint8_t *data, int bytes,
                                 int calc_global_peak);

void cyanrip_immediate_stop_encoding(ad_ctx *ctx, ad_track *t);
int cyanrip_reset_encoding(ad_ctx *ctx, ad_track *t);
int cyanrip_finalize_encoding(ad_ctx *ctx, ad_track *t);

int cyanrip_initialize_ebur128(ad_ctx *ctx);
int cyanrip_finalize_ebur128(ad_ctx *ctx, int log);

int cyanrip_writeout_track(ad_ctx *ctx, cyanrip_enc_ctx *enc_ctx);

int cyanrip_end_track_encoding(cyanrip_enc_ctx **s);
void cyanrip_free_dec_ctx(ad_ctx *ctx, cyanrip_dec_ctx **s);
