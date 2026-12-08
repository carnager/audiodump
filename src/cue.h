/*
 * This file is part of audiodump. Ported from cyanrip's cue_writer.h,
 * Copyright (C) cyanrip's authors, LGPL-2.1-or-later.
 */

#pragma once

#include "audiodump.h"

int ad_cue_init(ad_ctx *ctx, const char *path);
void ad_cue_start(ad_ctx *ctx);
void ad_cue_track(ad_ctx *ctx, ad_track *t);
void ad_cue_end(ad_ctx *ctx);
